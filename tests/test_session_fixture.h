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
 * The session prefix and compaction tests' fixture (test_session_prefix.c,
 * test_session_compaction.c): one session over a real auth_db, and the stubs
 * for what the session's prompt and compaction modules call.  Each test
 * binary includes it once.
 */

#ifndef TEST_SESSION_FIXTURE_H
#define TEST_SESSION_FIXTURE_H

#define AUTH_DB_INTERNAL_ALLOWED /* the v100 test writes rows as an earlier build stored them */

#include <json-c/json.h>
#include <pthread.h>
#include <sqlite3.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "auth/auth_db.h"
#include "auth/auth_db_conv_prefix.h"
#include "auth/auth_db_focus_handles.h"
#include "auth/auth_db_internal.h"
#include "auth/auth_db_messages.h"
#include "auth/auth_db_withdraw.h"
#include "config/dawn_config.h"
#include "core/focus/focus_handles.h"
#include "core/prefix_in_force.h"
#include "core/prefix_tools.h"
#include "core/session_compaction.h"
#include "core/session_focus.h"
#include "core/session_manager.h"
#include "core/session_prefix.h"
#include "dawn_error.h"
#include "llm/llm_compaction.h"
#include "llm/llm_compaction_cached.h"
#include "llm/llm_context.h"
#include "llm/llm_context_text.h"
#include "llm/llm_history_kind.h"
#include "llm/llm_tool_defs.h"
#include "llm/llm_tool_images.h"
#include "llm/llm_tool_images_render.h"
#include "llm/llm_turn_blocks.h"
#include "memory/memory_history_loader.h"
#include "test_tmp.h"
#include "unity.h"

/* The conversation's newest summary node (highest id), or AUTH_DB_NOT_FOUND. */
static int newest_node(int64_t conv, summary_node_t *out) {
   sqlite3_stmt *st = NULL;
   int64_t id = 0;
   if (sqlite3_prepare_v2(s_db.db, "SELECT MAX(id) FROM summary_nodes WHERE conversation_id = ?",
                          -1, &st, NULL) == SQLITE_OK) {
      sqlite3_bind_int64(st, 1, conv);
      if (sqlite3_step(st) == SQLITE_ROW) {
         id = sqlite3_column_int64(st, 0);
      }
   }
   sqlite3_finalize(st);
   return id > 0 ? summary_node_get(id, out) : AUTH_DB_NOT_FOUND;
}

dawn_config_t g_config;

/* ---- stubs for the compaction's runtime (session_compaction.c) ---- */
static bool s_over;                                     /* the history reaches its threshold */
static const char *s_summary;                           /* what the summarizer writes */
static char s_summarized[16384];                        /* what it was given */
static char s_context[16384];                           /* the summaries it was given */
static uint32_t s_usage_session = LLM_USAGE_NO_SESSION; /* whose tokens the call books */
static uint32_t s_summary_usage_session;                /* ... while summarizing */
static int s_noted_tokens = -1;                         /* the tracked count after a compaction */
static int s_summarize_calls;                           /* llm_context_summarize calls */
/* The leaf on the conversation's cached prompt (llm_compaction_cached.c). */
static bool s_cached_warm;         /* its request is built (the cache is warm) */
static const char *s_cached_reply; /* what it gives (NULL: no summary) */
static int s_cached_builds;
static int s_cached_sends;
static bool s_cached_on_turn;
static char s_cached_model[LLM_MODEL_NAME_MAX];
static cloud_provider_t s_provider = CLOUD_PROVIDER_CLAUDE; /* the session's model's */
static bool s_cached_over; /* its summary is too long (the ladder goes on from L2) */
static int s_start_level;  /* the level llm_context_summarize was asked to start at */
/* As llm_compaction_cached.c's, for the settings this test changes. */
bool llm_compaction_cached_applies(const session_llm_config_t *config) {
   (void)config;
   return g_config.llm.compact_use_session && s_provider == CLOUD_PROVIDER_CLAUDE;
}
bool llm_compaction_cached_request(session_t *session,
                                   struct json_object *hist,
                                   int kept_at,
                                   struct json_object *range,
                                   const session_llm_config_t *config,
                                   bool on_turn,
                                   llm_claude_prebuilt_t *out) {
   (void)session, (void)range;
   memset(out, 0, sizeof(*out));
   s_cached_builds++;
   s_cached_on_turn = on_turn;
   snprintf(s_cached_model, sizeof(s_cached_model), "%s", config->model);
   /* What the instruction quotes: the first kept question. */
   TEST_ASSERT_TRUE(llm_history_is_question(json_object_array_get_idx(hist, (size_t)kept_at)));
   out->body = s_cached_warm ? strdup("{}") : NULL;
   return out->body != NULL;
}
char *llm_compaction_cached_summary(const llm_claude_prebuilt_t *request,
                                    int kept_tokens,
                                    int window_tokens,
                                    const llm_compaction_calibration_t *cal,
                                    const char *tag,
                                    const session_llm_config_t *config,
                                    bool *over) {
   (void)kept_tokens, (void)window_tokens, (void)cal, (void)tag, (void)config;
   TEST_ASSERT_NOT_NULL(request->body);
   s_cached_sends++;
   *over = s_cached_over;
   return s_cached_reply && !s_cached_over ? llm_context_neutralize(s_cached_reply) : NULL;
}
int llm_context_estimate_tokens(struct json_object *history) {
   return llm_compaction_estimate_range(history, 0, (int)json_object_array_length(history));
}
bool llm_context_over_threshold(uint32_t session_id,
                                struct json_object *history,
                                int extra_tokens,
                                llm_type_t type,
                                cloud_provider_t provider,
                                const char *model,
                                float threshold) {
   (void)session_id, (void)history, (void)extra_tokens, (void)type, (void)provider;
   (void)model, (void)threshold;
   return s_over;
}
static int s_rewritten = 0; /* llm_cache_monitor_history_rewritten calls */
void llm_cache_monitor_history_rewritten(uint32_t session_id) {
   (void)session_id;
   s_rewritten++;
}
void llm_context_note_compacted(uint32_t session_id, int tokens) {
   (void)session_id;
   s_noted_tokens = tokens;
}
char *llm_context_summarize(struct json_object *to_summarize,
                            const char *context,
                            int kept_tokens,
                            int window_tokens,
                            const llm_compaction_calibration_t *cal,
                            const char *tag,
                            const session_llm_config_t *config,
                            const atomic_bool *cancel,
                            llm_compaction_level_t *level_out) {
   (void)kept_tokens, (void)window_tokens, (void)cal, (void)tag, (void)config, (void)cancel;
   s_summarize_calls++;
   s_start_level = (int)*level_out;
   snprintf(s_summarized, sizeof(s_summarized), "%s",
            json_object_to_json_string_ext(to_summarize, JSON_C_TO_STRING_PLAIN));
   snprintf(s_context, sizeof(s_context), "%s", context ? context : "");
   s_summary_usage_session = s_usage_session;
   *level_out = LLM_COMPACT_NORMAL;
   /* Neutralized as it is made, as llm_compaction_summarize does. */
   return s_summary ? llm_context_neutralize(s_summary) : NULL;
}
/* What condensing writes (NULL: it fails), and what it was given. */
static const char *s_condensed;
static int s_condense_calls;
static char s_condense_input[65536];
char *llm_context_condense(struct json_object *texts,
                           const char *context,
                           const char *tag,
                           const session_llm_config_t *config,
                           const llm_compaction_calibration_t *cal,
                           bool own_model) {
   (void)context, (void)tag, (void)config, (void)cal, (void)own_model;
   s_condense_calls++;
   snprintf(s_condense_input, sizeof(s_condense_input), "%s",
            json_object_to_json_string_ext(texts, JSON_C_TO_STRING_PLAIN));
   return s_condensed ? strdup(s_condensed) : NULL;
}
uint32_t llm_context_set_usage_session(uint32_t session_id) {
   const uint32_t previous = s_usage_session;
   s_usage_session = session_id;
   return previous;
}
int llm_resolve_config(const session_llm_config_t *session_config,
                       llm_resolved_config_t *resolved) {
   (void)session_config;
   memset(resolved, 0, sizeof(*resolved));
   resolved->type = LLM_CLOUD;
   resolved->cloud_provider = s_provider;
   resolved->model = "m";
   return 0;
}
void session_get_llm_config(session_t *session, session_llm_config_t *config) {
   (void)session;
   memset(config, 0, sizeof(*config));
}
void session_set_command_context(session_t *session) {
   (void)session;
}
int llm_is_interrupt_requested(void) {
   return 0;
}
void *llm_get_cancel_flag(void) {
   return NULL;
}
int llm_context_get_size(llm_type_t type, cloud_provider_t provider, const char *model) {
   (void)type, (void)provider, (void)model;
   return 200000;
}
void llm_context_calibration(uint32_t session_id,
                             llm_type_t type,
                             cloud_provider_t provider,
                             const char *model,
                             llm_compaction_calibration_t *out) {
   (void)session_id, (void)type, (void)provider, (void)model;
   memset(out, 0, sizeof(*out));
}
/* The images one request may carry (llm_tool_images.c reads models.toml). */
static llm_image_limit_t s_image_limit = { 600, 24000000 };
bool llm_tool_images_request_limit(llm_type_t type,
                                   cloud_provider_t provider,
                                   const char *model,
                                   llm_image_limit_t *out) {
   (void)type, (void)provider, (void)model;
   *out = s_image_limit;
   return true;
}
float llm_context_hard_threshold(void) {
   return 0.85f;
}
void llm_set_cancel_flag(void *flag) {
   (void)flag;
}
void llm_set_cancel_flag_ex(void *flag, bool honor_global) {
   (void)flag, (void)honor_global;
}
void session_retain(session_t *session) {
   (void)session;
}
void session_release(session_t *session) {
   (void)session;
}
void session_release_ref(session_t *session, struct json_object *obj) {
   (void)session;
   json_object_put(obj);
}
static int s_compaction_notices;
void session_compaction_client_notice(session_t *session,
                                      int64_t conversation_id,
                                      int tokens_before,
                                      int tokens_after,
                                      int messages_summarized,
                                      const char *summary,
                                      int level) {
   (void)session, (void)conversation_id, (void)tokens_before, (void)tokens_after;
   (void)messages_summarized, (void)summary, (void)level;
   s_compaction_notices++;
}
int text_to_speech(char *text) {
   (void)text;
   return 0;
}

/* ---- stubs for the session runtime ---- */
static const char *s_notice;
int session_effective_user_id(session_t *session) {
   (void)session;
   return 1;
}
char *session_take_new_notices_locked(session_t *session, int viewer_user_id, const tz_t *zone) {
   (void)session;
   (void)viewer_user_id;
   (void)zone;
   char *out = s_notice ? strdup(s_notice) : NULL;
   s_notice = NULL; /* told once */
   return out;
}

#define FLAGS (JSON_C_TO_STRING_PLAIN | JSON_C_TO_STRING_NOSLASHESCAPE)

/* A tool definition (llm_tool_defs.h), as the registry projects one. */
#define TDEF(name, desc)                                                 \
   "{\"name\":\"" name "\",\"description\":\"" desc "\",\"parameters\":" \
   "{\"type\":\"object\",\"properties\":{}}}"
#define WEATHER_DEFS "[" TDEF("weather", "Weather") "]"

static session_t *s;

/* No turn runs on another thread here: a reference is let go at once. */
void session_release_ref_locked(session_t *session, struct json_object *obj) {
   (void)session;
   json_object_put(obj);
}

/* No turn reads the test's history on another thread unless a test says so. */
static bool s_turn_elsewhere;
bool session_turn_reads_elsewhere_locked(const session_t *session) {
   (void)session;
   return s_turn_elsewhere;
}

/* The session's own handle table (core/focus/focus_handles.c): one item a
 * test may give a handle in a history no conversation stored yet. */
static const char *s_table_item;
static int s_table_handle;
int focus_handles_withdrawn_locked(const session_t *session,
                                   int64_t conv_id,
                                   const char *const *item_ids,
                                   int n_ids,
                                   int *out,
                                   int cap) {
   (void)session;
   for (int i = 0; s_table_item && conv_id == 0 && cap > 0 && i < n_ids; i++) {
      if (strcmp(item_ids[i], s_table_item) == 0) {
         out[0] = s_table_handle;
         return 1;
      }
   }
   return 0;
}

/* The one session, the user's; no jobs. */
void session_manager_for_each_session_any(void (*fn)(session_t *session, void *ctx), void *ctx) {
   fn(s, ctx);
}
void job_manager_for_each_session(void (*fn)(session_t *session, void *ctx), void *ctx) {
   (void)fn;
   (void)ctx;
}

/* What the panel was told at the last seam (session_focus_client_notice). */
#define PANEL_STATES_MAX 8
static int s_panel_states[PANEL_STATES_MAX];
/* The session's handle table: its conversation's (none saved yet). */
static focus_handles_t s_table;
static int s_panel_n = -1;
/* The item ids the history shows, as the panel and the push were last told. */
static char s_panel_items[256];
static char s_pushed_items[256];
static int64_t s_pushed_conv;
static int s_pushed;
/* Whether the session has a client connected to tell. */
static bool s_client_live;

bool session_focus_items_client_notice(session_t *session,
                                       int64_t conv_id,
                                       struct json_object *context_items) {
   (void)session;
   if (!s_client_live) {
      return false;
   }
   s_pushed++;
   s_pushed_conv = conv_id;
   snprintf(s_pushed_items, sizeof(s_pushed_items), "%s",
            json_object_to_json_string_ext(context_items, JSON_C_TO_STRING_PLAIN));
   return true;
}

void setUp(void) {
   s = calloc(1, sizeof(*s));
   s->type = SESSION_TYPE_WEBUI; /* saves turn by turn (a voice surface saves whole) */
   pthread_mutex_init(&s->history_mutex, NULL);
   s->conversation_history = json_object_new_array();
   s_notice = NULL;
   s_turn_elsewhere = false;
   s_table_item = NULL;
   s_over = false;
   s_summary = NULL;
   s_summarized[0] = '\0';
   s_noted_tokens = -1;
   s_summarize_calls = 0;
   s_cached_warm = false;
   s_cached_reply = NULL;
   s_cached_builds = 0;
   s_cached_sends = 0;
   s_cached_model[0] = '\0';
   s_provider = CLOUD_PROVIDER_CLAUDE;
   s_cached_over = false;
   s_start_level = -1;
   g_config.llm.compact_use_session = false;
   s_rewritten = 0;
   s_compaction_notices = 0;
   s_panel_n = -1;
   s_panel_items[0] = '\0';
   s_pushed_items[0] = '\0';
   s_pushed_conv = 0;
   s_pushed = 0;
   s_client_live = true;
   memset(s_panel_states, 0, sizeof(s_panel_states));
   memset(&s_table, 0, sizeof(s_table));
   s->focus_handles = &s_table;
}

void tearDown(void) {
   s->focus_handles = NULL;
   free(s->citation.prior);
   session_compaction_teardown(s);
   session_prefix_turn_free(s->prefix_turn);
   json_object_put(s->withdraw_pending);
   json_object_put(s->conversation_history);
   pthread_mutex_destroy(&s->history_mutex);
   free(s);
}

static void add(const char *role, const char *content) {
   struct json_object *m = json_object_new_object();
   json_object_object_add(m, "role", json_object_new_string(role));
   json_object_object_add(m, "content", json_object_new_string(content));
   json_object_array_add(s->conversation_history, m);
}

static struct json_object *at(int i) {
   return json_object_array_get_idx(s->conversation_history, i);
}

static int count(void) {
   return (int)json_object_array_length(s->conversation_history);
}


/* A prompt of three sections. */
static composed_prompt_t sectioned(const char *persona, const char *rules, const char *user) {
   composed_prompt_t cp = { .directives = strdup("") };
   TEST_ASSERT_EQUAL_INT(0, prompt_sections_add(&cp, "persona", "your persona", persona));
   TEST_ASSERT_EQUAL_INT(0, prompt_sections_add(&cp, "rules", "your operating rules", rules));
   TEST_ASSERT_EQUAL_INT(0, prompt_sections_add(&cp, "user_context", "the user's context", user));
   cp.stable_prefix = prompt_sections_join(&cp);
   return cp;
}


/* ---- a real auth_db ---- */

static char TEST_DB[TEST_TMP_PATH_MAX];

static int s_user;

static int64_t db_open_conv(void) {
   unlink(TEST_DB);
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_init(TEST_DB));
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_create_user("alice", "h", true));
   auth_user_t u;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_get_user("alice", &u));
   s_user = u.id;
   int64_t conv = 0;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_create(s_user, "c", &conv));
   return conv;
}

static void db_close(void) {
   auth_db_shutdown();
   unlink(TEST_DB);
}

/* Save the history message at @p index as a question row, as a surface does
 * (write, stamp, tell the seam). */
static int64_t save_question(int64_t conv, int index) {
   int64_t qid = 0;
   const conv_message_row_t q = { .role = "user", .content = llm_history_question_text(at(index)) };
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_add_row(conv, s_user, &q, &qid));
   json_object_object_add(at(index), "id", json_object_new_int64(qid));
   session_prefix_question_saved(s, conv, s_user, qid);
   return qid;
}

/* One turn as a surface runs it: the question saved, the prompt applied, the
 * answer saved. */
static void run_turn(int64_t conv, const char *q, const char *a, const char *persona) {
   add("user", q);
   save_question(conv, count() - 1);
   composed_prompt_t cp = sectioned(persona, "R", "U");
   session_prefix_apply_turn(s, &cp, NULL);
   composed_prompt_free(&cp);
   add("assistant", a);
   int64_t id = 0;
   const conv_message_row_t row = { .role = "assistant", .content = a };
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_add_row(conv, s_user, &row, &id));
   json_object_object_add(at(count() - 1), "id", json_object_new_int64(id));
}

/* What a provider is sent: the history without DAWN's keys or row ids. */
static char *wire_of(struct json_object *hist) {
   struct json_object *copy = llm_history_wire_copy(hist);
   TEST_ASSERT_NOT_NULL(copy);
   struct json_object *deep = NULL;
   TEST_ASSERT_EQUAL_INT(0, json_object_deep_copy(copy, &deep, NULL));
   json_object_put(copy);
   for (size_t i = 0; i < json_object_array_length(deep); i++) {
      json_object_object_del(json_object_array_get_idx(deep, i), "id");
   }
   char *out = strdup(json_object_to_json_string_ext(deep, FLAGS));
   json_object_put(deep);
   return out;
}

/* A message saved as its own row, as a history stored before prefixes were. */
static void add_saved(int64_t conv, const char *role, const char *content) {
   add(role, content);
   int64_t id = 0;
   const conv_message_row_t row = { .role = role, .content = content };
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_add_row(conv, s_user, &row, &id));
   json_object_object_add(at(count() - 1), "id", json_object_new_int64(id));
}

#endif /* TEST_SESSION_FIXTURE_H */
