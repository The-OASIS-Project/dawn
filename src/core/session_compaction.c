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
 * A session's compaction, summarized ahead and applied at a turn seam
 * (session_compaction.h).
 */

#include "core/session_compaction.h"

#include <json-c/json.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "auth/auth_db.h"
#include "config/dawn_config.h"
#include "core/prefix_in_force.h"
#include "core/session_history.h"
#include "core/session_prefix.h"
#include "core/user_tz.h"
#include "llm/llm_compaction.h"
#include "llm/llm_compaction_range.h"
#include "llm/llm_context.h"
#include "llm/llm_history_kind.h"
#include "llm/llm_history_rows.h"
#include "llm/llm_tool_defs.h"
#include "llm/llm_tool_images.h"
#include "llm/llm_tool_images_render.h"
#include "llm/llm_turn_blocks.h"
#include "logging.h"
#include "tts/text_to_speech.h"

/* Seconds after one compaction finishes before the next may start: a history
 * that keeps missing would otherwise pay a summary every turn. */
#define COMPACTION_COOLDOWN_SEC 60

/* Fewer messages than this past the system prompt aren't worth summarizing. */
#define COMPACTION_MIN_MESSAGES 4

/* How often a turn waiting on a running summary looks at its own cancel. */
#define COMPACTION_WAIT_TICK_MS 50

/* The worker's stack: the summarizer's request is built on the heap. */
#define COMPACTION_WORKER_STACK (256 * 1024)

void session_compaction_commit_merge(session_compaction_commit_t *into,
                                     session_compaction_commit_t *older) {
   if (!older->summary) {
      session_compaction_commit_free(older);
      return;
   }
   if (!into->summary) {
      session_compaction_commit_free(into);
      *into = *older;
      memset(older, 0, sizeof(*older));
      return;
   }
   /* Saved before it, a node of its own: the live stack holds it as an entry
    * of its own too. */
   session_compaction_commit_t *kept = malloc(sizeof(*kept));
   if (!kept) {
      OLOG_ERROR("compaction: out of memory keeping an unsaved summary; it is not saved");
      session_compaction_commit_free(older);
      return;
   }
   *kept = *older;
   memset(older, 0, sizeof(*older));
   session_compaction_commit_t **tail = &into->older;
   while (*tail) {
      tail = &(*tail)->older;
   }
   *tail = kept;
}

void session_compaction_commit_free(session_compaction_commit_t *c) {
   if (!c) {
      return;
   }
   session_compaction_commit_t *older = c->older;
   free(c->summary);
   json_object_put(c->tail_calls);
   json_object_put(c->removed_tools);
   memset(c, 0, sizeof(*c));
   while (older) {
      session_compaction_commit_t *next = older->older;
      older->older = NULL;
      session_compaction_commit_free(older);
      free(older);
      older = next;
   }
}

/* The client's "context compacted" marker.  The WebUI replaces this (a surface
 * without one has nothing to show it on). */
__attribute__((weak)) void session_compaction_client_notice(session_t *session,
                                                            int64_t conv_id,
                                                            int tokens_before,
                                                            int tokens_after,
                                                            int count,
                                                            const char *summary,
                                                            int level) {
   (void)session;
   (void)conv_id;
   (void)tokens_before;
   (void)tokens_after;
   (void)count;
   (void)summary;
   (void)level;
}

/* What one summary's runner (the worker, or a turn summarizing first) owns:
 * nothing of it is the session's, so nothing is freed from under it. */
typedef struct {
   session_t *session;
   struct json_object *input;        /* the range, copied */
   char *context;                    /* the conversation's summaries so far, or NULL */
   int kept_tokens;                  /* what the history keeps beside the summary */
   int window_tokens;                /* the window the history must fit: the next turn's model */
   llm_compaction_calibration_t cal; /* how that model reads this conversation */
   char tag[32];
   session_llm_config_t config; /* the summarizer */
   llm_type_t type;
   cloud_provider_t provider;
   char model[64];
   /* What drove it: the images (their limit and the share that triggers),
    * and whether the tokens did too. */
   bool images_over;
   bool tokens_over;
   llm_image_limit_t image_limit;
   float image_fraction;
   session_compaction_label_t label; /* what its summary's label names */
} compaction_run_t;

static void run_free(compaction_run_t *run) {
   if (run) {
      json_object_put(run->input);
      free(run->context);
      free(run);
   }
}

/* Where @p hist's messages start: past its leading system messages. */
static int messages_start(struct json_object *hist) {
   const int len = (int)json_object_array_length(hist);
   int start = 0;
   while (start < len && llm_history_role_is(json_object_array_get_idx(hist, start), "system")) {
      start++;
   }
   return start;
}

/* A turn opens here: the user's question, or DAWN's (a continuation's). */
static bool is_question_at(struct json_object *hist, int i) {
   return llm_history_is_question(json_object_array_get_idx(hist, i));
}

/* The first question in (@p from, @p len), or -1. */
static int question_after(struct json_object *hist, int from, int len) {
   for (int j = from + 1; j < len; j++) {
      if (is_question_at(hist, j)) {
         return j;
      }
   }
   return -1;
}

/* The newest question in (@p start, @p from], or @p start. */
static int question_at_or_before(struct json_object *hist, int start, int from) {
   for (int j = from; j > start; j--) {
      if (is_question_at(hist, j)) {
         return j;
      }
   }
   return start;
}

/* The texts of @p n @p entries as the stack renders them (heap), or NULL
 * when there are none or out of memory. */
static char *stack_render(const llm_summary_entry_t *entries, int n) {
   const char **texts = n > 0 ? calloc((size_t)n, sizeof(*texts)) : NULL;
   for (int i = 0; texts && i < n; i++) {
      texts[i] = entries[i].text;
   }
   char *stack = texts ? llm_history_summary_stack(texts, n) : NULL;
   free(texts);
   return stack;
}

/* Caller holds history_mutex.  Release the range's refs. */
static void clear_range_locked(session_t *session) {
   session_compaction_t *c = &session->compaction;
   session_release_ref_locked(session, c->first);
   session_release_ref_locked(session, c->last);
   session_release_ref_locked(session, c->hist);
   c->first = c->last = c->hist = NULL;
   c->count = 0;
}

/* Caller holds history_mutex.  The range of @p hist to summarize, pinned, and
 * copied into @p run for the summarizer: from its first message to where the
 * kept part starts (a turn; with nothing to keep, the newest question).  A
 * surface that saves turn by turn summarizes only rows already saved: a message
 * a turn record still holds ends the range at the question before it, and the
 * range must end on a row whose id is known (or a tool exchange, whose rows are
 * found by call id). */
/* What says a row of @p hist was saved since: its newest saved row id, or, for
 * a history saved whole (no row has an id until the voice save), its length. */
static int64_t saved_mark(const session_t *session, struct json_object *hist, int len) {
   if (session_saved_whole(session)) {
      return len;
   }
   int64_t newest = 0;
   for (int i = 0; i < len; i++) {
      const int64_t id = llm_compaction_row_id(json_object_array_get_idx(hist, i));
      newest = id > newest ? id : newest;
   }
   return newest;
}

/* Images alone drove a plan and the range it could take holds none.  The
 * saved-row pull-back can't be bounded (past an unsaved row a reload couldn't
 * tell where the range ends), so the plan waits: none is made again for this
 * conversation until a row is saved, when the pull-back reaches further. */
static void images_stall_locked(session_t *session, int64_t conv, int64_t mark) {
   session_compaction_t *c = &session->compaction;
   c->images_stalled = true;
   c->images_stall_conv = conv;
   c->images_stall_mark = mark;
   if (!c->images_stall_logged || c->images_logged_conv != conv) {
      c->images_stall_logged = true;
      c->images_logged_conv = conv;
      OLOG_INFO("Session %u: its images are all in what a compaction keeps or in rows not "
                "saved yet; none made until a turn's rows are saved",
                session->session_id);
   }
}

static bool plan_locked(session_t *session, struct json_object *hist, compaction_run_t *run) {
   session_compaction_t *c = &session->compaction;
   const int len = json_object_is_type(hist, json_type_array) ? (int)json_object_array_length(hist)
                                                              : 0;
   const int start = messages_start(hist);
   if (len - start < COMPACTION_MIN_MESSAGES) {
      return false;
   }
   const bool images_only = run->images_over && !run->tokens_over;
   const int64_t conv = atomic_load(&session->history_conversation_id);
   const int64_t mark = images_only ? saved_mark(session, hist, len) : 0;
   if (images_only && c->images_stalled && c->images_stall_conv == conv &&
       c->images_stall_mark == mark) {
      return false; /* nothing saved since: the same plan */
   }
   int end = llm_compaction_keep_start(hist, start, LLM_COMPACTION_KEEP_EXCHANGES * 2);
   if (end <= start) {
      /* A tool exchange fills what would be kept: keep the newest question on. */
      end = question_at_or_before(hist, start, len - 1);
   }
   /* Images drove it: the cut goes on, a turn at a time (the newest question
    * always kept), until what is kept leaves room for one more, or the next
    * seam would compact again for the same images. */
   while (run->images_over && end > start && end < len &&
          llm_tool_images_range_over(hist, end, len, &run->image_limit, run->image_fraction)) {
      const int next = question_after(hist, end, len);
      if (next < 0) {
         break;
      }
      end = next;
   }
   if (!session_saved_whole(session)) {
      for (int i = start; i < end; i++) {
         if (session_prefix_owns_locked(session, json_object_array_get_idx(hist, i))) {
            end = question_at_or_before(hist, start, i);
            break;
         }
      }
      /* The range ends on a saved row, or on a tool exchange (its rows are
       * found by call id): past anything else unsaved, a reload couldn't tell
       * where it ends, so it ends at the turn before. */
      while (end > start) {
         struct json_object *last = json_object_array_get_idx(hist, end - 1);
         if (llm_compaction_row_id(last) > 0 || llm_compaction_is_tool_exchange(last)) {
            break;
         }
         end = question_at_or_before(hist, start, end - 1);
      }
      llm_compaction_summary_ids(hist, start, end, &run->label.first_id, &run->label.last_id);
      if (run->label.last_id <= 0) {
         return false;
      }
   }
   if (end - start < 2) {
      return false;
   }
   /* Images alone drove it and the range holds none: summarizing it frees no
    * room for one (they are all in what must be kept, or past a row not yet
    * saved), so nothing is, until a row is saved. */
   if (images_only) {
      int in_range = 0;
      llm_history_image_totals(hist, start, end, &in_range, NULL);
      if (in_range == 0) {
         images_stall_locked(session, conv, mark);
         return false;
      }
   }
   c->images_stalled = false;

   /* The summaries this range opens with (earlier compactions') stay beside
    * the new one: they are its context, never restated.  A tool-set change's
    * definitions are appended again at the seam that applies this
    * (prefix_tools.h). */
   llm_summary_entry_t *entries = NULL;
   const int holder = llm_history_summary_holder(hist, start, end);
   const int n_entries = holder >= 0
                             ? llm_history_summary_entries(
                                   json_object_array_get_idx(hist, (size_t)holder), &entries)
                             : 0;
   char *context = n_entries > 0 ? stack_render(entries, n_entries) : NULL;
   free(entries);
   struct json_object *input = n_entries == 0 || context ? llm_compaction_input(hist, start, end)
                                                         : NULL;
   if (!input) {
      free(context);
      return false;
   }
   const int stack_tokens = context ? (int)((strlen(context) + 20) / 4) : 0;
   run->input = input;
   run->context = context;
   /* The conversation the range's rows are in: a pinned turn's, or the one the
    * session holds. */
   run->label.conv_id = hist == session->turn_history           ? session->turn_pin_conv
                        : hist == session->conversation_history ? conv
                                                                : 0;
   /* A history saved whole has no times on its messages: its range began where
    * the last leaf's was planned, or with the history. */
   run->label.began_at = c->voice_leaf_count > 0 ? c->voice_leaves[c->voice_leaf_count - 1].until
                         : session->context_started_at ? session->context_started_at
                                                       : session->created_at;
   run->label.planned_at = time(NULL);
   /* What stays beside the summary: the rest of the history, and the stack. */
   run->kept_tokens = llm_compaction_estimate_range(hist, 0, start) +
                      llm_compaction_estimate_range(hist, end, len) + stack_tokens;
   const char *tag = llm_history_tag(hist);
   snprintf(run->tag, sizeof(run->tag), "%s", tag ? tag : "");
   snprintf(c->tag, sizeof(c->tag), "%s", run->tag);
   c->hist = json_object_get(hist);
   c->first = json_object_get(json_object_array_get_idx(hist, start));
   c->last = json_object_get(json_object_array_get_idx(hist, end - 1));
   c->count = end - start;
   return true;
}

/* Caller holds history_mutex.  Take the session to RUNNING with a plan of @p
 * hist in @p run, or leave it as it was (false). */
static bool start_locked(session_t *session, struct json_object *hist, compaction_run_t *run) {
   session_compaction_t *c = &session->compaction;
   if (c->closed) {
      return false;
   }
   int expected = COMPACTION_IDLE;
   if (!atomic_compare_exchange_strong(&c->state, &expected, COMPACTION_RUNNING)) {
      return false;
   }
   atomic_store(&c->cancel, false);
   if (!plan_locked(session, hist, run)) {
      atomic_store(&c->state, COMPACTION_IDLE);
      c->last_at = time(NULL);
      return false;
   }
   return true;
}

/* @p body behind the label @p label names (summary_node_labelled): the rows of
 * its own range and their times, or for a history saved whole when its range
 * began and when it was planned.  Sets @p label's start; takes the database
 * lock (the span, user_tz), so no other lock but history_mutex may be held.
 * NULL when out of memory. */
static char *labelled(session_compaction_label_t *label, const char *body) {
   int64_t start = label->first_id;
   time_t first = label->began_at;
   time_t last = label->planned_at;
   if (label->last_id > 0 && summary_node_span(label->conv_id, label->first_id, label->last_id,
                                               false, &start, &first, &last) != AUTH_DB_SUCCESS) {
      start = label->first_id;
      first = last = 0; /* the label names the rows alone */
   }
   char *out = summary_node_labelled(body, start, label->last_id, first, last,
                                     user_tz(label->user_id));
   if (out) {
      label->start = label->last_id > 0 ? (start > 0 ? start : label->last_id) : 0;
   }
   return out;
}

/* Summarize the planned range (no lock held).  Returns the summary, without
 * its label, or NULL (cancelled, or every level failed). */
static char *summarize(const session_t *session,
                       const compaction_run_t *run,
                       const atomic_bool *cancel,
                       int *level_out) {
   llm_compaction_level_t level = LLM_COMPACT_NORMAL;
   /* The summary's tokens are this session's, though it runs on none. */
   const uint32_t usage_prev = llm_context_set_usage_session(session->session_id);
   char *summary = llm_context_summarize(run->input, run->context, run->kept_tokens,
                                         run->window_tokens, &run->cal,
                                         run->tag[0] ? run->tag : NULL, &run->config, cancel,
                                         &level);
   llm_context_set_usage_session(usage_prev);
   *level_out = (int)level;
   return summary;
}

/* The end of a summary, run or sync (@p body NULL: none), labelled here, no
 * lock held: ready to apply, or given up.  Takes @p body. */
static void finish(session_t *session, compaction_run_t *run, char *body, int level) {
   session_compaction_t *c = &session->compaction;
   char *summary = NULL;
   if (body) {
      run->label.user_id = session_effective_user_id(session);
      summary = labelled(&run->label, body);
   }
   pthread_mutex_lock(&session->history_mutex);
   if (summary && !atomic_load(&c->cancel) && !c->closed && c->hist) {
      c->summary = summary;
      c->summary_body = body;
      c->label = run->label;
      c->level = level;
      atomic_store(&c->state, COMPACTION_READY);
      OLOG_INFO("Session %u: a summary of %d message(s) is ready (L%d)", session->session_id,
                c->count, level + 1);
   } else {
      free(summary);
      free(body);
      clear_range_locked(session);
      atomic_store(&c->state, COMPACTION_IDLE);
      c->last_at = time(NULL);
   }
   pthread_mutex_unlock(&session->history_mutex);
}

static void *worker(void *arg) {
   compaction_run_t *run = arg;
   session_t *session = run->session;
   session_compaction_t *c = &session->compaction;
   /* Its own cancel: a teardown's, never the turn's (the summary outlives it). */
   llm_set_cancel_flag_ex(&c->cancel, false);

   int level = 0;
   char *summary = atomic_load(&c->cancel) ? NULL : summarize(session, run, &c->cancel, &level);
   finish(session, run, summary, level);

   llm_set_cancel_flag(NULL);
   run_free(run);
   session_release(session);
   return NULL;
}

/* A worker that finished (or never ran) is joined before another starts. */
static void join_finished(session_t *session) {
   if (atomic_exchange(&session->compaction.thread_active, false)) {
      pthread_join(session->compaction.thread_id, NULL);
   }
}

/* The summarizer and the window of the model @p cfg resolves to. */
static bool run_model(compaction_run_t *run, const session_llm_config_t *cfg) {
   llm_resolved_config_t resolved;
   if (llm_resolve_config(cfg, &resolved) != 0) {
      return false;
   }
   run->config = *cfg;
   run->type = resolved.type;
   run->provider = resolved.cloud_provider;
   snprintf(run->model, sizeof(run->model), "%s", resolved.model ? resolved.model : "");
   return true;
}

/* Whether @p hist's images reach @p fraction of what one request to the
 * model may carry (models.toml [max_request_images]); @p run (may be NULL)
 * keeps the limit, for the cut. */
static bool images_over(session_t *session,
                        struct json_object *hist,
                        llm_type_t type,
                        cloud_provider_t provider,
                        const char *model,
                        float fraction,
                        compaction_run_t *run) {
   llm_image_limit_t limit;
   (void)llm_tool_images_request_limit(type, provider, model, &limit);
   const bool over = llm_tool_images_history_over(hist, &limit, fraction);
   if (over) {
      OLOG_INFO("Session %u: its images reach %.0f%% of the model's per-request limit (%d images, "
                "%lld bytes)",
                session->session_id, fraction * 100.0f, limit.count, (long long)limit.bytes);
   }
   if (run) {
      run->images_over = over;
      run->image_limit = limit;
      run->image_fraction = fraction;
   }
   return over;
}

void session_compaction_trigger(session_t *session,
                                struct json_object *hist,
                                llm_type_t type,
                                cloud_provider_t provider,
                                const char *model) {
   if (!session || !hist || session->type == SESSION_TYPE_JOB) {
      return;
   }
   session_compaction_t *c = &session->compaction;
   /* A summary waiting for a history the session no longer runs won't be
    * applied: it goes, and this one may start. */
   if (atomic_load(&c->state) == COMPACTION_READY) {
      pthread_mutex_lock(&session->history_mutex);
      if (c->hist != session->conversation_history && c->hist != session->turn_history) {
         session_compaction_drop_locked(session);
      }
      pthread_mutex_unlock(&session->history_mutex);
   }
   /* A switch waits for the next seam, which judges it against the new model. */
   if (atomic_load(&c->state) != COMPACTION_IDLE || atomic_load(&c->switched) ||
       (c->last_at > 0 && time(NULL) - c->last_at < COMPACTION_COOLDOWN_SEC)) {
      return;
   }
   compaction_run_t *run = calloc(1, sizeof(*run));
   if (!run) {
      return;
   }
   run->tokens_over = llm_context_over_threshold(session->session_id, hist, 0, type, provider,
                                                 model, g_config.llm.compact_soft_threshold);
   (void)images_over(session, hist, type, provider, model, g_config.llm.compact_soft_threshold,
                     run);
   session_llm_config_t cfg;
   session_get_llm_config(session, &cfg);
   if ((!run->tokens_over && !run->images_over) || !run_model(run, &cfg)) {
      free(run);
      return;
   }
   run->session = session;
   run->window_tokens = llm_context_get_size(type, provider, model);
   llm_context_calibration(session->session_id, type, provider, model, &run->cal);
   join_finished(session);

   /* Planned and started under the lock, so a teardown either sees the worker
    * (and joins it) or closes before it starts. */
   pthread_mutex_lock(&session->history_mutex);
   if (!start_locked(session, hist, run)) {
      pthread_mutex_unlock(&session->history_mutex);
      run_free(run);
      return;
   }
   const int count = c->count;
   session_retain(session);
   pthread_attr_t attr;
   pthread_attr_init(&attr);
   pthread_attr_setstacksize(&attr, COMPACTION_WORKER_STACK);
   const bool started = pthread_create(&c->thread_id, &attr, worker, run) == 0;
   pthread_attr_destroy(&attr);
   if (started) {
      atomic_store(&c->thread_active, true);
   }
   pthread_mutex_unlock(&session->history_mutex);
   if (!started) {
      OLOG_ERROR("Session %u: couldn't start the compaction worker", session->session_id);
      finish(session, run, NULL, 0);
      run_free(run);
      session_release(session);
      return;
   }
   OLOG_INFO("Session %u: summarizing %d message(s) ahead (soft threshold %.0f%%)",
             session->session_id, count, g_config.llm.compact_soft_threshold * 100.0f);
}

/* The history a turn about to begin will run on. */
static struct json_object *turn_history_locked(session_t *session) {
   return session->turn_history ? session->turn_history : session->conversation_history;
}

void session_compaction_prepare(session_t *session, int extra_tokens) {
   if (!session) {
      return;
   }
   session_compaction_t *c = &session->compaction;
   session_llm_config_t cfg;
   session_get_llm_config(session, &cfg);
   compaction_run_t *run = calloc(1, sizeof(*run));
   if (!run || !run_model(run, &cfg)) {
      free(run);
      return;
   }
   run->session = session;
   /* The history must fit the model this turn runs. */
   const llm_type_t type = run->type;
   const cloud_provider_t provider = run->provider;
   char model[sizeof(run->model)];
   snprintf(model, sizeof(model), "%s", run->model);
   const char *m = model[0] ? model : NULL;
   run->window_tokens = llm_context_get_size(type, provider, m);
   llm_context_calibration(session->session_id, type, provider, m, &run->cal);

   /* A switch made last turn is judged at this seam and no later: it is
    * summarized (if it must be) with the model switched from, which the
    * history fits. */
   pthread_mutex_lock(&session->history_mutex);
   const bool switched = atomic_exchange(&c->switched, false);
   session_llm_config_t from = c->switched_from;
   struct json_object *hist = json_object_get(turn_history_locked(session));
   pthread_mutex_unlock(&session->history_mutex);

   /* Its tokens, or its images: a turn's tool loop can't compact, so the
    * history must leave room for an image before it starts. */
   if (hist) {
      run->tokens_over = llm_context_over_threshold(session->session_id, hist, extra_tokens, type,
                                                    provider, m, llm_context_hard_threshold());
      (void)images_over(session, hist, type, provider, m, 1.0f, run);
   }
   if (!run->tokens_over && !run->images_over) {
      session_release_ref(session, hist);
      run_free(run);
      return;
   }
   if (switched && !run_model(run, &from)) {
      (void)run_model(run, &cfg);
   }
   /* A summary on its way is waited for, as long as this turn is: a Stop, a
    * barge-in or a teardown ends the wait, and the summary with it (the turn
    * that needed it is going). */
   if (atomic_load(&c->state) == COMPACTION_RUNNING && atomic_load(&c->thread_active)) {
      /* The global interrupt is the local mic's barge-in: no other surface's. */
      const bool barge_in = session->type == SESSION_TYPE_LOCAL;
      while (atomic_load(&c->state) == COMPACTION_RUNNING) {
         if (atomic_load(&session->cancel_requested) ||
             (barge_in && llm_is_interrupt_requested())) {
            atomic_store(&c->cancel, true);
            session_release_ref(session, hist);
            run_free(run);
            return;
         }
         const struct timespec tick = { 0, COMPACTION_WAIT_TICK_MS * 1000000L };
         nanosleep(&tick, NULL);
      }
      join_finished(session);
   }
   pthread_mutex_lock(&session->history_mutex);
   if (atomic_load(&c->state) == COMPACTION_READY && c->hist == hist && !switched) {
      pthread_mutex_unlock(&session->history_mutex);
      session_release_ref(session, hist);
      run_free(run);
      return;
   }
   if (atomic_load(&c->state) == COMPACTION_READY) {
      /* Of another history, or made to fit the model switched from. */
      session_compaction_drop_locked(session);
   }
   const bool planned = start_locked(session, hist, run);
   const int count = c->count;
   pthread_mutex_unlock(&session->history_mutex);
   session_release_ref(session, hist);
   if (!planned) {
      run_free(run);
      return;
   }

   OLOG_WARNING("Session %u: the history reaches its window; summarizing %d message(s) first",
                session->session_id, count);
   if (session->type == SESSION_TYPE_LOCAL) {
      text_to_speech((char *)"Compacting my memory. Just a moment.");
   }
   /* On this turn's thread, and the turn's cancel (a Stop, a teardown, and for
    * the local mic a barge-in) stops it, transfer and all. */
   void *prev_cancel = llm_get_cancel_flag();
   llm_set_cancel_flag_ex(&session->cancel_requested, session->type == SESSION_TYPE_LOCAL);
   int level = 0;
   char *summary = summarize(session, run, &session->cancel_requested, &level);
   llm_set_cancel_flag_ex(prev_cancel, !session_is_background(session));
   finish(session, run, summary, level);
   run_free(run);
}

bool session_compaction_apply_locked(session_t *session,
                                     struct json_object *hist,
                                     session_compaction_commit_t *out) {
   memset(out, 0, sizeof(*out));
   if (!session || !hist) {
      return false;
   }
   session_compaction_t *c = &session->compaction;
   if (atomic_load(&c->state) != COMPACTION_READY || c->hist != hist) {
      return false; /* none, or another history's: it waits for that one */
   }
   /* The range must still be where it was: its first message the first past
    * the system prompt, its last where it ended. */
   const int len = (int)json_object_array_length(hist);
   const int start = messages_start(hist);
   const int end = start + c->count;
   if (end > len || json_object_array_get_idx(hist, start) != c->first ||
       json_object_array_get_idx(hist, end - 1) != c->last) {
      OLOG_INFO("Session %u: the history changed under its summary; dropped", session->session_id);
      session_compaction_drop_locked(session);
      return false;
   }

   llm_compaction_summary_ids(hist, start, end, &out->first_id, &out->last_id);
   if (!session_saved_whole(session) && out->last_id > c->label.last_id) {
      /* Rows of its range were saved after its label was made: the label
       * names them too, as what is sent is what is stored. */
      c->label.first_id = out->first_id;
      c->label.last_id = out->last_id;
      char *again = labelled(&c->label, c->summary_body);
      if (again) {
         free(c->summary);
         c->summary = again;
      }
   }
   out->summary = c->summary;
   c->summary = NULL;
   free(c->summary_body);
   c->summary_body = NULL;
   out->span_start = c->label.start;
   out->level = c->level;
   out->count = c->count;
   out->tokens_before = llm_context_estimate_tokens(hist);
   out->tail_calls = llm_compaction_tail_call_ids(hist, start, end);
   out->kept_first_id = llm_compaction_kept_first_id(hist, end);

   if (session_saved_whole(session)) {
      /* Saved at the voice save, before what is kept: the rows each message
       * becomes, without the reasoning a compaction leaves behind anyway.  A
       * tool result's images stay on its row by id (LLM_HISTORY_ROW_IMAGES_KEY),
       * so the voice save stores and binds them with the rest, and the unbound
       * sweep sees them held meanwhile (session_images_held). */
      if (!c->voice_removed) {
         c->voice_removed = json_object_new_array();
      }
      for (int i = start; c->voice_removed && i < end; i++) {
         struct json_object *msg = json_object_array_get_idx(hist, i);
         if (llm_history_role_is(msg, "system") && llm_history_kind_of(msg) == MESSAGE_KIND_NONE) {
            continue; /* a prompt is saved with the conversation, not as a row */
         }
         struct json_object *rows = json_object_new_array();
         if (!rows) {
            continue;
         }
         (void)llm_history_rows_append_text(msg, rows);
         json_object_array_add(c->voice_removed, rows);
      }
      /* Its leaf, saved as its own node at the voice save. */
      session_voice_leaf_t *grown = realloc(c->voice_leaves,
                                            ((size_t)c->voice_leaf_count + 1) * sizeof(*grown));
      char *leaf = grown ? strdup(out->summary) : NULL;
      if (grown) {
         c->voice_leaves = grown;
      }
      if (leaf) {
         grown[c->voice_leaf_count++] = (session_voice_leaf_t){
            .summary = leaf,
            .level = out->level,
            .removed_end = c->voice_removed ? (int)json_object_array_length(c->voice_removed) : 0,
            .until = c->label.planned_at
         };
      } else {
         OLOG_ERROR("Session %u: out of memory keeping a summary for the voice save",
                    session->session_id);
      }
   }
   /* The tool definitions it summarizes away: appended again at this seam
    * from these rows (prefix_tools_apply), whatever the registry has now. */
   for (int i = start; i < end; i++) {
      struct json_object *msg = json_object_array_get_idx(hist, i);
      if (llm_history_kind_of(msg) != MESSAGE_KIND_TOOL_CHANGE) {
         continue;
      }
      struct json_object *defs = llm_tool_change_defs(msg);
      if (defs && !out->removed_tools) {
         out->removed_tools = json_object_new_array();
      }
      llm_tool_defs_merge(out->removed_tools, defs);
      json_object_put(defs);
   }
   /* A leaf of its range alone: added to the stack the range opened with,
    * rendered as a reload renders the conversation's nodes. */
   const int holder = llm_history_summary_holder(hist, start, end);
   struct json_object *opened = holder >= 0 ? json_object_get(
                                                  json_object_array_get_idx(hist, (size_t)holder))
                                            : NULL;
   json_object_array_del_idx(hist, (size_t)start, (size_t)c->count);
   llm_summary_entry_t *had = NULL;
   const int n_had = opened ? llm_history_summary_entries(opened, &had) : 0;
   llm_summary_entry_t *entries = n_had >= 0 ? calloc((size_t)n_had + 1, sizeof(*entries)) : NULL;
   if (entries) {
      if (n_had > 0) {
         memcpy(entries, had, (size_t)n_had * sizeof(*entries));
      }
      /* Its rows: what its label names; none yet for a history saved whole. */
      entries[n_had] = (llm_summary_entry_t){ .text = out->summary,
                                              .first = out->span_start,
                                              .last = out->last_id };
   }
   if (!entries ||
       llm_history_attach_summary(hist, start, entries, n_had + 1, c->tag[0] ? c->tag : NULL) < 0) {
      OLOG_ERROR("Session %u: out of memory putting the summary in place", session->session_id);
   }
   free(entries);
   free(had);
   json_object_put(opened);
   /* A declared boundary: nothing before it reads as it did. */
   (void)llm_history_drop_turn_blocks(hist);
   prefix_in_force_reset_to_history(hist);
   out->tokens_after = llm_context_estimate_tokens(hist);

   OLOG_INFO("Session %u: compaction applied: %d message(s) summarized (L%d)", session->session_id,
             c->count, out->level + 1);
   clear_range_locked(session);
   atomic_store(&c->state, COMPACTION_IDLE);
   atomic_fetch_add(&c->applied, 1);
   c->last_at = time(NULL);
   return true;
}

void session_compaction_rebind_locked(session_t *session,
                                      struct json_object *from,
                                      struct json_object *to) {
   session_compaction_t *c = &session->compaction;
   if (from && to && c->hist == from) {
      c->hist = json_object_get(to);
      session_release_ref_locked(session, from);
   }
}

void session_compaction_notify(session_t *session,
                               int64_t conv_id,
                               const session_compaction_commit_t *c) {
   if (session && c && c->summary) {
      session_compaction_client_notice(session, conv_id, c->tokens_before, c->tokens_after,
                                       c->count, c->summary, c->level);
   }
}

void session_compaction_drop_locked(session_t *session) {
   if (!session) {
      return;
   }
   session_compaction_t *c = &session->compaction;
   atomic_store(&c->cancel, true);
   if (atomic_load(&c->state) == COMPACTION_READY) {
      free(c->summary);
      c->summary = NULL;
      free(c->summary_body);
      c->summary_body = NULL;
      clear_range_locked(session);
      atomic_store(&c->state, COMPACTION_IDLE);
   }
   /* A running summary sees the cancel and gives up (finish). */
}

/* Caller holds history_mutex.  What a voice surface kept for its save. */
static void voice_free_locked(session_compaction_t *c) {
   json_object_put(c->voice_removed);
   c->voice_removed = NULL;
   for (int i = 0; i < c->voice_leaf_count; i++) {
      free(c->voice_leaves[i].summary);
   }
   free(c->voice_leaves);
   c->voice_leaves = NULL;
   c->voice_leaf_count = 0;
}

void session_compaction_reset_locked(session_t *session) {
   if (!session) {
      return;
   }
   session_compaction_t *c = &session->compaction;
   session_compaction_drop_locked(session);
   voice_free_locked(c);
   /* A new history starts with no stall: its length can't be compared with
    * the old one's mark. */
   c->images_stalled = false;
   c->images_stall_logged = false;
}

typedef struct {
   struct json_object *calls;
   int64_t last;
   int64_t below;
} tail_rows_t;

static int tail_row_cb(const conversation_message_t *msg, void *ctx) {
   tail_rows_t *t = ctx;
   if (t->below > 0 && msg->id >= t->below) {
      return 1; /* past the summarized part: the kept part starts here */
   }
   if (llm_compaction_row_in_calls(msg->role, msg->tool_calls, msg->tool_call_id, t->calls) &&
       msg->id > t->last) {
      t->last = msg->id;
   }
   return 0;
}

int64_t session_compaction_watermark(int64_t conv_id,
                                     int user_id,
                                     const session_compaction_commit_t *c) {
   if (!c || c->last_id <= 0 || conv_id <= 0 || user_id <= 0) {
      return c ? c->last_id : 0;
   }
   tail_rows_t t = { .calls = c->tail_calls, .last = c->last_id, .below = c->kept_first_id };
   if (t.calls && json_object_array_length(t.calls) > 0) {
      (void)conv_db_get_messages_after(conv_id, user_id, c->last_id, tail_row_cb, &t);
   }
   return t.last;
}

void session_compaction_note_switch(session_t *session, const session_llm_config_t *from) {
   if (!session || !from) {
      return;
   }
   session_compaction_t *c = &session->compaction;
   pthread_mutex_lock(&session->history_mutex);
   c->switched_from = *from;
   atomic_store(&c->switched, true);
   pthread_mutex_unlock(&session->history_mutex);
}

void session_compaction_teardown(session_t *session) {
   if (!session) {
      return;
   }
   session_compaction_t *c = &session->compaction;
   /* Closed first, under the lock a start takes: none starts after this, and
    * one started before it is seen and joined. */
   pthread_mutex_lock(&session->history_mutex);
   c->closed = true;
   atomic_store(&c->cancel, true);
   pthread_mutex_unlock(&session->history_mutex);
   join_finished(session);
   pthread_mutex_lock(&session->history_mutex);
   free(c->summary);
   c->summary = NULL;
   free(c->summary_body);
   c->summary_body = NULL;
   clear_range_locked(session);
   atomic_store(&c->state, COMPACTION_IDLE);
   voice_free_locked(c);
   pthread_mutex_unlock(&session->history_mutex);
}
