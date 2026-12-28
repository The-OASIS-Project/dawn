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
 * The tool loop's last call: an answer (tools off) by default, or a save.  Links
 * the real llm_tool_loop.c and tool_call_policy.c against a scripted provider and
 * a scripted batch runner that puts each call to the real policy check, so what a
 * save step refuses is what the policy refuses.  The daemon's own batch runner
 * (llm_tools.c) is not linked.
 */

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "core/llm_response_finalize.h"
#include "core/session_history.h"
#include "core/session_manager.h"
#include "core/tool_call_challenge.h"
#include "core/tool_call_policy.h"
#include "core/tool_result_store.h"
#include "llm/llm_cache_monitor.h"
#include "llm/llm_claude.h"
#include "llm/llm_claude_route.h"
#include "llm/llm_compaction.h"
#include "llm/llm_context.h"
#include "llm/llm_history_kind.h"
#include "llm/llm_interface.h"
#include "llm/llm_key_tag.h"
#include "llm/llm_openai.h"
#include "llm/llm_rate_limit.h"
#include "llm/llm_tool_history.h"
#include "llm/llm_tool_images.h"
#include "llm/llm_tool_loop.h"
#include "llm/llm_tool_views.h"
#include "llm/llm_tool_views_apply.h"
#include "llm/llm_tools.h"
#include "llm/llm_turn_blocks.h"
#include "logging.h"
#include "prompts.h"
#include "unity.h"

/* More calls than any turn may make, so an extra one shows. */
#define TEST_STEPS 25 /* a larger cap, as a job's */
#define TEST_MAX_CALLS (TEST_STEPS + 4)
#define TEST_NOTE "Last step: save what you found."
/* Input tokens each provider call adds to the session's total. */
#define TEST_TOKENS_PER_CALL 100
#define TEST_THINK_MS 3250   /* a reasoning time the stream measured */
#define TEST_THINK_TOKENS 42 /* a reasoning token count with no text */

/* The calls a scripted reply can make. */
#define TOOL_LOOKUP "lookup" /* fetch kind */
#define TOOL_SAVE "save"     /* state kind */
#define TOOL_FINISH "finish" /* state kind, ends the turn (skip_followup) */

/* What the provider replies with. */
typedef enum {
   SCRIPT_LOOKUP_AND_SAVE, /* every reply: a lookup and a save */
   SCRIPT_REPEAT_LAST,     /* as above, but the last reply repeats the one before it */
   SCRIPT_TEXT_AT,         /* text (no tools) at call s_at */
   SCRIPT_FINISH_AT,       /* a save and a finish at call s_at */
   SCRIPT_REPEAT_AT,       /* every reply a lookup and a save; call s_at repeats the one before */
   SCRIPT_WORDLESS_AT,     /* thinking alone (no text, no tools) at call s_at */
} script_t;

static session_t s_session;
static script_t s_script;
static int s_at;
static int s_calls;
static int s_sent_iteration[TEST_MAX_CALLS];
static bool s_note_last[TEST_MAX_CALLS];     /* the history's last entry was the note */
static bool s_cap_note_last[TEST_MAX_CALLS]; /* ... was the step-cap note */
static bool s_dup_note_last[TEST_MAX_CALLS]; /* ... was the repeated-call note */
static bool s_ask_note_last[TEST_MAX_CALLS]; /* ... was the ask for the outcome */
static int s_wordless_answers;   /* answer-only replies still to come back as thinking alone */
static const char *s_blank_text; /* the text a wordless reply carries (NULL: none) */
static bool s_calls_fail;        /* every call that runs reports a failure */
static int s_failing_answers;    /* answer-only calls still to fail (rc != 0) */
static bool s_silent;            /* every tool handles its own output (should_respond false) */
static int s_tools_when_off;     /* answer-only calls still to come back with tool calls */
static int s_window;             /* the model's window (0 = unknown) */
static int s_estimate;           /* every request's size estimate */
static int s_failed_seen;        /* the failed calls the last duplicate check was given */
static bool s_flag_in_call[TEST_MAX_CALLS]; /* the save-step flag during the call */
static int s_batches;
static int s_lookups_run[TEST_MAX_CALLS];
static int s_lookups_refused[TEST_MAX_CALLS];
static int s_saves_run[TEST_MAX_CALLS];
static bool s_flag_in_batch[TEST_MAX_CALLS];
static char s_prev_args[LLM_TOOLS_ARGS_LEN];  /* the provider's previous reply's first call */
static char s_batch_args[LLM_TOOLS_ARGS_LEN]; /* the last batch's first call */
static int s_last_error;
static bool s_quiet;
static int s_cache_iteration;
/* The reasoning the provider's first reply carries, and the saved reasoning JSON
 * the turn wrote for it (NULL = none). */
static const char *s_think_text;
static int s_think_ms;
static int s_think_tokens;
static struct json_object *s_saved_reasoning;

/* ── the scripted provider ───────────────────────────────────────────────── */

static void add_call(llm_tool_response_t *r, const char *name, const char *args) {
   tool_call_t *c = &r->tool_calls.calls[r->tool_calls.count];
   snprintf(c->id, sizeof(c->id), "call_%d_%d", s_calls, r->tool_calls.count);
   snprintf(c->name, sizeof(c->name), "%s", name);
   snprintf(c->arguments, sizeof(c->arguments), "%s", args);
   r->tool_calls.count++;
   r->has_tool_calls = true;
}

static bool history_ends_with(struct json_object *history, const char *text) {
   const int n = (int)json_object_array_length(history);
   if (n == 0) {
      return false;
   }
   struct json_object *content = NULL;
   return json_object_object_get_ex(json_object_array_get_idx(history, n - 1), "content",
                                    &content) &&
          json_object_is_type(content, json_type_string) &&
          strcmp(json_object_get_string(content), text) == 0;
}

static int scripted_provider(struct json_object *history,
                             const char *input_text,
                             const char *base_url,
                             const char *api_key,
                             const char *model,
                             void *chunk_callback,
                             void *callback_userdata,
                             int iteration,
                             llm_tool_response_t *result) {
   (void)input_text;
   (void)base_url;
   (void)api_key;
   (void)model;
   (void)chunk_callback;
   (void)callback_userdata;
   const int call = s_calls++;
   TEST_ASSERT_TRUE_MESSAGE(call < TEST_MAX_CALLS, "more provider calls than any turn makes");
   s_sent_iteration[call] = iteration;
   s_note_last[call] = history_ends_with(history, TEST_NOTE);
   s_cap_note_last[call] = history_ends_with(history, TOOL_LOOP_DIRECTIVE_ITERATION_CAP);
   s_dup_note_last[call] = history_ends_with(history, TOOL_LOOP_NOTE_DUPLICATE_CALL);
   s_ask_note_last[call] = history_ends_with(history, TOOL_LOOP_DIRECTIVE_REPORT_OUTCOME);
   s_flag_in_call[call] = atomic_load(&s_session.turn_save_step);

   /* Tools off: a server that honors it answers in words. */
   if (iteration >= LLM_TOOLS_MAX_ITERATIONS && s_tools_when_off > 0) {
      s_tools_when_off--; /* a server that calls tools anyway */
   } else if (iteration >= LLM_TOOLS_MAX_ITERATIONS) {
      if (s_failing_answers > 0) {
         s_failing_answers--;
         return 1;
      }
      if (s_wordless_answers > 0) {
         s_wordless_answers--;
         result->thinking_content = strdup("thought it over");
         result->text = s_blank_text ? strdup(s_blank_text) : NULL;
         return 0;
      }
      result->text = strdup("the answer");
      return 0;
   }
   const int step = call + 1;
   if (call == 0) {
      result->thinking_content = s_think_text ? strdup(s_think_text) : NULL;
      result->thinking_ms = s_think_ms;
      result->reasoning_tokens = s_think_tokens;
   }
   if (s_script == SCRIPT_TEXT_AT && step == s_at) {
      result->text = strdup("Done");
      return 0;
   }
   if (s_script == SCRIPT_WORDLESS_AT && step == s_at) {
      free(result->thinking_content);
      result->thinking_content = strdup("first thoughts");
      result->text = s_blank_text ? strdup(s_blank_text) : NULL;
      return 0;
   }
   char args[64];
   if ((s_script == SCRIPT_REPEAT_LAST && step == LLM_TOOLS_MAX_ITERATIONS + 1) ||
       (s_script == SCRIPT_REPEAT_AT && step == s_at)) {
      add_call(result, TOOL_LOOKUP, s_prev_args);
   } else {
      snprintf(args, sizeof(args), "{\"q\":\"query %d\"}", step);
      add_call(result, TOOL_LOOKUP, args);
   }
   add_call(result, TOOL_SAVE, "{\"claim\":\"a finding\"}");
   if (s_script == SCRIPT_FINISH_AT && step == s_at) {
      result->tool_calls.count = 0;
      add_call(result, TOOL_SAVE, "{\"claim\":\"a finding\"}");
      add_call(result, TOOL_FINISH, "{}");
   }
   snprintf(s_prev_args, sizeof(s_prev_args), "%s", result->tool_calls.calls[0].arguments);
   return 0;
}

/* ── the batch: each call decided by the real policy ─────────────────────── */

static tool_action_kind_t kind_of(const char *name) {
   return strcmp(name, TOOL_LOOKUP) == 0 ? TOOL_KIND_FETCH : TOOL_KIND_STATE;
}

int llm_tools_execute_all(const tool_call_list_t *calls,
                          tool_result_list_t *results,
                          llm_tools_batch_finish_fn finish,
                          void *userdata) {
   const int b = s_batches++;
   s_flag_in_batch[b] = atomic_load(&s_session.turn_save_step);
   results->count = calls->count;
   for (int i = 0; i < calls->count; i++) {
      const tool_call_t *c = &calls->calls[i];
      tool_result_t *r = &results->results[i];
      snprintf(r->tool_call_id, sizeof(r->tool_call_id), "%s", c->id);
      const tool_action_kind_t kind = kind_of(c->name);
      const tool_metadata_t meta = { .name = c->name };
      tool_call_verdict_t verdict;
      const bool allowed = tool_call_policy_check(&meta, NULL, NULL, NULL,
                                                  tool_call_policy_caller(), false,
                                                  &verdict) == TOOL_CALL_ALLOW;
      r->success = allowed;
      r->is_error = !allowed || s_calls_fail;
      r->kind = allowed ? kind : TOOL_KIND_ACT; /* as the real executor sets it */
      r->should_respond = !s_silent;
      snprintf(r->result, sizeof(r->result), "%s", allowed ? "ok" : "refused");
      if (allowed && strcmp(c->name, TOOL_FINISH) == 0) {
         r->skip_followup = true;
      }
      if (kind == TOOL_KIND_FETCH && allowed) {
         s_lookups_run[b]++;
      } else if (kind == TOOL_KIND_FETCH) {
         s_lookups_refused[b]++;
      } else if (allowed) {
         s_saves_run[b]++;
      }
   }
   if (calls->count > 0) {
      snprintf(s_batch_args, sizeof(s_batch_args), "%s", calls->calls[0].arguments);
   }
   if (finish) {
      finish(calls, results, userdata);
   }
   return 0;
}

bool llm_tools_is_duplicate_call(struct json_object *history,
                                 const char *tool_name,
                                 const char *tool_args,
                                 llm_history_format_t format,
                                 const llm_tools_failed_calls_t *failed) {
   s_failed_seen = failed ? failed->count : -1;
   (void)history;
   (void)tool_name;
   (void)format;
   /* A repeat of the call the last batch ran (the scripts' arguments are
    * otherwise all different). */
   return s_batches > 0 && strcmp(tool_args, s_batch_args) == 0;
}

void llm_tools_prepare_followup(const tool_result_list_t *results, tool_followup_context_t *ctx) {
   memset(ctx, 0, sizeof(*ctx));
   for (int i = 0; i < results->count; i++) {
      ctx->skip_followup |= results->results[i].skip_followup;
   }
   ctx->all_silent = s_silent;
   if (ctx->skip_followup) {
      ctx->direct_response = strdup("concluded");
   }
}

void llm_tool_response_free(llm_tool_response_t *response) {
   free(response->text);
   response->text = NULL;
   free(response->thinking_content);
   response->thinking_content = NULL;
   json_object_put(response->blocks);
   response->blocks = NULL;
   free(response->response_id);
   response->response_id = NULL;
}

/* ── history ─────────────────────────────────────────────────────────────── */

void session_history_append(struct json_object *history, struct json_object *msg) {
   json_object_array_add(history, msg);
}

void llm_history_set_kind(struct json_object *obj, message_kind_t kind) {
   (void)obj;
   (void)kind;
}

static void append_turn(struct json_object *history, const llm_tool_response_t *response) {
   struct json_object *m = json_object_new_object();
   json_object_object_add(m, "role", json_object_new_string("assistant"));
   json_object_object_add(m, "tool_calls",
                          json_object_new_int(response ? response->tool_calls.count : 0));
   json_object_array_add(history, m);
   struct json_object *t = json_object_new_object();
   json_object_object_add(t, "role", json_object_new_string("tool"));
   json_object_array_add(history, t);
}

void llm_tool_history_append_openai(struct json_object *history,
                                    const llm_tool_response_t *response,
                                    const tool_result_list_t *results) {
   (void)results;
   append_turn(history, response);
}

void llm_tool_history_append_claude(struct json_object *history,
                                    const llm_tool_response_t *response,
                                    const tool_result_list_t *results,
                                    const char *carrier) {
   (void)results;
   (void)carrier;
   append_turn(history, response);
}

void llm_tool_history_persist(struct session *s,
                              struct json_object *history,
                              int before_len,
                              const char *reasoning_json,
                              int iteration,
                              const tool_result_list_t *results) {
   (void)s;
   (void)history;
   (void)before_len;
   (void)results;
   if (iteration == 0 && reasoning_json) {
      s_saved_reasoning = json_tokener_parse(reasoning_json);
   }
}

struct json_object *llm_tool_history_blocks_as_run(const llm_tool_response_t *response,
                                                   bool calls_ran) {
   (void)response;
   (void)calls_ran;
   return NULL;
}

/* ── the session, as the loop and the policy see it ──────────────────────── */

session_t *session_get(uint32_t session_id) {
   (void)session_id;
   return &s_session;
}

session_t *session_get_for_reconnect(uint32_t session_id) {
   (void)session_id;
   return &s_session;
}

void session_release(session_t *session) {
   (void)session;
}

void session_metrics_totals(session_t *session, uint64_t *tokens_in_out, uint32_t *queries_out) {
   (void)session;
   if (tokens_in_out) {
      *tokens_in_out = (uint64_t)s_calls * TEST_TOKENS_PER_CALL;
   }
   if (queries_out) {
      *queries_out = (uint32_t)s_calls;
   }
}

session_t *session_get_command_context(void) {
   return &s_session;
}

bool session_turn_user_originated(session_t *session) {
   (void)session;
   return false;
}

bool session_turn_is_background(session_t *session) {
   (void)session;
   return false;
}

bool session_turn_carries_third_party(session_t *session) {
   (void)session;
   return false;
}

uint64_t session_turn_token(void) {
   return 1;
}

bool session_call_code_redeemed(void) {
   return false;
}

void session_set_call_code_redeemed(bool redeemed) {
   (void)redeemed;
}

bool tool_call_challenge_live_in_turn(int64_t channel_id, uint64_t turn_token) {
   (void)channel_id;
   (void)turn_token;
   return false;
}

/* The registry's action helpers, for the policy's check: a tool's kind is
 * its name's (kind_of). */
bool tool_action_canonical(const tool_metadata_t *meta,
                           const char *action,
                           char *out,
                           size_t out_len) {
   (void)meta;
   snprintf(out, out_len, "%s", action ? action : "");
   return true;
}

void tool_action_list(const tool_metadata_t *meta, char *out, size_t out_len) {
   (void)meta;
   if (out_len > 0) {
      out[0] = '\0';
   }
}

const char *tool_effective_action(const tool_metadata_t *meta, const char *action) {
   (void)meta;
   return action ? action : "";
}

tool_action_kind_t tool_action_kind(const tool_metadata_t *meta,
                                    const char *device,
                                    const char *action,
                                    const char *value) {
   (void)device;
   (void)action;
   (void)value;
   return kind_of(meta->name);
}

void tool_result_store_set_read_budget(struct session *session, size_t chars) {
   (void)session;
   (void)chars;
}

char *llm_response_clean(session_t *session, const char *raw) {
   (void)session;
   return strdup(raw);
}

/* ── the provider layer and the request budget, held still ───────────────── */

int llm_last_error(void) {
   return s_last_error;
}

void llm_set_last_error(int code) {
   s_last_error = code;
}

bool llm_error_is_transient(int code) {
   return code == LLM_ERR_TRANSIENT_NETWORK || code == LLM_ERR_UNREACHABLE;
}

bool llm_provider_errors_quiet(void) {
   return s_quiet;
}

void llm_set_provider_errors_quiet(bool quiet) {
   s_quiet = quiet;
}

int llm_get_current_resolved_config(llm_resolved_config_t *config_out) {
   (void)config_out;
   return FAILURE;
}

bool llm_uses_anthropic_messages(llm_type_t type,
                                 cloud_provider_t provider,
                                 const char *model,
                                 const char *base_url) {
   (void)type;
   (void)provider;
   (void)model;
   (void)base_url;
   return false;
}

int llm_claude_streaming_single_shot(struct json_object *conversation_history,
                                     const char *input_text,
                                     const char *base_url,
                                     const char *api_key,
                                     const char *model,
                                     llm_claude_text_chunk_callback chunk_callback,
                                     void *callback_userdata,
                                     int iteration,
                                     struct llm_tool_response *result) {
   return scripted_provider(conversation_history, input_text, base_url, api_key, model,
                            (void *)chunk_callback, callback_userdata, iteration, result);
}

int llm_openai_streaming_single_shot(struct json_object *conversation_history,
                                     const char *input_text,
                                     const char *base_url,
                                     const char *api_key,
                                     const char *model,
                                     llm_openai_text_chunk_callback chunk_callback,
                                     void *callback_userdata,
                                     int iteration,
                                     struct llm_tool_response *result) {
   return scripted_provider(conversation_history, input_text, base_url, api_key, model,
                            (void *)chunk_callback, callback_userdata, iteration, result);
}

void llm_request_carrier(const char *base_url, const char *api_key, char *out, size_t out_len) {
   (void)base_url;
   (void)api_key;
   if (out_len > 0) {
      out[0] = '\0';
   }
}

bool llm_interrupt_ctx_triggered(const llm_interrupt_ctx_t *ctx) {
   return ctx && ctx->session_flag && atomic_load(ctx->session_flag);
}

int llm_rate_limit_wait_ctx(const llm_interrupt_ctx_t *ctx) {
   (void)ctx;
   return 0;
}

int llm_sleep_with_interrupt_check_ctx(int total_ms, const llm_interrupt_ctx_t *ctx) {
   (void)total_ms;
   (void)ctx;
   return 0;
}

void llm_cache_monitor_set_iteration(int iteration) {
   s_cache_iteration = iteration;
}

int llm_cache_monitor_get_iteration(void) {
   return s_cache_iteration;
}

int llm_compaction_request_estimate(struct json_object *history, const char *input_text) {
   (void)history;
   (void)input_text;
   return 0;
}

int llm_context_estimate_tokens(struct json_object *history) {
   (void)history;
   return s_estimate;
}

int llm_context_get_size(llm_type_t type, cloud_provider_t provider, const char *model) {
   (void)type;
   (void)provider;
   (void)model;
   return s_window; /* 0, unknown: the room checks stand aside */
}

float llm_context_hard_threshold(void) {
   return 0.5f;
}

void llm_context_note_request(uint32_t session_id,
                              int estimate,
                              llm_type_t type,
                              cloud_provider_t provider,
                              const char *model) {
   (void)session_id;
   (void)estimate;
   (void)type;
   (void)provider;
   (void)model;
}

int llm_context_request_tokens(uint32_t session_id,
                               int estimate,
                               llm_type_t type,
                               cloud_provider_t provider,
                               const char *model) {
   (void)session_id;
   (void)type;
   (void)provider;
   (void)model;
   return estimate;
}

bool llm_tool_images_request_limit(llm_type_t type,
                                   cloud_provider_t provider,
                                   const char *model,
                                   llm_image_limit_t *out) {
   (void)type;
   (void)provider;
   (void)model;
   memset(out, 0, sizeof(*out));
   return false;
}

int llm_tool_images_cap_batch(struct json_object *history,
                              tool_result_list_t *results,
                              const llm_image_limit_t *limit) {
   (void)history;
   (void)results;
   (void)limit;
   return 0;
}

void llm_tool_views_budget_batch(const llm_tool_loop_params_t *params,
                                 const tool_call_list_t *calls,
                                 const char *assistant_text,
                                 llm_tool_views_budget_t *out) {
   (void)params;
   (void)calls;
   (void)assistant_text;
   memset(out, 0, sizeof(*out));
}

void llm_tool_views_finish_batch(const tool_call_list_t *calls,
                                 tool_result_list_t *results,
                                 void *batch) {
   (void)calls;
   (void)results;
   (void)batch;
}

size_t llm_tool_views_read_chars(size_t batch_chars, int calls) {
   (void)batch_chars;
   (void)calls;
   return 0;
}

int llm_turn_blocks_clean_text(struct json_object *blocks,
                               llm_turn_text_clean_fn clean,
                               void *ctx) {
   (void)blocks;
   (void)clean;
   (void)ctx;
   return SUCCESS;
}

/* ── the tests ───────────────────────────────────────────────────────────── */

static struct json_object *s_history;

void setUp(void) {
   memset(&s_session, 0, sizeof(s_session));
   s_session.type = SESSION_TYPE_JOB;
   s_script = SCRIPT_LOOKUP_AND_SAVE;
   s_at = 0;
   s_calls = 0;
   s_batches = 0;
   memset(s_sent_iteration, 0, sizeof(s_sent_iteration));
   memset(s_note_last, 0, sizeof(s_note_last));
   memset(s_cap_note_last, 0, sizeof(s_cap_note_last));
   memset(s_dup_note_last, 0, sizeof(s_dup_note_last));
   memset(s_ask_note_last, 0, sizeof(s_ask_note_last));
   s_wordless_answers = 0;
   s_blank_text = NULL;
   s_calls_fail = false;
   s_failing_answers = 0;
   s_silent = false;
   s_tools_when_off = 0;
   s_window = 0;
   s_estimate = 0;
   s_failed_seen = 0;
   memset(s_flag_in_call, 0, sizeof(s_flag_in_call));
   memset(s_lookups_run, 0, sizeof(s_lookups_run));
   memset(s_lookups_refused, 0, sizeof(s_lookups_refused));
   memset(s_saves_run, 0, sizeof(s_saves_run));
   memset(s_flag_in_batch, 0, sizeof(s_flag_in_batch));
   s_prev_args[0] = '\0';
   s_batch_args[0] = '\0';
   s_think_text = NULL;
   s_think_ms = 0;
   s_think_tokens = 0;
   s_saved_reasoning = NULL;
   s_history = json_object_new_array();
}

/* A test's captured log, given back to the console here whatever the test did. */
static char s_log_path[64];

void tearDown(void) {
   if (s_log_path[0]) {
      init_logging(NULL, LOG_TO_CONSOLE);
      unlink(s_log_path);
      s_log_path[0] = '\0';
   }
   json_object_put(s_history);
   s_history = NULL;
   json_object_put(s_saved_reasoning);
   s_saved_reasoning = NULL;
   free(s_session.final_answer.reasoning_json);
   s_session.final_answer.reasoning_json = NULL;
   json_object_put(s_session.final_answer.blocks);
   s_session.final_answer.blocks = NULL;
}

/* A background turn, as research rounds run (@p max_steps 0) or a job's. */
static char *run_loop_steps(const char *save_note, int64_t ceiling, int max_steps) {
   llm_tool_loop_params_t p = {
      .conversation_history = s_history,
      .input_text = "the question",
      .model = "test-model",
      .provider_fn = scripted_provider,
      .history_format = LLM_HISTORY_OPENAI,
      .session_id = 1,
      .has_session = true,
      .llm_type = LLM_LOCAL,
      .cancel_flag = &s_session.cancel_requested,
      .is_background = true,
      .cumulative_input_token_ceiling = ceiling,
      .pinned = true,
      .save_note = save_note,
      .max_steps = max_steps,
   };
   return llm_tool_iteration_loop(&p);
}

static char *run_loop(const char *save_note, int64_t ceiling) {
   return run_loop_steps(save_note, ceiling, 0);
}

/* A turn someone is waiting on (a WebUI or voice question). */
static char *run_foreground_loop(void) {
   llm_tool_loop_params_t p = {
      .conversation_history = s_history,
      .input_text = "the question",
      .model = "test-model",
      .provider_fn = scripted_provider,
      .history_format = LLM_HISTORY_OPENAI,
      .session_id = 1,
      .has_session = true,
      .llm_type = LLM_LOCAL,
      .cancel_flag = &s_session.cancel_requested,
      .pinned = true,
   };
   return llm_tool_iteration_loop(&p);
}

static int history_notes(void) {
   int notes = 0;
   for (size_t i = 0; i < json_object_array_length(s_history); i++) {
      struct json_object *content = NULL;
      if (json_object_object_get_ex(json_object_array_get_idx(s_history, i), "content", &content) &&
          strcmp(json_object_get_string(content), TEST_NOTE) == 0) {
         notes++;
      }
   }
   return notes;
}

/* Without a save note the turn runs eight steps with tools, then one
 * answer-only call, told the tools are spent, whose words are the reply. */
static void test_default_turn_ends_on_an_answer(void) {
   char *reply = run_loop(NULL, 0);
   TEST_ASSERT_EQUAL_STRING("the answer", reply);
   free(reply);
   TEST_ASSERT_EQUAL_INT(LLM_TOOLS_MAX_ITERATIONS + 1, s_calls);
   for (int i = 0; i < LLM_TOOLS_MAX_ITERATIONS; i++) {
      TEST_ASSERT_EQUAL_INT(i, s_sent_iteration[i]);
      TEST_ASSERT_EQUAL_INT(1, s_lookups_run[i]);
      TEST_ASSERT_FALSE(s_flag_in_batch[i]);
   }
   TEST_ASSERT_EQUAL_INT(LLM_TOOLS_MAX_ITERATIONS, s_sent_iteration[LLM_TOOLS_MAX_ITERATIONS]);
   TEST_ASSERT_EQUAL_INT(LLM_TOOLS_MAX_ITERATIONS, s_batches);
   TEST_ASSERT_EQUAL_INT(0, history_notes());
   for (int i = 0; i <= LLM_TOOLS_MAX_ITERATIONS; i++) {
      TEST_ASSERT_EQUAL(i == LLM_TOOLS_MAX_ITERATIONS, s_cap_note_last[i]);
   }
}

/* A call's arguments and its result are the user's matters (a search, an
 * email, a memory): the log gives their sizes and the call's outcome, never
 * their text.  A save turn's last step refuses its lookup: an error. */
static void test_calls_are_logged_by_size(void) {
   snprintf(s_log_path, sizeof(s_log_path), "/tmp/dawn-tool-loop-log-XXXXXX");
   const int fd = mkstemp(s_log_path);
   TEST_ASSERT_TRUE(fd >= 0);
   close(fd);
   TEST_ASSERT_EQUAL_INT(0, init_logging(s_log_path, LOG_TO_FILE));
   free(run_loop(TEST_NOTE, 0));
   init_logging(NULL, LOG_TO_CONSOLE);
   FILE *f = fopen(s_log_path, "r");
   TEST_ASSERT_NOT_NULL(f);
   static char text[65536];
   const size_t n = fread(text, 1, sizeof(text) - 1, f);
   text[n] = '\0';
   fclose(f);
   TEST_ASSERT_NULL(strstr(text, "query 1"));
   TEST_ASSERT_NULL(strstr(text, "a finding"));
   TEST_ASSERT_NULL(strstr(text, "result=ok"));
   TEST_ASSERT_NOT_NULL(strstr(text, "args 15 bytes"));         /* {"q":"query 1"} */
   TEST_ASSERT_NOT_NULL(strstr(text, "result 2 bytes, ok"));    /* ok */
   TEST_ASSERT_NOT_NULL(strstr(text, "result 7 bytes, error")); /* refused */
}

/* A turn given more steps takes them all, then answers on the step after, told
 * why; the provider sees every call but the last as one that may use tools. */
static void test_larger_cap_takes_its_steps(void) {
   char *reply = run_loop_steps(NULL, 0, TEST_STEPS);
   TEST_ASSERT_EQUAL_STRING("the answer", reply);
   free(reply);
   TEST_ASSERT_EQUAL_INT(TEST_STEPS + 1, s_calls);
   TEST_ASSERT_EQUAL_INT(TEST_STEPS, s_batches);
   for (int i = 0; i <= TEST_STEPS; i++) {
      TEST_ASSERT_EQUAL(i == TEST_STEPS, s_sent_iteration[i] >= LLM_TOOLS_MAX_ITERATIONS);
      TEST_ASSERT_EQUAL(i == TEST_STEPS, s_cap_note_last[i]);
   }
}

/* A save turn: nine calls, none answer-only, so every request has the same
 * tools; the note is the last thing before the ninth and nowhere before it;
 * lookups run in eight batches and the ninth runs only saves; the turn ends
 * with an empty reply and no tenth call. */
static void test_save_turn_ends_after_its_save_step(void) {
   char *reply = run_loop(TEST_NOTE, 0);
   TEST_ASSERT_NOT_NULL(reply);
   TEST_ASSERT_EQUAL_STRING("", reply);
   free(reply);
   TEST_ASSERT_EQUAL_INT(LLM_TOOLS_MAX_ITERATIONS + 1, s_calls);
   TEST_ASSERT_EQUAL_INT(LLM_TOOLS_MAX_ITERATIONS + 1, s_batches);
   for (int i = 0; i <= LLM_TOOLS_MAX_ITERATIONS; i++) {
      TEST_ASSERT_LESS_THAN_INT(LLM_TOOLS_MAX_ITERATIONS, s_sent_iteration[i]);
      TEST_ASSERT_EQUAL(i == LLM_TOOLS_MAX_ITERATIONS, s_note_last[i]);
      TEST_ASSERT_FALSE(s_flag_in_call[i]);
      TEST_ASSERT_EQUAL(i == LLM_TOOLS_MAX_ITERATIONS, s_flag_in_batch[i]);
      TEST_ASSERT_EQUAL_INT(1, s_saves_run[i]);
   }
   int lookup_batches = 0;
   for (int i = 0; i < s_batches; i++) {
      lookup_batches += s_lookups_run[i] > 0;
   }
   TEST_ASSERT_EQUAL_INT(LLM_TOOLS_MAX_ITERATIONS, lookup_batches);
   TEST_ASSERT_EQUAL_INT(1, s_lookups_refused[LLM_TOOLS_MAX_ITERATIONS]);
   TEST_ASSERT_EQUAL_INT(1, history_notes());
   TEST_ASSERT_FALSE(atomic_load(&s_session.turn_save_step));
   TEST_ASSERT_FALSE(llm_tool_loop_ended_wordless()); /* a save step's "" */
}

/* A repeated call on the save step runs as a save step: no extra call. */
static void test_save_step_repeat_makes_no_extra_call(void) {
   s_script = SCRIPT_REPEAT_LAST;
   char *reply = run_loop(TEST_NOTE, 0);
   TEST_ASSERT_EQUAL_STRING("", reply);
   free(reply);
   TEST_ASSERT_EQUAL_INT(LLM_TOOLS_MAX_ITERATIONS + 1, s_calls);
   TEST_ASSERT_EQUAL_INT(LLM_TOOLS_MAX_ITERATIONS + 1, s_batches);
   TEST_ASSERT_EQUAL_INT(1, s_saves_run[LLM_TOOLS_MAX_ITERATIONS]);
}

/* A repeated call ends the turn on an answer-only call after the note.  When
 * that reply is thinking alone, the model is asked once for the outcome, as
 * any wordless ending after tools is: the turn never ends as a failed call. */
static void test_repeat_with_a_wordless_answer_asks_for_the_outcome(void) {
   s_script = SCRIPT_REPEAT_AT;
   s_at = 3;
   s_wordless_answers = 1;
   char *reply = run_foreground_loop();
   TEST_ASSERT_EQUAL_STRING("the answer", reply);
   free(reply);
   TEST_ASSERT_EQUAL_INT(5, s_calls); /* two lookups, the repeat, the answer, the ask */
   TEST_ASSERT_EQUAL_INT(2, s_batches);
   TEST_ASSERT_TRUE(s_dup_note_last[3]);
   TEST_ASSERT_TRUE(s_ask_note_last[4]);
   TEST_ASSERT_FALSE(llm_tool_loop_ended_wordless());
}

/* Thinking alone twice: an empty reply (the caller's "no response" notice), never
 * NULL, which the caller reports as a failed call. */
static void test_repeat_with_no_words_at_all_ends_empty(void) {
   s_script = SCRIPT_REPEAT_AT;
   s_at = 3;
   s_wordless_answers = 2;
   char *reply = run_foreground_loop();
   TEST_ASSERT_NOT_NULL(reply);
   TEST_ASSERT_EQUAL_STRING("", reply);
   free(reply);
   TEST_ASSERT_EQUAL_INT(5, s_calls);
   TEST_ASSERT_TRUE(llm_tool_loop_ended_wordless()); /* the duplicate branch's ending */
   TEST_ASSERT_NOT_NULL(strstr(s_session.final_answer.reasoning_json, "thought it over"));
}

/* A repeat answered in words is the reply, after the note alone. */
static void test_repeat_answer_is_the_reply(void) {
   s_script = SCRIPT_REPEAT_AT;
   s_at = 3;
   char *reply = run_foreground_loop();
   TEST_ASSERT_EQUAL_STRING("the answer", reply);
   free(reply);
   TEST_ASSERT_EQUAL_INT(4, s_calls);
   TEST_ASSERT_TRUE(s_dup_note_last[3]);
}

/* A failed fetch may be retried once; a failed action or state change may have
 * happened anyway, so only the fetch is handed to the duplicate check. */
static void test_only_failed_fetches_earn_a_retry(void) {
   s_script = SCRIPT_TEXT_AT;
   s_at = 3;
   s_calls_fail = true;
   char *reply = run_loop(NULL, 0);
   free(reply);
   TEST_ASSERT_EQUAL_INT(2, s_batches);     /* each a lookup (fetch) and a save (state) */
   TEST_ASSERT_EQUAL_INT(1, s_failed_seen); /* at the second: the first batch's lookup */
}

/* A turn that ends before its last step is never told about it. */
static void test_early_end_appends_no_note(void) {
   s_script = SCRIPT_TEXT_AT;
   s_at = 3;
   char *reply = run_loop(TEST_NOTE, 0);
   TEST_ASSERT_EQUAL_STRING("Done", reply);
   free(reply);
   TEST_ASSERT_EQUAL_INT(3, s_calls);
   TEST_ASSERT_EQUAL_INT(0, history_notes());
}

/* A reply on the save step with nothing left to save is the turn's reply. */
static void test_save_step_without_calls_returns_its_words(void) {
   s_script = SCRIPT_TEXT_AT;
   s_at = LLM_TOOLS_MAX_ITERATIONS + 1;
   char *reply = run_loop(TEST_NOTE, 0);
   TEST_ASSERT_EQUAL_STRING("Done", reply);
   free(reply);
   TEST_ASSERT_EQUAL_INT(LLM_TOOLS_MAX_ITERATIONS + 1, s_calls);
   TEST_ASSERT_TRUE(s_note_last[LLM_TOOLS_MAX_ITERATIONS]);
}

/* A call that ends the turn (skip_followup) at step k: its batch's saves run,
 * and no call k+1 follows.  A save turn has no reader, so its tools' results
 * are not its reply. */
static void test_finish_ends_the_turn_at_its_step(void) {
   s_script = SCRIPT_FINISH_AT;
   s_at = 4;
   char *reply = run_loop(TEST_NOTE, 0);
   TEST_ASSERT_EQUAL_STRING("", reply);
   free(reply);
   TEST_ASSERT_EQUAL_INT(4, s_calls);
   TEST_ASSERT_EQUAL_INT(2, s_saves_run[3]);
   TEST_ASSERT_FALSE(llm_tool_loop_ended_wordless());
}

/* The same call in a turn that ends on an answer: the tool's result is the reply. */
static void test_finish_reply_is_kept_in_an_answer_turn(void) {
   s_script = SCRIPT_FINISH_AT;
   s_at = 4;
   char *reply = run_loop(NULL, 0);
   TEST_ASSERT_EQUAL_STRING("concluded", reply);
   free(reply);
   TEST_ASSERT_EQUAL_INT(4, s_calls);
}

/* The input-token ceiling reached at the last step stops the turn before the
 * note or the call. */
static void test_ceiling_at_last_step_makes_no_call(void) {
   char *reply = run_loop(TEST_NOTE, (int64_t)LLM_TOOLS_MAX_ITERATIONS * TEST_TOKENS_PER_CALL);
   TEST_ASSERT_EQUAL_STRING("", reply);
   free(reply);
   TEST_ASSERT_EQUAL_INT(LLM_TOOLS_MAX_ITERATIONS, s_calls);
   TEST_ASSERT_EQUAL_INT(0, history_notes());
   TEST_ASSERT_FALSE(llm_tool_loop_ended_wordless());
}

/* The model's first reply is thinking alone: the turn ends "" as its own
 * wordless ending, its thinking kept for the question it left unanswered. */
static void test_wordless_first_reply_is_signalled(void) {
   s_script = SCRIPT_WORDLESS_AT;
   s_at = 1;
   char *reply = run_foreground_loop();
   TEST_ASSERT_EQUAL_STRING("", reply);
   free(reply);
   TEST_ASSERT_EQUAL_INT(1, s_calls);
   TEST_ASSERT_TRUE(llm_tool_loop_ended_wordless());
   TEST_ASSERT_NOT_NULL(s_session.final_answer.reasoning_json);
   TEST_ASSERT_NOT_NULL(strstr(s_session.final_answer.reasoning_json, "first thoughts"));
}

/* A reply of whitespace alone is no reply: after tools it gets the ask for the
 * outcome, and a blank ask ends the turn as an empty, wordless one. */
static void test_a_blank_reply_is_wordless(void) {
   s_script = SCRIPT_WORDLESS_AT;
   s_at = 3;
   s_wordless_answers = 1;
   s_blank_text = "\n \n";
   char *reply = run_foreground_loop();
   TEST_ASSERT_EQUAL_STRING("", reply);
   free(reply);
   TEST_ASSERT_EQUAL_INT(4, s_calls); /* two steps, the blank reply, the ask */
   TEST_ASSERT_TRUE(s_ask_note_last[3]);
   TEST_ASSERT_TRUE(llm_tool_loop_ended_wordless());
}

/* A local model's bare end-of-turn marker is no reply either: after tools it
 * gets the ask for the outcome, and a bare ask ends the turn wordless. */
static void test_a_bare_end_of_turn_is_wordless(void) {
   s_script = SCRIPT_WORDLESS_AT;
   s_at = 3;
   s_wordless_answers = 1;
   s_blank_text = "<end_of_turn>";
   char *reply = run_foreground_loop();
   TEST_ASSERT_EQUAL_STRING("", reply);
   free(reply);
   TEST_ASSERT_EQUAL_INT(4, s_calls); /* two steps, the bare marker, the ask */
   TEST_ASSERT_TRUE(s_ask_note_last[3]);
   TEST_ASSERT_TRUE(llm_tool_loop_ended_wordless());
}

/* After tools, a wordless reply asks for the outcome; asked and wordless again,
 * the ending is signalled with the ask's thinking.  A background turn asks
 * nothing and is signalled with the first. */
static void test_wordless_after_tools_is_signalled(void) {
   s_script = SCRIPT_WORDLESS_AT;
   s_at = 3;
   s_wordless_answers = 1;
   char *reply = run_foreground_loop();
   TEST_ASSERT_EQUAL_STRING("", reply);
   free(reply);
   TEST_ASSERT_EQUAL_INT(4, s_calls); /* two steps, the wordless reply, the ask */
   TEST_ASSERT_TRUE(s_ask_note_last[3]);
   TEST_ASSERT_TRUE(llm_tool_loop_ended_wordless());
   TEST_ASSERT_NOT_NULL(strstr(s_session.final_answer.reasoning_json, "thought it over"));

   tearDown();
   setUp();
   s_script = SCRIPT_WORDLESS_AT;
   s_at = 3;
   reply = run_loop(NULL, 0);
   TEST_ASSERT_EQUAL_STRING("", reply);
   free(reply);
   TEST_ASSERT_EQUAL_INT(3, s_calls);
   TEST_ASSERT_TRUE(llm_tool_loop_ended_wordless());
   TEST_ASSERT_NOT_NULL(strstr(s_session.final_answer.reasoning_json, "first thoughts"));
}

/* The answer after the step cap (a server that called tools on the answer-only
 * step) and the answer when the history is full: thinking alone is the model's
 * wordless ending there too. */
static void test_wordless_cap_and_context_full_answers_are_signalled(void) {
   s_tools_when_off = 1;
   s_wordless_answers = 1;
   char *reply = run_foreground_loop();
   TEST_ASSERT_EQUAL_STRING("", reply);
   free(reply);
   TEST_ASSERT_EQUAL_INT(LLM_TOOLS_MAX_ITERATIONS + 2, s_calls);
   TEST_ASSERT_TRUE(llm_tool_loop_ended_wordless());
   TEST_ASSERT_NOT_NULL(strstr(s_session.final_answer.reasoning_json, "thought it over"));

   tearDown();
   setUp();
   s_window = 1000;
   s_estimate = 600; /* past the hard threshold, under the window */
   s_wordless_answers = 1;
   reply = run_foreground_loop();
   TEST_ASSERT_EQUAL_STRING("", reply);
   free(reply);
   TEST_ASSERT_EQUAL_INT(2, s_calls); /* a step, then the answer with what it has */
   TEST_ASSERT_TRUE(llm_tool_loop_ended_wordless());
}

/* An ask for the outcome whose own call failed ends the turn as a failed call
 * (NULL, even when the error left no code): no wordless ending.  Neither are
 * silent tools' "". */
static void test_failed_ask_and_silent_tools_are_not_wordless(void) {
   s_script = SCRIPT_WORDLESS_AT;
   s_at = 3;
   s_failing_answers = 1;
   char *reply = run_foreground_loop();
   TEST_ASSERT_NULL(reply);
   free(reply);
   TEST_ASSERT_EQUAL_INT(4, s_calls);
   TEST_ASSERT_FALSE(llm_tool_loop_ended_wordless());

   tearDown();
   setUp();
   s_silent = true;
   reply = run_foreground_loop();
   TEST_ASSERT_EQUAL_STRING("", reply);
   free(reply);
   TEST_ASSERT_EQUAL_INT(1, s_calls);
   TEST_ASSERT_FALSE(llm_tool_loop_ended_wordless());
}

/* A tool step with reasoning: run one step, then an answer, and return the
 * reasoning JSON saved with the step (NULL if none). */
static struct json_object *saved_reasoning_for(const char *text, int ms, int tokens) {
   s_script = SCRIPT_TEXT_AT;
   s_at = 2;
   s_think_text = text;
   s_think_ms = ms;
   s_think_tokens = tokens;
   free(run_loop(NULL, 0));
   return s_saved_reasoning;
}

/* A step whose reasoning was timed saves its time beside its text. */
static void test_reasoning_saves_its_duration(void) {
   struct json_object *r = saved_reasoning_for("weighing it", TEST_THINK_MS, 0);
   TEST_ASSERT_NOT_NULL(r);
   struct json_object *v = NULL;
   TEST_ASSERT_TRUE(json_object_object_get_ex(r, "duration_ms", &v));
   TEST_ASSERT_EQUAL_INT(TEST_THINK_MS, json_object_get_int(v));
   TEST_ASSERT_TRUE(json_object_object_get_ex(r, "content", &v));
}

/* Reasoning text the stream could not time saves no duration. */
static void test_untimed_reasoning_saves_no_duration(void) {
   struct json_object *r = saved_reasoning_for("weighing it", 0, 0);
   TEST_ASSERT_NOT_NULL(r);
   TEST_ASSERT_FALSE(json_object_object_get_ex(r, "duration_ms", NULL));
}

/* Reasoning reported only as a token count saves no duration, even with a time. */
static void test_token_only_reasoning_saves_no_duration(void) {
   struct json_object *r = saved_reasoning_for(NULL, TEST_THINK_MS, TEST_THINK_TOKENS);
   TEST_ASSERT_NOT_NULL(r);
   TEST_ASSERT_TRUE(json_object_object_get_ex(r, "tokens", NULL));
   TEST_ASSERT_FALSE(json_object_object_get_ex(r, "duration_ms", NULL));
   TEST_ASSERT_FALSE(json_object_object_get_ex(r, "content", NULL));
}

int main(void) {
   UNITY_BEGIN();
   RUN_TEST(test_default_turn_ends_on_an_answer);
   RUN_TEST(test_larger_cap_takes_its_steps);
   RUN_TEST(test_save_turn_ends_after_its_save_step);
   RUN_TEST(test_save_step_repeat_makes_no_extra_call);
   RUN_TEST(test_early_end_appends_no_note);
   RUN_TEST(test_repeat_with_a_wordless_answer_asks_for_the_outcome);
   RUN_TEST(test_repeat_with_no_words_at_all_ends_empty);
   RUN_TEST(test_repeat_answer_is_the_reply);
   RUN_TEST(test_only_failed_fetches_earn_a_retry);
   RUN_TEST(test_save_step_without_calls_returns_its_words);
   RUN_TEST(test_finish_ends_the_turn_at_its_step);
   RUN_TEST(test_finish_reply_is_kept_in_an_answer_turn);
   RUN_TEST(test_ceiling_at_last_step_makes_no_call);
   RUN_TEST(test_reasoning_saves_its_duration);
   RUN_TEST(test_untimed_reasoning_saves_no_duration);
   RUN_TEST(test_token_only_reasoning_saves_no_duration);
   RUN_TEST(test_calls_are_logged_by_size);
   RUN_TEST(test_wordless_first_reply_is_signalled);
   RUN_TEST(test_wordless_after_tools_is_signalled);
   RUN_TEST(test_failed_ask_and_silent_tools_are_not_wordless);
   RUN_TEST(test_a_blank_reply_is_wordless);
   RUN_TEST(test_a_bare_end_of_turn_is_wordless);
   RUN_TEST(test_wordless_cap_and_context_full_answers_are_signalled);
   return UNITY_END();
}
