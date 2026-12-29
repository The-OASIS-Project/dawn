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
 * Admin-socket handler for ADMIN_MSG_CONV_RESUMMARIZE (dawn-admin conv
 * resummarize): a compacted conversation's summaries made again from the rows
 * they stand for, as leaves (summary_node_leaves), oldest first, each with the
 * leaves before it as its context as a live compaction gives them, by the
 * conversation's own model and the summary prompt of today.  For summaries made
 * before that prompt was sized to what they replace, or that each covered the
 * whole conversation.  Written all together as new nodes replacing the old
 * ones (which stay, readable by id), or not at all.
 */

#define _GNU_SOURCE /* POLLRDHUP */
#define ADMIN_SOCKET_INTERNAL_ALLOWED

#include <json-c/json.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "auth/admin_socket_internal.h"
#include "auth/auth_db.h"
#include "auth/auth_db_conv_prefix.h"
#include "core/conv_turn_lease.h"
#include "core/job_manager.h"
#include "core/session_manager.h"
#include "core/user_tz.h"
#include "dawn_error.h"
#include "llm/llm_compaction.h"
#include "llm/llm_compaction_range.h"
#include "llm/llm_context.h"
#include "llm/llm_history_kind.h"
#include "llm/llm_interface.h"
#include "llm/llm_selection.h"
#include "logging.h"
#include "memory/memory_history_loader.h"

/* The most leaves one conversation's rebuild makes (its reply lists each);
 * the superseded nodes they come from aren't counted. */
#define RESUMMARIZE_MAX_LEAVES 32

/* How often the watcher looks for a client that left or a daemon stopping. */
#define RESUMMARIZE_WATCH_MS 250

/* The request is no longer wanted once its client hangs up (Ctrl-C) or the
 * daemon stops: the summarizer's calls end and nothing is written. */
typedef struct {
   int fd;
   atomic_bool cancel;
   atomic_bool done;
} watch_t;

static void *watch_client(void *arg) {
   watch_t *w = arg;
   while (!atomic_load(&w->done) && !atomic_load(&w->cancel)) {
      struct pollfd p = { .fd = w->fd, .events = POLLRDHUP };
      const int r = poll(&p, 1, RESUMMARIZE_WATCH_MS);
      if (admin_socket_stopping() || (r > 0 && (p.revents & (POLLRDHUP | POLLHUP | POLLERR)))) {
         atomic_store(&w->cancel, true);
      }
   }
   return NULL;
}

static bool lease_should_stop(void *ctx) {
   return atomic_load(&((watch_t *)ctx)->cancel);
}

static int count_words(const char *s) {
   int words = 0;
   bool in_word = false;
   for (; *s; s++) {
      const bool space = *s == ' ' || *s == '\n' || *s == '\t' || *s == '\r';
      words += (!space && !in_word) ? 1 : 0;
      in_word = !space;
   }
   return words;
}

static void forget_point(session_t *session, void *ctx) {
   session_forget_history_point(session, *(const int64_t *)ctx);
}

/* Append to the reply, cut at its end. */
static void say(char *out, size_t size, size_t *off, const char *fmt, ...)
    __attribute__((format(printf, 4, 5)));
static void say(char *out, size_t size, size_t *off, const char *fmt, ...) {
   if (*off >= size - 1) {
      return;
   }
   va_list ap;
   va_start(ap, fmt);
   const int w = vsnprintf(out + *off, size - *off, fmt, ap);
   va_end(ap);
   if (w > 0) {
      *off += (size_t)w < size - *off ? (size_t)w : size - *off - 1;
   }
}

/* Leaf @p i's text: its rows (as found in @p hist) summarized again, with
 * the leaves before it (@p texts) as their context, labelled as a compaction
 * labels it (its own rows' ids and times).  Its first row into *@p first_out.
 * SUCCESS when it is a model's summary. */
static int rebuild_one(struct json_object *hist,
                       int64_t conv_id,
                       int user_id,
                       const summary_leaf_t *leaf,
                       char *const *texts,
                       int i,
                       const session_llm_config_t *cfg,
                       watch_t *w,
                       int *level_out,
                       char **text_out,
                       int64_t *first_out,
                       int *in_tokens_out) {
   int start = 0;
   int end = 0;
   if (!llm_compaction_rows_span(hist, leaf->first, leaf->last, &start, &end)) {
      return FAILURE;
   }
   char *context = i > 0 ? llm_history_summary_stack((const char *const *)texts, i) : NULL;
   struct json_object *input = (i == 0 || context) ? llm_compaction_input(hist, start, end) : NULL;
   if (!input) {
      free(context);
      return FAILURE;
   }
   *in_tokens_out = llm_compaction_estimate_range(input, 0, (int)json_object_array_length(input));
   llm_compaction_level_t level = LLM_COMPACT_NORMAL;
   char *body = llm_context_resummarize(input, context, llm_history_tag(hist), cfg, &w->cancel,
                                        &level);
   free(context);
   json_object_put(input);
   *level_out = (int)level;
   /* A mechanical summary means the model's calls failed: never written over
    * the model's own. */
   if (!body || level == LLM_COMPACT_DETERMINISTIC) {
      free(body);
      return FAILURE;
   }
   const int64_t first = llm_compaction_row_id(json_object_array_get_idx(hist, start));
   int64_t span_start = 0;
   time_t first_at = 0;
   time_t last_at = 0;
   if (summary_node_span(conv_id, first, leaf->last, false, &span_start, &first_at, &last_at) !=
       AUTH_DB_SUCCESS) {
      first_at = last_at = 0; /* the label names the rows alone */
   }
   *text_out = summary_node_labelled(body, first, leaf->last, first_at, last_at, user_tz(user_id));
   free(body);
   *first_out = first;
   return *text_out ? SUCCESS : FAILURE;
}

/* Make each leaf again, oldest first, into @p texts, @p levels and @p firsts;
 * lines for the reply into @p out.  SUCCESS when every one is a model's
 * summary. */
static int rebuild(struct json_object *hist,
                   int64_t conv_id,
                   int user_id,
                   const summary_leaf_t *leaves,
                   int n,
                   const session_llm_config_t *cfg,
                   watch_t *w,
                   char **texts,
                   int *levels,
                   int64_t *firsts,
                   char *out,
                   size_t out_size,
                   size_t *off) {
   int total_in = 0;
   int total_words = 0;
   for (int i = 0; i < n; i++) {
      int in_tokens = 0;
      const int rc = rebuild_one(hist, conv_id, user_id, &leaves[i], texts, i, cfg, w, &levels[i],
                                 &texts[i], &firsts[i], &in_tokens);
      if (atomic_load(&w->cancel)) {
         say(out, out_size, off, "Cancelled.\n");
         return FAILURE;
      }
      if (rc != SUCCESS) {
         say(out, out_size, off, "node %lld (msgs %lld-%lld): no summary made\n",
             (long long)leaves[i].node_id, (long long)leaves[i].first, (long long)leaves[i].last);
         return FAILURE;
      }
      const int words = count_words(texts[i]);
      say(out, out_size, off, "node %lld  msgs %lld-%lld  ~%d tokens in  %d words  L%d\n",
          (long long)leaves[i].node_id, (long long)firsts[i], (long long)leaves[i].last, in_tokens,
          words, levels[i] + 1);
      total_in += in_tokens;
      total_words += words;
   }
   say(out, out_size, off, "%d summaries: ~%d tokens in, %d words\n", n, total_in, total_words);
   return SUCCESS;
}

/* What condensing a rebuilt stack summarizes with: the conversation's own
 * model, as a rebuild's leaves. */
typedef struct {
   int64_t conv_id;
   int user_id;
   const char *tag;
   const session_llm_config_t *cfg;
} rebuild_model_t;

/* A condensed node's text (llm_condense_fn), labelled over its span. */
static char *condense_one(struct json_object *texts,
                          const char *context,
                          const llm_condensed_t *node,
                          void *ctx) {
   const rebuild_model_t *m = ctx;
   char *body = llm_context_condense(texts, context, m->tag, m->cfg, NULL, true);
   char *text = body ? summary_node_labelled_range(m->conv_id, body, node->first, node->last, 0, 0,
                                                   user_tz(m->user_id))
                     : NULL;
   free(body);
   return text;
}

/* The rebuilt stack (@p n leaves) condensed as a compaction condenses it, on
 * a @p window-token model, into @p out (room for @p n); lines for the reply
 * into @p out_text.  How many were made. */
static int condense_rebuilt(const rebuild_model_t *m,
                            const summary_leaf_t *leaves,
                            int n,
                            char *const *texts,
                            const int64_t *firsts,
                            int window,
                            llm_condensed_t *out,
                            char *out_text,
                            size_t out_size,
                            size_t *off) {
   llm_summary_entry_t stack[RESUMMARIZE_MAX_LEAVES];
   for (int i = 0; i < n; i++) {
      stack[i] = (llm_summary_entry_t){ .text = texts[i],
                                        .depth = leaves[i].depth,
                                        .first = firsts[i],
                                        .last = leaves[i].last };
   }
   int left = n;
   const int made = llm_compaction_condense(stack, &left, window, condense_one, (void *)m, out);
   for (int i = 0; i < made; i++) {
      say(out_text, out_size, off, "condensed  msgs %lld-%lld  depth %d  %d words\n",
          (long long)out[i].first, (long long)out[i].last, out[i].depth, count_words(out[i].text));
   }
   if (llm_compaction_stack_tokens(stack, left) > llm_compaction_stack_budget(window)) {
      say(out_text, out_size, off, "The stack stays over its budget (%d tokens).\n",
          llm_compaction_stack_budget(window));
   }
   return made;
}

/* Write them holding the conversation's lease (no turn runs on it meanwhile),
 * and have every session holding it build its history again at its next turn. */
static int write_all(int64_t conv_id,
                     int user_id,
                     int64_t watermark,
                     const summary_leaf_t *leaves,
                     int n,
                     char **texts,
                     const int *levels,
                     const int64_t *firsts,
                     const llm_condensed_t *condensed,
                     int n_condensed,
                     watch_t *w) {
   const uint64_t token = conv_turn_lease_new_token();
   if (conv_turn_lease_acquire(conv_id, CONV_TURN_LEASE_POST_SESSION, token, lease_should_stop,
                               w) != CONV_TURN_LEASE_GRANTED) {
      return FAILURE;
   }
   conv_compaction_save_t lf[RESUMMARIZE_MAX_LEAVES];
   for (int i = 0; i < n; i++) {
      lf[i] = (conv_compaction_save_t){ .summary = texts[i],
                                        .first_id = firsts[i],
                                        .last_id = leaves[i].last,
                                        .level = levels[i],
                                        .depth = leaves[i].depth };
   }
   conv_compaction_save_t cn[RESUMMARIZE_MAX_LEAVES];
   for (int i = 0; i < n_condensed; i++) {
      cn[i] = (conv_compaction_save_t){ .summary = condensed[i].text,
                                        .first_id = condensed[i].first,
                                        .last_id = condensed[i].last,
                                        .level = LLM_COMPACT_NORMAL,
                                        .depth = condensed[i].depth };
   }
   const int rc = conv_db_resummarize(conv_id, user_id, watermark, lf, n, cn, n_condensed);
   if (rc == AUTH_DB_SUCCESS) {
      int64_t conv = conv_id;
      session_manager_for_each_session_any(forget_point, &conv);
      job_manager_for_each_session(forget_point, &conv);
   }
   (void)conv_turn_lease_release(conv_id, token);
   return rc;
}

int handle_conv_resummarize_cmd(int client_fd, const char *payload, uint16_t payload_len) {
   size_t auth_size = 0;
   if (verify_admin_auth(payload, payload_len, &auth_size) != 0) {
      return send_response(client_fd, ADMIN_RESP_UNAUTHORIZED);
   }
   int64_t conv_id = 0;
   if ((size_t)payload_len != auth_size + sizeof(conv_id)) {
      return send_text_response(client_fd, ADMIN_RESP_FAILURE, "Usage: conv resummarize <id>");
   }
   memcpy(&conv_id, payload + auth_size, sizeof(conv_id));
   int user_id = 0;
   conversation_t conv;
   if (conv_db_owner(conv_id, &user_id) != AUTH_DB_SUCCESS ||
       conv_db_get(conv_id, user_id, &conv) != AUTH_DB_SUCCESS) {
      return send_text_response(client_fd, ADMIN_RESP_NOT_FOUND, "Conversation not found");
   }
   const int64_t watermark = conv.context_watermark_msg_id;
   session_llm_config_t cfg;
   llm_selection_from_row(conv.llm_type, conv.cloud_provider, conv.model, conv.thinking_mode,
                          conv.reasoning_effort, &cfg);

   char out[ADMIN_MSG_CONTENT_MAX + 1] = "";
   size_t off = 0;
   summary_leaf_t leaves[RESUMMARIZE_MAX_LEAVES];
   int n = 0;
   if (summary_node_leaves(conv_id, leaves, RESUMMARIZE_MAX_LEAVES, &n) != AUTH_DB_SUCCESS) {
      return send_text_response(client_fd, ADMIN_RESP_FAILURE,
                                "Its summaries couldn't be read, or it has too many to rebuild.");
   }
   if (n == 0 || watermark <= 0 || leaves[n - 1].last != watermark) {
      return send_text_response(client_fd, ADMIN_RESP_FAILURE,
                                "It has no summaries ending at its compaction point.");
   }
   if (llm_selection_problem(&cfg, out, sizeof(out)) != 0) {
      return send_text_response(client_fd, ADMIN_RESP_FAILURE, out);
   }
   llm_resolved_config_t resolved;
   int window = 0;
   if (llm_resolve_config(&cfg, &resolved) == 0) {
      say(out, sizeof(out), &off, "Model: %s\n", resolved.model ? resolved.model : "(default)");
      window = llm_context_get_size(resolved.type, resolved.cloud_provider, resolved.model);
   }
   struct json_object *hist = memory_history_request_context(conv_id, user_id, 0, NULL, NULL);
   if (!hist) {
      return send_text_response(client_fd, ADMIN_RESP_SERVICE_ERROR, "Its rows couldn't be read.");
   }

   OLOG_INFO("admin: rebuilding conversation %lld's %d summaries", (long long)conv_id, n);
   watch_t w = { .fd = client_fd };
   atomic_init(&w.cancel, false);
   atomic_init(&w.done, false);
   pthread_t watcher;
   const bool watching = pthread_create(&watcher, NULL, watch_client, &w) == 0;
   llm_set_cancel_flag_ex(&w.cancel, false);
   char *texts[RESUMMARIZE_MAX_LEAVES] = { 0 };
   int levels[RESUMMARIZE_MAX_LEAVES] = { 0 };
   int64_t firsts[RESUMMARIZE_MAX_LEAVES] = { 0 };
   int rc = rebuild(hist, conv_id, user_id, leaves, n, &cfg, &w, texts, levels, firsts, out,
                    sizeof(out), &off);
   /* Then condensed where it is over its budget, as a compaction condenses
    * the stack it appends to. */
   llm_condensed_t condensed[RESUMMARIZE_MAX_LEAVES];
   int n_condensed = 0;
   if (rc == SUCCESS) {
      const rebuild_model_t m = { conv_id, user_id, llm_history_tag(hist), &cfg };
      n_condensed = condense_rebuilt(&m, leaves, n, texts, firsts, window, condensed, out,
                                     sizeof(out), &off);
      if (atomic_load(&w.cancel)) {
         say(out, sizeof(out), &off, "Cancelled.\n");
         rc = FAILURE;
      }
   }
   llm_set_cancel_flag(NULL);
   json_object_put(hist);
   if (rc == SUCCESS) {
      rc = write_all(conv_id, user_id, watermark, leaves, n, texts, levels, firsts, condensed,
                     n_condensed, &w);
      say(out, sizeof(out), &off, "%s",
          rc == AUTH_DB_SUCCESS ? "Written.\n"
          : rc == AUTH_DB_NOT_FOUND
              ? "It changed meanwhile (compacted again or deleted); nothing written.\n"
              : "Not written.\n");
   } else {
      say(out, sizeof(out), &off, "Nothing written.\n");
   }
   atomic_store(&w.done, true);
   if (watching) {
      pthread_join(watcher, NULL);
   }
   for (int i = 0; i < n; i++) {
      free(texts[i]);
   }
   for (int i = 0; i < n_condensed; i++) {
      free(condensed[i].text);
   }
   OLOG_INFO("admin: conversation %lld's summaries %s", (long long)conv_id,
             rc == SUCCESS ? "rebuilt" : "left as they were");
   if (rc == SUCCESS) {
      char details[64];
      snprintf(details, sizeof(details), "conversation %lld", (long long)conv_id);
      auth_db_log_event("CONVERSATION_RESUMMARIZED", NULL, NULL, details);
   }
   return send_text_response(client_fd, rc == SUCCESS ? ADMIN_RESP_SUCCESS : ADMIN_RESP_FAILURE,
                             out);
}
