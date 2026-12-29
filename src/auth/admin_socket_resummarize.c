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
 * they stand for, oldest first, each with the one before it given first as a
 * live compaction gives it, by the conversation's own model and the summary
 * prompt of today.  For summaries made before that prompt was sized to what
 * they replace.  Written all together, or not at all.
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

/* The most summaries one conversation's rebuild takes (its reply lists each). */
#define RESUMMARIZE_MAX_NODES 32

/* How often the watcher looks for a client that left or a daemon stopping. */
#define RESUMMARIZE_WATCH_MS 250

/* A node, oldest first: its id and the rows it stands for. */
typedef struct {
   int64_t id;
   int64_t first;
   int64_t last;
} node_span_t;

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

/* The conversation's own summary nodes, oldest first (following each one's
 * prior back from the newest), their count into *@p n_out, and into
 * *@p seed_out (heap, or NULL) the summary of the conversation it continues
 * that the first one was made after.  FAILURE past RESUMMARIZE_MAX_NODES or on
 * a read failure. */
static int load_spans(int64_t conv_id, node_span_t *out, int *n_out, char **seed_out) {
   summary_node_t node;
   int n = 0;
   *n_out = 0;
   *seed_out = NULL;
   int rc = summary_node_get_latest(conv_id, &node);
   while (rc == AUTH_DB_SUCCESS && node.conversation_id == conv_id && n < RESUMMARIZE_MAX_NODES) {
      out[n++] = (node_span_t){ node.id, node.msg_id_start, node.msg_id_end };
      const int64_t prior = node.prior_node_id;
      summary_node_free(&node);
      rc = prior > 0 ? summary_node_get(prior, &node) : AUTH_DB_NOT_FOUND;
   }
   if (rc == AUTH_DB_SUCCESS) {
      /* The conversation this one continues (its summary opened this one's
       * history), or one past the cap. */
      const bool more = node.conversation_id == conv_id;
      if (!more && node.summary_text) {
         *seed_out = node.summary_text;
         node.summary_text = NULL;
      }
      summary_node_free(&node);
      if (more) {
         return FAILURE;
      }
   } else if (rc == AUTH_DB_FAILURE) {
      return FAILURE;
   }
   for (int i = 0; i < n / 2; i++) {
      const node_span_t t = out[i];
      out[i] = out[n - 1 - i];
      out[n - 1 - i] = t;
   }
   *n_out = n;
   return SUCCESS;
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

/* Make each summary again, oldest first, into @p texts and @p levels; lines
 * for the reply into @p out.  SUCCESS when every one is a model's summary. */
static int rebuild(struct json_object *hist,
                   const node_span_t *spans,
                   int n,
                   const char *seed,
                   const session_llm_config_t *cfg,
                   watch_t *w,
                   char **texts,
                   int *levels,
                   char *out,
                   size_t out_size,
                   size_t *off) {
   const char *tag = llm_history_tag(hist);
   int total_in = 0;
   int total_words = 0;
   for (int i = 0; i < n; i++) {
      int start = 0;
      int end = 0;
      if (!llm_compaction_rows_span(hist, spans[i].first, spans[i].last, &start, &end)) {
         say(out, out_size, off, "node %lld: none of its rows %lld-%lld are left\n",
             (long long)spans[i].id, (long long)spans[i].first, (long long)spans[i].last);
         return FAILURE;
      }
      /* The summary before it, as a live compaction's input has it: the one
       * just rebuilt, or for the first the continued conversation's. */
      const char *before = i > 0 ? texts[i - 1] : seed;
      char *earlier = before ? llm_history_summary_text(before, tag) : NULL;
      struct json_object *input = (!before || earlier)
                                      ? llm_compaction_input(hist, start, end, earlier)
                                      : NULL;
      free(earlier);
      if (!input) {
         say(out, out_size, off, "node %lld: out of memory\n", (long long)spans[i].id);
         return FAILURE;
      }
      const int in_tokens = llm_compaction_estimate_range(input, 0,
                                                          (int)json_object_array_length(input));
      llm_compaction_level_t level = LLM_COMPACT_NORMAL;
      texts[i] = llm_context_resummarize(input, tag, cfg, &w->cancel, &level);
      json_object_put(input);
      levels[i] = (int)level;
      if (atomic_load(&w->cancel)) {
         say(out, out_size, off, "Cancelled.\n");
         return FAILURE;
      }
      /* A mechanical summary means the model's calls failed: never written
       * over the model's own. */
      if (!texts[i] || level == LLM_COMPACT_DETERMINISTIC) {
         say(out, out_size, off, "node %lld: the model gave no summary\n", (long long)spans[i].id);
         return FAILURE;
      }
      const int words = count_words(texts[i]);
      say(out, out_size, off, "node %lld  msgs %lld-%lld  ~%d tokens in  %d words  L%d\n",
          (long long)spans[i].id, (long long)spans[i].first, (long long)spans[i].last, in_tokens,
          words, levels[i] + 1);
      total_in += in_tokens;
      total_words += words;
   }
   say(out, out_size, off, "%d summaries: ~%d tokens in, %d words\n", n, total_in, total_words);
   return SUCCESS;
}

/* The newest, which the conversation's requests carry, behind its label
 * (summary_node_labelled), as a compaction stores it. */
static int label_newest(int64_t conv_id, int user_id, int64_t watermark, char **text) {
   int64_t start = 0;
   time_t first = 0;
   time_t last = 0;
   if (summary_node_span(conv_id, 0, watermark, true, &start, &first, &last) != AUTH_DB_SUCCESS) {
      return FAILURE;
   }
   char *with = summary_node_labelled(*text, start, watermark, first, last, user_tz(user_id));
   if (!with) {
      return FAILURE;
   }
   free(*text);
   *text = with;
   return SUCCESS;
}

/* Write them holding the conversation's lease (no turn runs on it meanwhile),
 * and have every session holding it build its history again at its next turn. */
static int write_all(int64_t conv_id,
                     int user_id,
                     int64_t watermark,
                     const node_span_t *spans,
                     int n,
                     char **texts,
                     const int *levels,
                     watch_t *w) {
   const uint64_t token = conv_turn_lease_new_token();
   if (conv_turn_lease_acquire(conv_id, CONV_TURN_LEASE_POST_SESSION, token, lease_should_stop,
                               w) != CONV_TURN_LEASE_GRANTED) {
      return FAILURE;
   }
   conv_summary_rewrite_t rw[RESUMMARIZE_MAX_NODES];
   for (int i = 0; i < n; i++) {
      rw[i] = (conv_summary_rewrite_t){ spans[i].id, texts[i], levels[i] };
   }
   const int rc = conv_db_resummarize(conv_id, user_id, watermark, rw, n);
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
   conv_free(&conv);

   char out[ADMIN_MSG_CONTENT_MAX + 1] = "";
   size_t off = 0;
   node_span_t spans[RESUMMARIZE_MAX_NODES];
   int n = 0;
   char *seed = NULL;
   if (load_spans(conv_id, spans, &n, &seed) != SUCCESS) {
      return send_text_response(client_fd, ADMIN_RESP_FAILURE,
                                "Its summaries couldn't be read, or it has too many to rebuild.");
   }
   if (n == 0 || watermark <= 0 || spans[n - 1].last != watermark) {
      free(seed);
      return send_text_response(client_fd, ADMIN_RESP_FAILURE,
                                "It has no summaries ending at its compaction point.");
   }
   if (llm_selection_problem(&cfg, out, sizeof(out)) != 0) {
      free(seed);
      return send_text_response(client_fd, ADMIN_RESP_FAILURE, out);
   }
   llm_resolved_config_t resolved;
   if (llm_resolve_config(&cfg, &resolved) == 0) {
      say(out, sizeof(out), &off, "Model: %s\n", resolved.model ? resolved.model : "(default)");
   }
   struct json_object *hist = memory_history_request_context(conv_id, user_id, 0, NULL, NULL);
   if (!hist) {
      free(seed);
      return send_text_response(client_fd, ADMIN_RESP_SERVICE_ERROR, "Its rows couldn't be read.");
   }

   OLOG_INFO("admin: rebuilding conversation %lld's %d summaries", (long long)conv_id, n);
   watch_t w = { .fd = client_fd };
   atomic_init(&w.cancel, false);
   atomic_init(&w.done, false);
   pthread_t watcher;
   const bool watching = pthread_create(&watcher, NULL, watch_client, &w) == 0;
   llm_set_cancel_flag_ex(&w.cancel, false);
   char *texts[RESUMMARIZE_MAX_NODES] = { 0 };
   int levels[RESUMMARIZE_MAX_NODES] = { 0 };
   int rc = rebuild(hist, spans, n, seed, &cfg, &w, texts, levels, out, sizeof(out), &off);
   free(seed);
   llm_set_cancel_flag(NULL);
   json_object_put(hist);
   if (rc == SUCCESS && label_newest(conv_id, user_id, watermark, &texts[n - 1]) != SUCCESS) {
      say(out, sizeof(out), &off, "Its label couldn't be made.\n");
      rc = FAILURE;
   }
   if (rc == SUCCESS) {
      rc = write_all(conv_id, user_id, watermark, spans, n, texts, levels, &w);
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
