/*
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 *
 * By contributing to this project, you agree to license your contributions
 * under the GPLv3 (or any later version) or any future licenses chosen by
 * the project author(s).
 *
 * Context Expand Tool — retrieve original messages from compacted summaries
 *
 * When compaction summarizes messages, the history holds a CONVERSATION
 * SUMMARY block in their place. This tool retrieves the original messages
 * by querying the database, making compaction non-destructive from the model's
 * perspective.
 */

#define _GNU_SOURCE /* strcasestr */

#include "tools/context_expand_tool.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "auth/auth_db.h"
#include "auth/auth_db_conv_search.h"
#include "core/outside_kind.h"
#include "core/outside_markers.h"
#include "core/session_manager.h"
#include "core/session_prefix.h"
#include "core/user_tz.h"
#include "llm/llm_third_party.h"
#include "llm/llm_tools.h"
#include "logging.h"
#include "tools/tool_registry.h"
#include "utils/string_utils.h"
#ifdef ENABLE_WEBUI
#include "webui/webui_server.h"
#endif

#define EXPAND_TOKEN_BUDGET 4000
#define EXPAND_CHAR_BUDGET (EXPAND_TOKEN_BUDGET * 4)
/* Most rows one read returns.  A cap on rows, not on the span of ids: message
 * ids are global, so one conversation's range spans other conversations' ids. */
#define EXPAND_MAX_ROWS 500
/* Room kept after the rows for the note a cut read ends with (its words and
 * two ids of up to 19 digits), so the rows never crowd it out. */
#define EXPAND_NOTE_MAX 192
/* Ends a row cut short because it alone is longer than a read (a message
 * carrying an attached document, a long report): a read always shows at least
 * one row, so following the continuation notes always reaches the end. */
#define EXPAND_CUT_MARK " [... message cut: too long to show whole]"
/* A row's time, as rows and hits show it ("2026-12-26 10:31"). */
#define EXPAND_TIME_MAX 24
/* Most messages one search lists, and the text shown around a hit's first
 * matching word. */
#define SEARCH_MAX_HITS 20
#define SEARCH_SNIPPET_BEFORE 80
#define SEARCH_SNIPPET_AFTER 160
#define SEARCH_QUERY_MAX 256
/* A since/until text: a date, or a date and time. */
#define SEARCH_TIME_TEXT_MAX 40

/* Whether @p target is @p turn_conv or one it continues (following
 * continued_from up, as far as a continuation chain can go). */
static bool in_turn_lineage(int64_t target, int64_t turn_conv, int user_id) {
   int64_t c = turn_conv;
   for (int i = 0; c > 0 && i < CONV_CHAIN_MAX; i++) {
      if (c == target) {
         return true;
      }
      conversation_t conv = { 0 };
      if (conv_db_get(c, user_id, &conv) != AUTH_DB_SUCCESS) {
         conv_free(&conv);
         return false;
      }
      c = conv.continued_from;
      conv_free(&conv);
   }
   return false;
}

/* Whether conversation @p conv_id's private text may come back into this turn
 * (in conversation @p turn_conv): only into the conversation itself or its
 * continuations; named from anywhere else it would carry private text into a
 * conversation that is not private (and on into memory).  A continuation made
 * public on its own must not pull its private parent's text into itself. */
static bool private_readable(int64_t conv_id, int64_t turn_conv, int user_id) {
   if (!in_turn_lineage(conv_id, turn_conv, user_id)) {
      return false;
   }
   if (conv_id == turn_conv) {
      return true;
   }
   bool target_private = false;
   bool turn_private = false;
   return conv_db_is_private(conv_id, user_id, &target_private) == AUTH_DB_SUCCESS &&
          conv_db_is_private(turn_conv, user_id, &turn_private) == AUTH_DB_SUCCESS &&
          (!target_private || turn_private);
}

/* Whether a summary of conversation @p conv_id may be shown in this turn: the
 * user's, and not private text leaving its lineage. */
static bool summary_readable(int64_t conv_id, int64_t turn_conv, int user_id) {
   bool is_private = false;
   if (conv_db_is_private(conv_id, user_id, &is_private) != AUTH_DB_SUCCESS) {
      return false; /* not the user's */
   }
   return !is_private || private_readable(conv_id, turn_conv, user_id);
}

/* This turn's conversation (not the one being viewed), or 0. */
static int64_t turn_conversation(void) {
   session_t *session = session_get_command_context();
   return session ? session_turn_conversation(session) : 0;
}

static char *context_expand_callback(const char *action, char *value, int *should_respond);

static const treg_param_t context_expand_params[] = {
   {
       .name = "action",
       .description = "Action to perform",
       .type = TOOL_PARAM_TYPE_ENUM,
       .required = true,
       .maps_to = TOOL_MAPS_TO_ACTION,
       .enum_values = { "expand" },
       .enum_count = 1,
   },
   {
       .name = "start_id",
       .description = "First message ID of a range to show (with end_id). "
                      "Omit every ID to list this conversation's summaries.",
       .type = TOOL_PARAM_TYPE_INT,
       .required = false,
       .maps_to = TOOL_MAPS_TO_CUSTOM,
       .field_name = "start_id",
   },
   {
       .name = "end_id",
       .description = "Last message ID of a range to show (with start_id).",
       .type = TOOL_PARAM_TYPE_INT,
       .required = false,
       .maps_to = TOOL_MAPS_TO_CUSTOM,
       .field_name = "end_id",
   },
   {
       .name = "conversation_id",
       .description = "Conversation of the range. "
                      "Omit to use the current conversation or its parent.",
       .type = TOOL_PARAM_TYPE_INT,
       .required = false,
       .maps_to = TOOL_MAPS_TO_CUSTOM,
       .field_name = "conversation_id",
   },
   {
       .name = "query",
       .description = "Words to find in the conversation's messages (any of them; the most "
                      "matching first). Returns each match's message ID and time, to expand "
                      "a range around. Searches what this conversation's summaries replaced "
                      "and the conversation it continues; messages still in view are left "
                      "out unless start_id/end_id name them.",
       .type = TOOL_PARAM_TYPE_STRING,
       .required = false,
       .maps_to = TOOL_MAPS_TO_CUSTOM,
       .field_name = "query",
   },
   {
       .name = "since",
       .description = "Only messages from this time on: YYYY-MM-DD or YYYY-MM-DD HH:MM, the "
                      "user's local time. With query, narrows the search; alone (or with "
                      "until), shows the messages of that time.",
       .type = TOOL_PARAM_TYPE_STRING,
       .required = false,
       .maps_to = TOOL_MAPS_TO_CUSTOM,
       .field_name = "since",
   },
   {
       .name = "until",
       .description = "Only messages before this time: YYYY-MM-DD (that whole day included) "
                      "or YYYY-MM-DD HH:MM, the user's local time.",
       .type = TOOL_PARAM_TYPE_STRING,
       .required = false,
       .maps_to = TOOL_MAPS_TO_CUSTOM,
       .field_name = "until",
   },
   {
       .name = "node_id",
       .description = "A summary node's ID (from the list): returns its text and the IDs "
                      "and ranges of the nodes it replaced, for drill-down.",
       .type = TOOL_PARAM_TYPE_INT,
       .required = false,
       .maps_to = TOOL_MAPS_TO_CUSTOM,
       .field_name = "node_id",
   },
};

static const tool_metadata_t context_expand_metadata = {
   .name = "context_expand",
   .results = TOOL_RESULTS_OUTSIDE,
   .default_kind = TOOL_KIND_READ,
   .device_string = "context_expand",
   .topic = "dawn",
   .aliases = { NULL },
   .alias_count = 0,

   .description = "Show the original messages a CONVERSATION SUMMARY block replaced, or of a "
                  "past conversation a recall or memory result points to. "
                  "Call it with no IDs to list this conversation's summaries (node IDs, "
                  "message ranges, dates, sizes); use start_id/end_id (with conversation_id "
                  "for another conversation) for a range of message IDs, or node_id to read a "
                  "summary and drill down through the ones it replaced. "
                  "To find where something was said, search with query (and since/until "
                  "for a time); each message shows its ID and time.",
   .params = context_expand_params,
   .param_count = TOOL_PARAM_COUNT(context_expand_params),

   .device_type = TOOL_DEVICE_TYPE_GETTER,
   .capabilities = TOOL_CAP_NONE,
   .skip_followup = false,

   .is_available = NULL,
   .callback = context_expand_callback,
};

int context_expand_tool_register(void) {
   return tool_registry_register(&context_expand_metadata);
}

typedef struct {
   char *buf;
   int offset;
   int capacity;
   int count;
   int64_t last_id;   /* the last row shown: where a further read starts after */
   bool rows_cut;     /* more rows than EXPAND_MAX_ROWS were in the range */
   bool budget_cut;   /* a row didn't fit the output budget */
   bool outside_row;  /* a row carries outside text DAWN marked (outside_markers.h) */
   const char *frame; /* a frame one of the rows was in (an email's first) */
   const tz_t *zone;  /* the user's: the zone rows' times are shown in */
} expand_ctx_t;

/* @p t in @p zone as rows show it. */
static void format_time(const tz_t *zone, time_t t, char out[EXPAND_TIME_MAX]) {
   struct tm tm;
   tz_local(zone, t, &tm);
   if (strftime(out, EXPAND_TIME_MAX, "%Y-%m-%d %H:%M", &tm) == 0) {
      out[0] = '\0';
   }
}

/* What a read that found nothing adds on a voice surface: its messages reach
 * the database only when the session goes idle. */
static const char *unsaved_note(void) {
   return session_saved_whole(session_get_command_context())
              ? " This voice session's messages are saved when it goes idle; its recent "
                "ones can't be read yet."
              : "";
}

/* Whether stored row @p msg holds outside text by one of DAWN's markers: a
 * document attached to the user's message, a background job's result, a
 * device's relayed data (the live extraction scan's rules for a row). */
static bool row_has_outside_marker(const conversation_message_t *msg) {
   const char *text = msg->content;
   if (text == NULL || strcmp(msg->role, "user") != 0) {
      return false;
   }
   return strstr(text, OUTSIDE_MARKER_DOC_OPEN) != NULL ||
          strncmp(text, OUTSIDE_MARKER_JOB_UPDATE, sizeof(OUTSIDE_MARKER_JOB_UPDATE) - 1) == 0 ||
          strncmp(text, OUTSIDE_MARKER_DEVICE_DATA, sizeof(OUTSIDE_MARKER_DEVICE_DATA) - 1) == 0;
}

static int expand_message_cb(const conversation_message_t *msg, void *ctx) {
   expand_ctx_t *ec = (expand_ctx_t *)ctx;
   /* The read asks for one row past the cap, to know whether any were left. */
   if (ec->count >= EXPAND_MAX_ROWS) {
      ec->rows_cut = true;
      return 1;
   }

   int remaining = ec->capacity - EXPAND_NOTE_MAX - ec->offset - 1;
   if (remaining < 100) {
      ec->budget_cut = true;
      return 1;
   }

   char *row = ec->buf + ec->offset;
   char when[EXPAND_TIME_MAX];
   format_time(ec->zone, msg->created_at, when);
   int written = snprintf(row, remaining, "[#%lld %s %s]: %s\n", (long long)msg->id, when,
                          msg->role, msg->content ? msg->content : "");
   if (written >= remaining) {
      if (ec->count > 0) {
         row[0] = '\0'; /* the next read starts at this row, with the whole budget */
         ec->budget_cut = true;
         return 1;
      }
      /* The read's first row, longer than the whole budget: shown cut on a
       * character, so the next read starts after it (a row after it finds no
       * room and ends the read with the note naming where). */
      row[remaining - (int)sizeof(EXPAND_CUT_MARK) - 1] = '\0';
      utf8_trim_incomplete(row);
      size_t kept = strlen(row);
      written = (int)kept + snprintf(row + kept, (size_t)remaining - kept, "%s\n", EXPAND_CUT_MARK);
   }
   ec->offset += written;
   ec->count++;
   ec->last_id = msg->id;
   /* A stored email or page: its frame lines are defused when this result is
    * neutralized, so the whole result goes in its frame instead. */
   const char *frame = llm_third_party_present(msg->content);
   if (frame && (!ec->frame || strcmp(frame, TOOL_FRAME_EMAIL) == 0)) {
      ec->frame = frame;
   }
   ec->outside_row = ec->outside_row || row_has_outside_marker(msg);
   return 0;
}

/* Most nodes the summary index lists, newest first, and the most one line of
 * it takes (two ids and two times of up to 19 digits each, and its words). */
#define INDEX_MAX_NODES 40
#define INDEX_LINE_MAX 200

/* A node's ", replaced by node N": its words and an id of up to 19 digits. */
#define REPLACED_BY_MAX 48

/* Node @p n's line of the summary index, appended at *@p off of @p buf. */
static void index_line(char *buf,
                       size_t cap,
                       size_t *off,
                       const summary_node_info_t *n,
                       const tz_t *zone) {
   char when[2 * EXPAND_TIME_MAX + 8] = "";
   if (n->first_at > 0 && n->last_at > 0) {
      char first[EXPAND_TIME_MAX];
      char last[EXPAND_TIME_MAX];
      format_time(zone, n->first_at, first);
      format_time(zone, n->last_at, last);
      snprintf(when, sizeof(when), ", %s - %s", first, last);
   }
   char by[REPLACED_BY_MAX] = "";
   if (n->superseded_by > 0) {
      snprintf(by, sizeof(by), ", replaced by node %lld", (long long)n->superseded_by);
   }
   char depth[REPLACED_BY_MAX] = "";
   if (n->depth > 0) {
      snprintf(depth, sizeof(depth), ", depth %d (condensed)", n->depth);
   }
   const int w = snprintf(buf + *off, cap - *off,
                          "- node %lld: messages %lld-%lld%s, ~%d tokens%s%s\n", (long long)n->id,
                          (long long)n->msg_id_start, (long long)n->msg_id_end, when,
                          n->token_count, depth, by);
   *off += w > 0 && (size_t)w < cap - *off ? (size_t)w : 0;
}

/* The summaries of this turn's conversation (or, with none, of the one it
 * continues): each node's id, messages, times and size, the ones its requests
 * carry first.  Ids and ranges only: a node's text is read with node_id. */
static char *summary_index(void) {
   int64_t conv_id = turn_conversation();
   const int user_id = tool_get_current_user_id();
   if (conv_id <= 0 || user_id <= 0) {
      return strdup("This conversation has no summary to expand.");
   }
   const tz_t *zone = user_tz(user_id); /* before the reads: it takes the database lock */
   summary_node_info_t nodes[INDEX_MAX_NODES];
   for (int hop = 0; hop < 2 && conv_id > 0; hop++) {
      conversation_t conv = { 0 };
      if (conv_db_get(conv_id, user_id, &conv) != AUTH_DB_SUCCESS) {
         conv_free(&conv);
         break; /* not the user's */
      }
      const int64_t parent = conv.continued_from;
      const bool compacted = conv.context_watermark_msg_id > 0;
      conv_free(&conv);
      int n = 0;
      int total = 0;
      if (summary_node_index(conv_id, nodes, INDEX_MAX_NODES, &n, &total) != AUTH_DB_SUCCESS) {
         return strdup(TOOL_RESULT_ERROR_MARK "Error: failed to read the summaries.");
      }
      if (n == 0) {
         conv_id = parent;
         continue;
      }
      const size_t cap = (size_t)n * INDEX_LINE_MAX + 512;
      char *buf = malloc(cap);
      if (!buf) {
         return strdup(TOOL_RESULT_ERROR_MARK "Error: memory allocation failed.");
      }
      int w = snprintf(buf, cap, "Summaries of conversation %lld (times in %s).\n",
                       (long long)conv_id, tz_name(zone));
      size_t off = w > 0 ? (size_t)w : 0;
      for (int pass = 0; pass < 2; pass++) {
         bool heading = false;
         for (int i = 0; i < n; i++) {
            const bool in_view = compacted && nodes[i].superseded_by == 0;
            if (in_view != (pass == 0)) {
               continue;
            }
            if (!heading) {
               w = snprintf(buf + off, cap - off, "%s\n",
                            pass == 0 ? "In view (the summary this conversation carries):"
                                      : "Not in view (replaced, or left before a compaction):");
               off += w > 0 && (size_t)w < cap - off ? (size_t)w : 0;
               heading = true;
            }
            index_line(buf, cap, &off, &nodes[i], zone);
         }
      }
      if (total > n) {
         w = snprintf(buf + off, cap - off, "(%d older not listed)\n", total - n);
         off += w > 0 && (size_t)w < cap - off ? (size_t)w : 0;
      }
      snprintf(buf + off, cap - off,
               "node_id reads a summary and names those it replaced; start_id/end_id (with "
               "conversation_id %lld) shows the messages of a range.",
               (long long)conv_id);
      return buf;
   }
   return strdup("This conversation has no summary to expand.");
}

/* Text others wrote can sit in rows read back: a stored email or page (its own
 * frame, @p frame), or anything a conversation that read outside text quotes or
 * paraphrased.  The whole result then goes in a frame, which also makes the
 * turn's memory treat it as outside text.  Nothing is refused; a conversation
 * that can't be judged (stored before the kind was recorded, or a failed read)
 * is framed.  @p convs are the conversations the rows came from. */
static void frame_result(const char *frame,
                         bool outside_row,
                         const int64_t *convs,
                         int n_convs,
                         int user_id) {
   for (int i = 0; !frame && i < n_convs; i++) {
      int conv_outside = OUTSIDE_NONE;
      const bool clean = !outside_row &&
                         conv_db_get_outside(convs[i], user_id, &conv_outside) == AUTH_DB_SUCCESS &&
                         outside_is_clean(conv_outside);
      if (!clean) {
         frame = TOOL_FRAME_CONVERSATION;
      }
   }
   if (frame) {
      llm_tools_result_third_party(frame);
   }
}

/* Conversation @p conv_id's messages @p start_id..@p end_id, read for the
 * model, rows capped and the text budgeted. */
static char *expand_range(int64_t conv_id,
                          int64_t start_id,
                          int64_t end_id,
                          int user_id,
                          int64_t turn_conv) {
   OLOG_INFO("context_expand: expanding msgs %lld-%lld from conv %lld for user %d",
             (long long)start_id, (long long)end_id, (long long)conv_id, user_id);

   expand_ctx_t ec = { 0 };
   ec.zone = user_tz(user_id); /* before the read: it takes the database lock */
   ec.capacity = EXPAND_CHAR_BUDGET + 256 + EXPAND_NOTE_MAX;
   ec.buf = malloc(ec.capacity);
   if (!ec.buf)
      return strdup(TOOL_RESULT_ERROR_MARK "Error: memory allocation failed.");

   int header_len = snprintf(
       ec.buf, ec.capacity, "Original messages %lld-%lld from conversation %lld (times in %s):\n\n",
       (long long)start_id, (long long)end_id, (long long)conv_id, tz_name(ec.zone));
   if (header_len < 0)
      header_len = 0;
   if (header_len >= ec.capacity)
      header_len = ec.capacity - 1;
   ec.offset = header_len;

   /* A private conversation's messages come back only into its own lineage
    * (private_readable); ownership is checked either way. */
   const bool include_private = private_readable(conv_id, turn_conv, user_id);
   int rc = conv_db_get_messages_by_range(conv_id, user_id, start_id, end_id, EXPAND_MAX_ROWS + 1,
                                          include_private, expand_message_cb, &ec);

   if (rc == AUTH_DB_FORBIDDEN) {
      free(ec.buf);
      return strdup(TOOL_RESULT_ERROR_MARK "Error: access denied to that conversation.");
   }
   if (rc != AUTH_DB_SUCCESS) {
      free(ec.buf);
      return strdup(TOOL_RESULT_ERROR_MARK "Error: failed to retrieve messages.");
   }

   if (ec.count == 0) {
      free(ec.buf);
      char none[256];
      snprintf(none, sizeof(none), "No messages found in the specified range.%s", unsaved_note());
      return strdup(none);
   }

   /* A cut names the last row shown: the model's next read starts after it. */
   if (ec.budget_cut || ec.rows_cut) {
      snprintf(ec.buf + ec.offset, ec.capacity - ec.offset,
               "\n[... %s: the first %d messages shown, the last of them id %lld; for more, "
               "ask for a range starting at id %lld]",
               ec.budget_cut ? "truncated at token budget" : "more messages in this range",
               ec.count, (long long)ec.last_id, (long long)ec.last_id + 1);
   }

   OLOG_INFO("context_expand: returned %d messages (%d bytes)", ec.count, ec.offset);
   frame_result(ec.frame, ec.outside_row, &conv_id, 1, user_id);

   return ec.buf;
}

/* The model named a range of ids (with a conversation, or this turn's). */
static char *expand_ids(int64_t conv_id, int64_t start_id, int64_t end_id) {
   if (start_id <= 0 || end_id <= 0)
      return strdup(TOOL_RESULT_ERROR_MARK
                    "Error: start_id and end_id are required (positive integers).");
   if (end_id < start_id)
      return strdup(TOOL_RESULT_ERROR_MARK "Error: end_id must be >= start_id.");

   int user_id = tool_get_current_user_id();
   if (user_id <= 0)
      return strdup(TOOL_RESULT_ERROR_MARK "Error: no authenticated user.");

   /* The conversation this turn belongs to, and whether the model named one. */
   const int64_t turn_conv = turn_conversation();

   /* If conversation_id not provided, use current or its parent */
   if (conv_id <= 0) {
      session_t *session = session_get_command_context();
      if (session) {
         conv_id = session_turn_conversation(session); /* this turn's, not the view */
         if (conv_id > 0) {
            conversation_t conv = { 0 };
            if (conv_db_get(conv_id, user_id, &conv) == AUTH_DB_SUCCESS) {
               if (conv.continued_from > 0)
                  conv_id = conv.continued_from;
               conv_free(&conv);
            }
         }
      }
      if (conv_id <= 0)
         return strdup(TOOL_RESULT_ERROR_MARK
                       "Error: conversation_id required (could not determine from context).");
   }

   return expand_range(conv_id, start_id, end_id, user_id, turn_conv);
}

/* ---- Finding where something was said ---- */

/* One hit's line as listed ("#id (conversation n) time role: ...snippet..."). */
#define SEARCH_LINE_MAX (SEARCH_SNIPPET_BEFORE + SEARCH_SNIPPET_AFTER + EXPAND_TIME_MAX + 96)
/* Conversations one search reads: the turn's and the one it continues. */
#define SEARCH_MAX_CONVS 2

/* A hit, ranked with those of the other conversation searched before the cut. */
typedef struct {
   int64_t id;
   int score; /* how many of the words it holds */
   char line[SEARCH_LINE_MAX];
} search_hit_t;

typedef struct {
   search_hit_t *hits;
   int count;
   int max;
   const tz_t *zone;
   const char *const *terms;
   int n_terms;
   bool outside_row;
} search_ctx_t;

/* The most words held first, then the newest (the order each read returns). */
static int hit_order(const void *a, const void *b) {
   const search_hit_t *x = a;
   const search_hit_t *y = b;
   if (x->score != y->score) {
      return y->score - x->score;
   }
   return y->id > x->id ? 1 : (y->id < x->id ? -1 : 0);
}

/* Where in @p text the earliest of @p terms starts (ASCII case folded, as the
 * search matched), or 0. */
static size_t first_match(const char *text, const char *const *terms, int n_terms) {
   const char *best = NULL;
   for (int i = 0; i < n_terms; i++) {
      const char *at = strcasestr(text, terms[i]);
      if (at && (!best || at < best)) {
         best = at;
      }
   }
   return best ? (size_t)(best - text) : 0;
}

/* One hit: its id, time and role, and the text around its first match on one
 * line, cut on whole characters. */
static int search_hit_cb(const conversation_message_t *msg, void *ctx) {
   search_ctx_t *sc = (search_ctx_t *)ctx;
   if (sc->count >= sc->max) {
      return 1;
   }
   const char *text = msg->content ? msg->content : "";
   const size_t len = strlen(text);
   const size_t at = first_match(text, sc->terms, sc->n_terms);
   size_t from = at > SEARCH_SNIPPET_BEFORE ? at - SEARCH_SNIPPET_BEFORE : 0;
   size_t to = len - at > SEARCH_SNIPPET_AFTER ? at + SEARCH_SNIPPET_AFTER : len;
   while (from > 0 && from < len && ((unsigned char)text[from] & 0xC0) == 0x80) {
      from++;
   }
   while (to < len && to > from && ((unsigned char)text[to] & 0xC0) == 0x80) {
      to--;
   }
   char snippet[SEARCH_SNIPPET_BEFORE + SEARCH_SNIPPET_AFTER + 1];
   size_t n = 0;
   for (size_t i = from; i < to && n < sizeof(snippet) - 1; i++) {
      const char c = text[i];
      snippet[n++] = (c == '\n' || c == '\r' || c == '\t') ? ' ' : c;
   }
   snippet[n] = '\0';

   char when[EXPAND_TIME_MAX];
   format_time(sc->zone, msg->created_at, when);
   /* Every hit names its conversation: a read without one goes to the parent
    * of a continued conversation (expand_ids), not the one searched first. */
   search_hit_t *hit = &sc->hits[sc->count++];
   hit->id = msg->id;
   hit->score = 0;
   for (int i = 0; i < sc->n_terms; i++) {
      hit->score += strcasestr(text, sc->terms[i]) != NULL;
   }
   snprintf(hit->line, sizeof(hit->line), "#%lld (conversation %lld) %s %s: %s%s%s\n",
            (long long)msg->id, (long long)msg->conversation_id, when, msg->role,
            from > 0 ? "..." : "", snippet, to < len ? "..." : "");
   /* A hit is a few lines of this conversation's own message, not the stored
    * page or email it may quote: outside text in it frames the whole result as
    * the conversation's (frame_result), never as the page's. */
   sc->outside_row = sc->outside_row || llm_third_party_present(text) != NULL ||
                     row_has_outside_marker(msg);
   return 0;
}

/* @p query's words, lowercased (ASCII) in place, quotes around them dropped,
 * each once; the count. */
static int split_terms(char *query, const char *terms[CONV_SEARCH_MAX_TERMS]) {
   int n = 0;
   char *save = NULL;
   for (char *w = strtok_r(query, " \t\r\n", &save); w && n < CONV_SEARCH_MAX_TERMS;
        w = strtok_r(NULL, " \t\r\n", &save)) {
      while (*w == '"' || *w == '\'') {
         w++;
      }
      size_t wl = strlen(w);
      while (wl > 0 && (w[wl - 1] == '"' || w[wl - 1] == '\'')) {
         w[--wl] = '\0';
      }
      if (wl == 0) {
         continue;
      }
      for (char *c = w; *c; c++) {
         if (*c >= 'A' && *c <= 'Z') {
            *c = (char)(*c - 'A' + 'a');
         }
      }
      bool seen = false;
      for (int i = 0; i < n && !seen; i++) {
         seen = strcmp(terms[i], w) == 0;
      }
      if (!seen) {
         terms[n++] = w;
      }
   }
   return n;
}

/* @p text (a since/until) in @p zone; an until given as a bare date reaches
 * the end of that day.  False for text that isn't a date. */
static bool parse_bound(const char *text, const tz_t *zone, bool until, time_t *out) {
   if (!text[0]) {
      *out = 0;
      return true;
   }
   /* A date is required: a bare clock time would read as its next coming. */
   if (strchr(text, '-') == NULL || !tz_parse(text, zone, out)) {
      return false;
   }
   if (until && strchr(text, ':') == NULL) {
      struct tm tm;
      tz_local(zone, *out, &tm);
      tm.tm_mday += 1;
      *out = tz_mktime(zone, &tm);
   }
   return true;
}

/* This turn's conversation and the one it continues, or the one named. */
static int lineage(int64_t named, int64_t turn_conv, int user_id, int64_t convs[2]) {
   if (named > 0) {
      convs[0] = named;
      return 1;
   }
   if (turn_conv <= 0) {
      return 0;
   }
   convs[0] = turn_conv;
   conversation_t conv = { 0 };
   int n = 1;
   if (conv_db_get(turn_conv, user_id, &conv) == AUTH_DB_SUCCESS && conv.continued_from > 0) {
      convs[n++] = conv.continued_from;
   }
   conv_free(&conv);
   return n;
}

/* The messages of a time window, read as a range: the earliest conversation
 * of @p convs (the one continued comes before its continuation) with any
 * there that may be read into this turn, and a line naming the other's when
 * it has some too. */
static char *expand_window(const int64_t *convs,
                           int n_convs,
                           int64_t start_id,
                           int64_t end_id,
                           time_t since,
                           time_t until,
                           int user_id,
                           int64_t turn_conv) {
   int64_t first[SEARCH_MAX_CONVS] = { 0 };
   int64_t last[SEARCH_MAX_CONVS] = { 0 };
   for (int i = 0; i < n_convs && i < SEARCH_MAX_CONVS; i++) {
      /* A private conversation outside this turn's lineage shows no rows
       * (expand_range): never the window picked over one that would. */
      bool is_private = false;
      if (conv_db_is_private(convs[i], user_id, &is_private) == AUTH_DB_SUCCESS && is_private &&
          !private_readable(convs[i], turn_conv, user_id)) {
         continue;
      }
      const int rc = conv_db_ids_in_window(convs[i], user_id, since, until, &first[i], &last[i]);
      if (rc == AUTH_DB_FORBIDDEN) {
         return strdup(TOOL_RESULT_ERROR_MARK "Error: access denied to that conversation.");
      }
      if (rc != AUTH_DB_SUCCESS) {
         return strdup(TOOL_RESULT_ERROR_MARK "Error: failed to retrieve messages.");
      }
      first[i] = start_id > first[i] ? start_id : first[i];
      last[i] = end_id > 0 && end_id < last[i] ? end_id : last[i];
   }
   for (int i = n_convs - 1; i >= 0; i--) {
      if (i >= SEARCH_MAX_CONVS || first[i] <= 0 || last[i] < first[i]) {
         continue;
      }
      char *read = expand_range(convs[i], first[i], last[i], user_id, turn_conv);
      const int other = i - 1; /* the continuation, read after */
      if (!read || other < 0 || first[other] <= 0 || last[other] < first[other]) {
         return read;
      }
      char note[192];
      const int n = snprintf(note, sizeof(note),
                             "\n[Conversation %lld also has messages in that time, ids "
                             "%lld-%lld: read them with its conversation_id.]",
                             (long long)convs[other], (long long)first[other],
                             (long long)last[other]);
      const size_t len = strlen(read);
      char *both = n > 0 ? realloc(read, len + (size_t)n + 1) : NULL;
      if (!both) {
         return read;
      }
      memcpy(both + len, note, (size_t)n + 1);
      return both;
   }
   char none[256];
   snprintf(none, sizeof(none), "No messages in that time.%s", unsaved_note());
   return strdup(none);
}

/* Search (query) or a time window (since/until) over this turn's conversation
 * and the one it continues, or the one named. */
static char *locate(int64_t conv_id,
                    int64_t start_id,
                    int64_t end_id,
                    char *query,
                    const char *since_text,
                    const char *until_text) {
   const int user_id = tool_get_current_user_id();
   if (user_id <= 0) {
      return strdup(TOOL_RESULT_ERROR_MARK "Error: no authenticated user.");
   }
   const tz_t *zone = user_tz(user_id);
   time_t since = 0;
   time_t until = 0;
   if (!parse_bound(since_text, zone, false, &since) ||
       !parse_bound(until_text, zone, true, &until)) {
      return strdup(TOOL_RESULT_ERROR_MARK "Error: since and until take a date (YYYY-MM-DD) or a "
                                           "date and time (YYYY-MM-DD HH:MM).");
   }
   const int64_t turn_conv = turn_conversation();
   int64_t convs[2];
   const int n_convs = lineage(conv_id, turn_conv, user_id, convs);
   if (n_convs == 0) {
      return strdup(TOOL_RESULT_ERROR_MARK
                    "Error: conversation_id required (could not determine from context).");
   }

   char shown[SEARCH_QUERY_MAX];
   safe_strscpy(shown, query);
   const char *terms[CONV_SEARCH_MAX_TERMS] = { 0 };
   const int n_terms = split_terms(query, terms);
   if (n_terms == 0) {
      return expand_window(convs, n_convs, start_id, end_id, since, until, user_id, turn_conv);
   }

   /* What follows the turn's compaction point is in view: a search that names
    * no ids looks where the model can't see, what the summaries replaced. */
   int64_t in_view_after = 0;
   bool turn_searched = false;
   for (int i = 0; i < n_convs; i++) {
      turn_searched = turn_searched || convs[i] == turn_conv;
   }
   if (start_id <= 0 && end_id <= 0 && turn_conv > 0 && turn_searched) {
      conversation_t tc = { 0 };
      if (conv_db_get(turn_conv, user_id, &tc) == AUTH_DB_SUCCESS) {
         in_view_after = tc.context_watermark_msg_id;
      }
      conv_free(&tc);
      /* A compaction this turn applied is saved with the turn: until then the
       * database's point is behind what the model sees. */
      const int64_t live = session_prefix_compacted_through(session_get_command_context(),
                                                            turn_conv);
      in_view_after = live > in_view_after ? live : in_view_after;
   }
   /* Each conversation's best SEARCH_MAX_HITS, ranked together before the cut:
    * a strong match in the one continued is never crowded out. */
   search_hit_t *hits = calloc((size_t)SEARCH_MAX_HITS * SEARCH_MAX_CONVS, sizeof(*hits));
   if (!hits) {
      return strdup(TOOL_RESULT_ERROR_MARK "Error: memory allocation failed.");
   }
   search_ctx_t sc = {
      .hits = hits,
      .max = SEARCH_MAX_HITS * SEARCH_MAX_CONVS,
      .zone = zone,
      .terms = terms,
      .n_terms = n_terms,
   };
   int64_t searched[SEARCH_MAX_CONVS];
   int n_searched = 0;
   for (int i = 0; i < n_convs && i < SEARCH_MAX_CONVS; i++) {
      conv_search_t s = {
         .n_terms = n_terms,
         .start_id = start_id,
         .end_id = convs[i] == turn_conv && in_view_after > 0 ? in_view_after : end_id,
         .since = since,
         .until = until,
         .limit = SEARCH_MAX_HITS,
         .include_private = private_readable(convs[i], turn_conv, user_id),
         .skip_tool = "context_expand",
      };
      memcpy(s.terms, terms, sizeof(s.terms));
      const int rc = conv_db_search_messages(convs[i], user_id, &s, search_hit_cb, &sc);
      if (rc == AUTH_DB_FORBIDDEN) {
         free(hits);
         return strdup(TOOL_RESULT_ERROR_MARK "Error: access denied to that conversation.");
      }
      if (rc != AUTH_DB_SUCCESS) {
         free(hits);
         return strdup(TOOL_RESULT_ERROR_MARK "Error: failed to search messages.");
      }
      searched[n_searched++] = convs[i];
   }
   OLOG_INFO("context_expand: search of %d term(s) found %d message(s)", n_terms, sc.count);
   if (sc.count == 0) {
      free(hits);
      char none[SEARCH_QUERY_MAX + 256];
      snprintf(none, sizeof(none), "No messages match \"%s\"%s.%s", shown,
               in_view_after > 0 ? " in what the summaries replaced (messages still in view "
                                   "were not searched)"
                                 : "",
               unsaved_note());
      return strdup(none);
   }
   qsort(hits, (size_t)sc.count, sizeof(*hits), hit_order);
   const int shown_hits = sc.count < SEARCH_MAX_HITS ? sc.count : SEARCH_MAX_HITS;
   const size_t capacity = (size_t)shown_hits * SEARCH_LINE_MAX + SEARCH_QUERY_MAX + 512;
   char *buf = malloc(capacity);
   if (!buf) {
      free(hits);
      return strdup(TOOL_RESULT_ERROR_MARK "Error: memory allocation failed.");
   }
   int w = snprintf(buf, capacity,
                    "Messages matching \"%s\" (the most matching first; times in %s)%s:\n", shown,
                    tz_name(zone), in_view_after > 0 ? ", from what the summaries replaced" : "");
   size_t off = w > 0 ? (size_t)w : 0;
   for (int i = 0; i < shown_hits && off < capacity; i++) {
      w = snprintf(buf + off, capacity - off, "%s", hits[i].line);
      off += w > 0 ? (size_t)w : 0;
   }
   free(hits);
   if (off < capacity) {
      snprintf(buf + off, capacity - off,
               "\nTo read one in context, expand a range around its ID (start_id/end_id, with "
               "its conversation_id).%s",
               unsaved_note());
   }
   frame_result(NULL, sc.outside_row, searched, n_searched, user_id);
   return buf;
}

/* Summary node @p node_id: its text, and the nodes it replaced (ids and
 * ranges, to read in turn). */
static char *node_read(int64_t node_id) {
   const int user_id = tool_get_current_user_id();
   if (user_id <= 0) {
      return strdup(TOOL_RESULT_ERROR_MARK "Error: no authenticated user.");
   }
   summary_node_t node = { 0 };
   /* One answer for a node that isn't there and one that isn't the user's (or
    * is private text leaving its lineage): node ids are sequential, and whose
    * exist is not the model's to learn. */
   if (summary_node_get(node_id, &node) != AUTH_DB_SUCCESS ||
       !summary_readable(node.conversation_id, turn_conversation(), user_id)) {
      summary_node_free(&node);
      return strdup(TOOL_RESULT_ERROR_MARK "Error: summary node not found.");
   }
   summary_node_info_t all[INDEX_MAX_NODES];
   int n = 0;
   if (summary_node_replaced(node.id, all, INDEX_MAX_NODES, &n) != AUTH_DB_SUCCESS) {
      n = 0;
   }
   const size_t cap = (node.summary_text ? strlen(node.summary_text) : 0) +
                      (size_t)n * INDEX_LINE_MAX + 512;
   char *buf = malloc(cap);
   if (!buf) {
      summary_node_free(&node);
      return strdup(TOOL_RESULT_ERROR_MARK "Error: memory allocation failed.");
   }
   char by[REPLACED_BY_MAX] = "";
   if (node.superseded_by > 0) {
      snprintf(by, sizeof(by), ", replaced by node %lld", (long long)node.superseded_by);
   }
   int w = snprintf(buf, cap,
                    "Summary node %lld (depth %d, L%d, msgs %lld-%lld, conv %lld%s):\n\n%s\n",
                    (long long)node.id, node.depth, node.level + 1, (long long)node.msg_id_start,
                    (long long)node.msg_id_end, (long long)node.conversation_id, by,
                    node.summary_text ? node.summary_text : "(empty)");
   size_t off = w > 0 && (size_t)w < cap ? (size_t)w : 0;
   for (int i = 0; i < n; i++) {
      w = snprintf(buf + off, cap - off, "%s node %lld (msgs %lld-%lld)",
                   i ? "," : "\nIt replaced:", (long long)all[i].id, (long long)all[i].msg_id_start,
                   (long long)all[i].msg_id_end);
      off += w > 0 && (size_t)w < cap - off ? (size_t)w : 0;
   }
   if (n > 0) {
      snprintf(buf + off, cap - off, ". Read one with node_id.\n");
   } else {
      snprintf(buf + off, cap - off,
               "\nIts messages: start_id %lld, end_id %lld with conversation_id %lld.\n",
               (long long)node.msg_id_start, (long long)node.msg_id_end,
               (long long)node.conversation_id);
   }
   OLOG_INFO("context_expand: returned node %lld (depth %d)", (long long)node.id, node.depth);
   /* The conversation it was made from: outside text it paraphrases frames the
    * result, as a read of its rows would. */
   const int64_t source = node.conversation_id;
   summary_node_free(&node);
   frame_result(NULL, false, &source, 1, user_id);
   return buf;
}

static char *context_expand_callback(const char *action, char *value, int *should_respond) {
   (void)action;
   *should_respond = 1;

   char tmp[32];
   int64_t start_id = 0, end_id = 0, conv_id = 0, node_id = 0;

   if (value && tool_param_extract_custom(value, "start_id", tmp, sizeof(tmp)))
      start_id = atoll(tmp);
   if (value && tool_param_extract_custom(value, "end_id", tmp, sizeof(tmp)))
      end_id = atoll(tmp);
   if (value && tool_param_extract_custom(value, "conversation_id", tmp, sizeof(tmp)))
      conv_id = atoll(tmp);
   if (value && tool_param_extract_custom(value, "node_id", tmp, sizeof(tmp)))
      node_id = atoll(tmp);
   char query[SEARCH_QUERY_MAX] = "";
   char since[SEARCH_TIME_TEXT_MAX] = "";
   char until[SEARCH_TIME_TEXT_MAX] = "";
   if (value) {
      tool_param_extract_custom(value, "query", query, sizeof(query));
      tool_param_extract_custom(value, "since", since, sizeof(since));
      tool_param_extract_custom(value, "until", until, sizeof(until));
   }

   /* Looking for something (words, a time): before the no-ids default below,
    * which lists the summaries. */
   if (node_id <= 0 && (query[0] || since[0] || until[0])) {
      return locate(conv_id, start_id, end_id, query, since, until);
   }

   /* Nothing named: the conversation's summaries, to choose from. */
   if (node_id <= 0 && start_id <= 0 && end_id <= 0) {
      return summary_index();
   }

   if (node_id > 0) {
      return node_read(node_id);
   }

   return expand_ids(conv_id, start_id, end_id);
}
