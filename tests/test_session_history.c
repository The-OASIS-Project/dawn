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
 * Unit tests for session_history.c: which history a turn runs on, and the
 * history's conversation binding.  A turn must never run on, or write into,
 * another conversation's history.
 */

#include <json-c/json.h>
#include <pthread.h>
#include <semaphore.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "auth/auth_db_conv_prefix.h"
#include "auth/auth_db_messages.h"
#include "core/conv_turn_lease.h"
#include "core/session_manager.h"
#include "core/session_turn_failed.h"
#include "dawn_error.h"
#include "llm/llm_history_kind.h"
#include "llm/llm_turn_blocks.h"
#include "unity.h"

static session_t *s;

/* The fake database: conversation id -> number of stored (non-system) messages. */
static int s_stored[100];
static int s_loader_calls;
static bool s_loader_fail;

static struct json_object *make_history(int64_t conv_id, int n) {
   struct json_object *arr = json_object_new_array();
   struct json_object *sys = json_object_new_object();
   json_object_object_add(sys, "role", json_object_new_string("system"));
   json_object_object_add(sys, "content", json_object_new_string("prompt"));
   json_object_array_add(arr, sys);
   for (int i = 0; i < n; i++) {
      struct json_object *m = json_object_new_object();
      char text[64];
      snprintf(text, sizeof(text), "conv %lld msg %d", (long long)conv_id, i);
      json_object_object_add(m, "role", json_object_new_string(i % 2 ? "assistant" : "user"));
      json_object_object_add(m, "content", json_object_new_string(text));
      json_object_object_add(m, "id", json_object_new_int64(conv_id * 1000 + i));
      json_object_array_add(arr, m);
   }
   return arr;
}

/* Each stored conversation's model (its "stored LLM settings"). */
static char s_conv_model[100][32];

static struct json_object *fake_loader(int user_id,
                                       int64_t conv_id,
                                       session_llm_config_t *cfg_out) {
   (void)user_id;
   s_loader_calls++;
   if (s_loader_fail || conv_id <= 0 || conv_id >= 100) {
      return NULL;
   }
   /* A stored model is a selection of its own; none follows the default. */
   memset(cfg_out, 0, sizeof(*cfg_out));
   cfg_out->type = s_conv_model[conv_id][0] ? LLM_LOCAL : LLM_UNDEFINED;
   snprintf(cfg_out->model, sizeof(cfg_out->model), "%s", s_conv_model[conv_id]);
   return make_history(conv_id, s_stored[conv_id]);
}

/* The fake database's sync point for each conversation (conv_sync_point.h):
 * its newest row is the last make_history() gives it; the rest set by tests. */
static int64_t s_watermark[100];
static int64_t s_floor[100];
static char s_in_force_hash[100][DAWN_SHA256_HEX_LEN];
static const char *s_in_force_json;
static int s_point_reads;
static int s_tail_calls;
static bool s_tail_rebuild; /* the tail can't stand alone */
static bool s_tail_fail;    /* the tail can't be read */

static int64_t newest_stored(int64_t conv) {
   return s_stored[conv] > 0 ? conv * 1000 + s_stored[conv] - 1 : 0;
}

int conv_db_sync_point_get(int64_t conv_id, int user_id, conv_sync_point_t *out) {
   (void)user_id;
   memset(out, 0, sizeof(*out));
   s_point_reads++;
   if (conv_id <= 0 || conv_id >= 100) {
      return AUTH_DB_NOT_FOUND;
   }
   out->max_id = newest_stored(conv_id);
   out->watermark = s_watermark[conv_id];
   out->floor = s_floor[conv_id];
   snprintf(out->in_force_hash, sizeof(out->in_force_hash), "%s", s_in_force_hash[conv_id]);
   return AUTH_DB_SUCCESS;
}

int conv_db_prompt_blob_get(const char *hash, char **out) {
   (void)hash;
   *out = s_in_force_json ? strdup(s_in_force_json) : NULL;
   return *out ? AUTH_DB_SUCCESS : AUTH_DB_INVALID;
}

/* The stored rows after @p after_id, as make_history() has them. */
static struct json_object *fake_tail_loader(int64_t conv_id,
                                            int user_id,
                                            int64_t after_id,
                                            bool *rebuild_out) {
   (void)user_id;
   s_tail_calls++;
   *rebuild_out = s_tail_rebuild;
   if (s_tail_rebuild || s_tail_fail) {
      return NULL;
   }
   struct json_object *all = make_history(conv_id, s_stored[conv_id]);
   struct json_object *tail = json_object_new_array();
   for (size_t i = 1; i < json_object_array_length(all); i++) {
      struct json_object *m = json_object_array_get_idx(all, i);
      if (json_object_get_int64(json_object_object_get(m, "id")) > after_id) {
         json_object_array_add(tail, json_object_get(m));
      }
   }
   json_object_put(all);
   return tail;
}

/* session_manager.c is not linked: its turn-token and command-context
 * accessors, and session_get_llm_config's rule (the turn's settings only to a
 * thread carrying the turn's token). */
static __thread uint64_t tl_token;
uint64_t session_turn_token(void) {
   return tl_token;
}
/* The session's stable citation handles (core/focus/focus_handles.c): nothing
 * numbered here to save. */
/* Its turns' records (core/session_prefix.c): none here. */
void session_prefix_release_locked(session_t *session) {
   (void)session;
}
/* Its compaction (core/session_compaction.c): none here. */
void session_compaction_reset_locked(session_t *session) {
   (void)session;
}
/* The boundary the last take-back declared to its turn's record. */
static int s_rewritten = 0; /* llm_cache_monitor_history_rewritten calls */
void llm_context_reset_turn_cache(uint32_t session_id) {
   (void)session_id;
}
void llm_cache_monitor_history_rewritten(uint32_t session_id) {
   (void)session_id;
   s_rewritten++;
}
/* No turn queued for the session (the queue isn't under test). */
bool turn_queue_busy(uint32_t session_id) {
   (void)session_id;
   return false;
}
static int s_untold = 0; /* session_posts_untell_locked calls */
void session_posts_untell_locked(session_t *session) {
   (void)session;
   s_untold++;
}
static int s_take_back_boundary = -1;
struct session_prefix_turn *session_prefix_take_back_locked(session_t *session,
                                                            struct json_object *question,
                                                            bool boundary) {
   (void)session;
   (void)question;
   s_take_back_boundary = boundary;
   return NULL;
}
void session_prefix_save_taken(session_t *session, struct session_prefix_turn *turn) {
   (void)session;
   (void)turn;
}
void focus_handles_reset_locked(session_t *session) {
   (void)session;
}
int focus_handles_flush(struct session *session, int64_t conv_id, int user_id) {
   (void)session;
   (void)conv_id;
   (void)user_id;
   return 0;
}
/* Its stored tool results (core/tool_result_store.c): none here. */
void tool_result_store_reset_locked(struct session *session) {
   (void)session;
}
void tool_result_store_drop_trees(struct session *session) {
   (void)session;
}
int tool_result_store_bind_locked(struct session *session,
                                  int64_t conv_id,
                                  uint64_t turn_token,
                                  bool with_ended) {
   (void)session;
   (void)conv_id;
   (void)turn_token;
   (void)with_ended;
   return 0;
}
void tool_result_store_turn_ended_locked(struct session *session,
                                         uint64_t turn_token,
                                         bool to_live) {
   (void)session;
   (void)turn_token;
   (void)to_live;
}

void session_set_turn_token(uint64_t token) {
   tl_token = token;
}
session_t *session_get_command_context(void) {
   return NULL;
}
/* The default selection, for a session whose selection is unset. */
void llm_selection_resolve(session_llm_config_t *cfg) {
   if (cfg->type == LLM_UNDEFINED) {
      cfg->type = LLM_LOCAL;
      cfg->cloud_provider = CLOUD_PROVIDER_NONE;
      snprintf(cfg->model, sizeof(cfg->model), "default-model");
   }
}

void session_get_llm_config(session_t *session, session_llm_config_t *config) {
   pthread_mutex_lock(&session->llm_config_mutex);
   if (session->turn_llm_config_set && tl_token != 0 && tl_token == session->turn_gen) {
      *config = session->turn_llm_config;
   } else {
      *config = session->llm_config;
   }
   pthread_mutex_unlock(&session->llm_config_mutex);
   llm_selection_resolve(config);
}

/* The model another thread sees for @p session, with @p token set on it. */
typedef struct {
   session_t *session;
   uint64_t token;
   char model[sizeof(((session_llm_config_t *)0)->model)];
} model_probe_t;

static void *probe_model(void *arg) {
   model_probe_t *p = (model_probe_t *)arg;
   session_set_turn_token(p->token);
   session_llm_config_t cfg;
   session_get_llm_config(p->session, &cfg);
   snprintf(p->model, sizeof(p->model), "%s", cfg.model);
   return NULL;
}

static const char *model_seen_with(uint64_t token) {
   static model_probe_t p;
   memset(&p, 0, sizeof(p));
   p.session = s;
   p.token = token;
   pthread_t t;
   pthread_create(&t, NULL, probe_model, &p);
   pthread_join(t, NULL);
   return p.model;
}

/* ---- fixture -------------------------------------------------------------- */

void setUp(void) {
   memset(s_stored, 0, sizeof(s_stored));
   memset(s_conv_model, 0, sizeof(s_conv_model));
   memset(s_watermark, 0, sizeof(s_watermark));
   memset(s_floor, 0, sizeof(s_floor));
   memset(s_in_force_hash, 0, sizeof(s_in_force_hash));
   s_in_force_json = NULL;
   s_point_reads = 0;
   s_tail_calls = 0;
   s_tail_rebuild = false;
   s_tail_fail = false;
   s_loader_calls = 0;
   s_loader_fail = false;
   s = calloc(1, sizeof(*s));
   pthread_mutex_init(&s->history_mutex, NULL);
   pthread_mutex_init(&s->llm_config_mutex, NULL);
   snprintf(s->llm_config.model, sizeof(s->llm_config.model), "viewed-model");
   s->session_id = 7;
   s->conversation_history = make_history(0, 0);
   session_set_history_loader(fake_loader);
   session_set_history_tail_loader(fake_tail_loader);
}

void tearDown(void) {
   session_turn_end(s);
   atomic_store(&s->viewed_conversation_id, 0);
   /* The message references an ended turn holds, as session_free() releases them. */
   json_object_put(s->turn_user_msg);
   json_object_put(s->unclaimed_user_msg);
   json_object_put(s->unclaimed_reply_msg);
   json_object_put(s->claimed_user_msg);
   json_object_put(s->claimed_reply_msg);
   json_object_put(s->conversation_history);
   pthread_mutex_destroy(&s->history_mutex);
   pthread_mutex_destroy(&s->llm_config_mutex);
   free(s);
   s = NULL;
   session_set_history_loader(NULL);
   session_set_history_tail_loader(NULL);
}

static int len(struct json_object *a) {
   return a ? (int)json_object_array_length(a) : -1;
}

static struct json_object *turn(void) {
   struct json_object *h = session_get_turn_history(s);
   json_object_put(h); /* the pin keeps it alive for the test */
   return h;
}

/* The conversation the client is showing. */
static void view(int64_t conv) {
   atomic_store(&s->viewed_conversation_id, conv);
}

static int64_t bound(void) {
   return atomic_load(&s->history_conversation_id);
}

/* Session holds conversation 3 (with n stored messages). */
static void load_live(int64_t conv, int n) {
   s_stored[conv] = n;
   conv_sync_point_t at;
   const bool at_ok = conv_db_sync_point_get(conv, 1, &at) == AUTH_DB_SUCCESS;
   session_replace_history_at(s, make_history(conv, n), conv, 1, at_ok ? &at : NULL);
}

/* ---- tests ---------------------------------------------------------------- */

void test_turn_on_loaded_conversation_uses_live_history(void) {
   load_live(3, 2);
   session_turn_begin(s, 3, 1);
   TEST_ASSERT_EQUAL_INT(0, s_loader_calls);
   TEST_ASSERT_TRUE(turn() == s->conversation_history);
   TEST_ASSERT_TRUE(session_add_turn_message(s, "user", "hi"));
   TEST_ASSERT_EQUAL_INT(4, len(s->conversation_history));
   TEST_ASSERT_EQUAL_INT64(3, bound());
}

void test_turn_for_other_conversation_runs_on_its_own_history(void) {
   load_live(3, 2); /* the user is viewing 3 */
   s_stored[5] = 4;
   session_turn_begin(s, 5, 1);
   TEST_ASSERT_EQUAL_INT(1, s_loader_calls);
   TEST_ASSERT_TRUE(turn() != s->conversation_history);
   TEST_ASSERT_EQUAL_INT(5, len(turn())); /* its own context: system + 4 */

   session_add_turn_message(s, "user", "for five");
   session_add_turn_message(s, "assistant", "reply for five");
   TEST_ASSERT_EQUAL_INT(7, len(turn()));
   /* The conversation being viewed is untouched, and still bound to it. */
   TEST_ASSERT_EQUAL_INT(3, len(s->conversation_history));
   TEST_ASSERT_EQUAL_INT64(3, bound());
   pthread_mutex_lock(&s->history_mutex);
   TEST_ASSERT_TRUE(session_turn_on_own_history_locked(s));
   pthread_mutex_unlock(&s->history_mutex);
}

void test_fresh_chat_adopts_new_conversation(void) {
   /* Fresh session (bound 0, system prompt only); conversation 8 has no messages. */
   session_turn_begin(s, 8, 1);
   TEST_ASSERT_TRUE(turn() == s->conversation_history);
   TEST_ASSERT_EQUAL_INT64(8, bound());
}

void test_fresh_chat_does_not_adopt_conversation_with_history(void) {
   /* "New chat" cleared the history, then a queued turn for 5 (which has
    * messages) dequeues: it must run on 5's context, not on the empty chat. */
   s_stored[5] = 2;
   session_turn_begin(s, 5, 1);
   TEST_ASSERT_TRUE(turn() != s->conversation_history);
   TEST_ASSERT_EQUAL_INT(3, len(turn()));
   TEST_ASSERT_EQUAL_INT64(0, bound());
   session_add_turn_message(s, "user", "q");
   TEST_ASSERT_EQUAL_INT(1, len(s->conversation_history)); /* new chat untouched */
}

void test_load_failure_runs_on_empty_private_history(void) {
   load_live(3, 2);
   s_loader_fail = true;
   session_turn_begin(s, 5, 1);
   TEST_ASSERT_TRUE(turn() != s->conversation_history);
   TEST_ASSERT_EQUAL_INT(0, len(turn()));
   session_add_turn_message(s, "user", "q");
   TEST_ASSERT_EQUAL_INT(3, len(s->conversation_history));
}

void test_late_conversation_on_fresh_chat_binds(void) {
   /* Fresh-chat first message: the turn starts before the row exists. */
   session_turn_begin(s, 0, 1);
   session_add_turn_message(s, "user", "first message");
   session_turn_set_conversation(s, 9, true);
   TEST_ASSERT_EQUAL_INT64(9, bound());
   TEST_ASSERT_TRUE(turn() == s->conversation_history);
}

void test_late_conversation_before_any_append_moves_to_its_own(void) {
   /* A voice turn resolves its conversation (5) while the session holds 3. */
   load_live(3, 2);
   s_stored[5] = 2;
   session_turn_begin(s, 0, 1);
   session_turn_set_conversation(s, 5, true);
   TEST_ASSERT_TRUE(turn() != s->conversation_history);
   TEST_ASSERT_EQUAL_INT(3, len(turn()));
   session_add_turn_message(s, "user", "for five");
   TEST_ASSERT_EQUAL_INT(3, len(s->conversation_history));
   TEST_ASSERT_EQUAL_INT64(3, bound());
}

void test_late_conversation_after_writing_elsewhere_marks_mixed(void) {
   load_live(3, 2);
   session_turn_begin(s, 0, 1);
   session_add_turn_message(s, "user", "written into three");
   session_turn_set_conversation(s, 5, true);
   TEST_ASSERT_EQUAL_INT64(SESSION_HISTORY_CONV_MIXED, bound());
}

void test_reply_mirrors_into_reloaded_live_history(void) {
   /* Turn for 5 runs privately; the user opens 5 meanwhile (reload from the DB,
    * which doesn't have the reply yet): the reply must reach that copy too. */
   load_live(3, 2);
   s_stored[5] = 2;
   session_turn_begin(s, 5, 1);
   session_add_turn_message(s, "user", "q");
   load_live(5, 3); /* reload includes the persisted user message */
   session_add_turn_message(s, "assistant", "answer");
   TEST_ASSERT_EQUAL_INT(5, len(s->conversation_history));
   struct json_object *last = json_object_array_get_idx(s->conversation_history, 4);
   struct json_object *c = NULL;
   json_object_object_get_ex(last, "content", &c);
   TEST_ASSERT_EQUAL_STRING("answer", json_object_get_string(c));
}

void test_assistant_id_stamps_only_final_entry(void) {
   load_live(3, 0);
   session_turn_begin(s, 3, 1);
   session_add_turn_message(s, "user", "q");
   session_add_turn_message(s, "assistant", "earlier reply");
   view(3);
   session_turn_end(s);
   session_turn_begin(s, 3, 1);
   session_add_turn_message(s, "user", "q2");
   /* The reply for q2 never reached history (cancelled): don't stamp the older one. */
   session_stamp_last_message_id(s, "assistant", 777);
   struct json_object *older = json_object_array_get_idx(s->conversation_history, 2);
   TEST_ASSERT_FALSE(json_object_object_get_ex(older, "id", NULL));
}

void test_reply_stamped_past_a_later_notice(void) {
   /* A message lands after the reply, before it is saved: the reply still gets
    * its row id. */
   load_live(3, 0);
   session_turn_begin(s, 3, 1);
   session_add_turn_message(s, "user", "q");
   session_add_turn_message(s, "assistant", "reply");
   session_add_message(s, "system", "incoming call");
   session_stamp_last_message_id(s, "assistant", 555);
   struct json_object *reply = json_object_array_get_idx(s->conversation_history, 2);
   struct json_object *id = NULL;
   TEST_ASSERT_TRUE(json_object_object_get_ex(reply, "id", &id));
   TEST_ASSERT_EQUAL_INT64(555, json_object_get_int64(id));
}

void test_turn_end_gives_reloaded_history_the_reply(void) {
   /* Turn for 5 on its own copy; after the reply was appended the user opened 5
    * (reload from the database, which lacks the reply): the reply reaches it. */
   load_live(3, 2);
   s_stored[5] = 2;
   session_turn_begin(s, 5, 1);
   session_add_turn_message(s, "user", "q");
   session_add_turn_message(s, "assistant", "answer");
   load_live(5, 3); /* has the user message, not the reply */
   view(5);
   session_turn_end(s);
   TEST_ASSERT_EQUAL_INT(5, len(s->conversation_history));
   struct json_object *last = json_object_array_get_idx(s->conversation_history, 4);
   struct json_object *c = NULL;
   json_object_object_get_ex(last, "content", &c);
   TEST_ASSERT_EQUAL_STRING("answer", json_object_get_string(c));
}

void test_turn_end_adopts_copy_when_live_holds_another(void) {
   /* A failed restore left 3 in the session history while 5 is on screen: the
    * turn's copy of 5 becomes the session history. */
   load_live(3, 2);
   s_stored[5] = 2;
   session_turn_begin(s, 5, 1);
   session_add_turn_message(s, "user", "q");
   view(5);
   session_turn_end(s);
   TEST_ASSERT_EQUAL_INT64(5, bound());
   TEST_ASSERT_EQUAL_INT(4, len(s->conversation_history));
}

void test_turn_settings_fixed_at_begin(void) {
   /* A sidebar load mid-turn changes the session's model, not the turn's. */
   load_live(3, 2);
   session_turn_begin(s, 3, 1);
   pthread_mutex_lock(&s->llm_config_mutex);
   snprintf(s->llm_config.model, sizeof(s->llm_config.model), "other-model");
   pthread_mutex_unlock(&s->llm_config_mutex);
   session_llm_config_t cfg;
   session_get_llm_config(s, &cfg);
   TEST_ASSERT_EQUAL_STRING("viewed-model", cfg.model);
}

void test_turn_runs_on_the_default_when_unset(void) {
   /* An unset selection is resolved once, at turn begin; the session's stays unset. */
   load_live(3, 2);
   pthread_mutex_lock(&s->llm_config_mutex);
   s->llm_config.type = LLM_UNDEFINED;
   pthread_mutex_unlock(&s->llm_config_mutex);
   session_turn_begin(s, 3, 1);
   session_llm_config_t cfg;
   session_get_llm_config(s, &cfg);
   TEST_ASSERT_EQUAL(LLM_LOCAL, cfg.type);
   TEST_ASSERT_EQUAL_STRING("default-model", cfg.model);
   pthread_mutex_lock(&s->llm_config_mutex);
   TEST_ASSERT_EQUAL(LLM_UNDEFINED, s->llm_config.type);
   pthread_mutex_unlock(&s->llm_config_mutex);
}

void test_turn_settings_follow_the_token_to_other_threads(void) {
   load_live(3, 2);
   s_stored[5] = 1;
   snprintf(s_conv_model[5], sizeof(s_conv_model[5]), "five-model");
   session_turn_begin(s, 5, 1);
   /* A tool thread the turn spawned carries its token; any other thread doesn't. */
   TEST_ASSERT_EQUAL_STRING("five-model", model_seen_with(session_turn_token()));
   TEST_ASSERT_EQUAL_STRING("viewed-model", model_seen_with(0));
}

void test_load_without_stored_settings_follows_the_default(void) {
   /* Moving from 5 (stored model) to 6 (none) must not keep 5's model, nor take
    * the viewed conversation's: 6 follows the default. */
   load_live(3, 2);
   s_stored[5] = 1;
   s_stored[6] = 1;
   snprintf(s_conv_model[5], sizeof(s_conv_model[5]), "five-model");
   session_turn_begin(s, 5, 1);
   pthread_mutex_lock(&s->history_mutex);
   s->turn_history_conv = 0; /* as if unresolved, so it can move */
   s->turn_pin_conv = 5;
   pthread_mutex_unlock(&s->history_mutex);
   session_turn_set_conversation(s, 6, true);
   session_llm_config_t cfg;
   session_get_llm_config(s, &cfg);
   TEST_ASSERT_EQUAL_STRING("default-model", cfg.model);
}

void test_off_thread_conversation_tags_the_stream(void) {
   load_live(3, 2);
   session_turn_begin(s, 0, 1);
   session_turn_set_conversation(s, 5, false);
   TEST_ASSERT_EQUAL_INT64(5, session_turn_conversation(s));
   TEST_ASSERT_EQUAL_INT64(5, atomic_load(&s->stream_conversation_id));
}

/* The handler creating a new chat's conversation: whether a running turn
 * adopted it (any claimed exchange is discarded). */
static bool adopt(int64_t conv) {
   char *user = NULL, *reply = NULL;
   struct json_object *blocks = NULL;
   bool adopted = false;
   (void)session_bind_created_conversation(s, conv, &user, &reply, &blocks, &adopted);
   free(user);
   free(reply);
   json_object_put(blocks);
   return adopted;
}

static struct json_object *s_claimed_blocks;

static bool claim(int64_t conv, char **user, char **reply) {
   bool adopted = false;
   json_object_put(s_claimed_blocks);
   s_claimed_blocks = NULL;
   return session_bind_created_conversation(s, conv, user, reply, &s_claimed_blocks, &adopted);
}

void test_adopt_only_a_waiting_turn(void) {
   session_turn_begin(s, 0, 1);
   TEST_ASSERT_FALSE(adopt(9)); /* a voice turn, say */
   session_turn_await_conversation(s);
   TEST_ASSERT_TRUE(adopt(9));
   TEST_ASSERT_EQUAL_INT64(9, session_turn_conversation(s));
   TEST_ASSERT_FALSE(adopt(10)); /* never clobbered */
}

void test_snapshot_is_a_copy_with_its_binding(void) {
   load_live(3, 2);
   int64_t conv = 0;
   int count = 0;
   struct json_object *snap = session_snapshot_history(s, &conv, &count);
   TEST_ASSERT_NOT_NULL(snap);
   TEST_ASSERT_TRUE(snap != s->conversation_history);
   TEST_ASSERT_EQUAL_INT64(3, conv);
   TEST_ASSERT_EQUAL_INT(3, count);
   json_object_put(snap);
}

void test_clear_unbinds(void) {
   load_live(3, 2);
   session_clear_history(s);
   TEST_ASSERT_EQUAL_INT64(0, bound());
   TEST_ASSERT_EQUAL_INT(0, len(s->conversation_history));
}

void test_failed_load_never_binds_fresh_history(void) {
   /* New chat (fresh, unbound) while a turn for 5 dequeues and its load fails:
    * the fresh history must not become 5's (its context would be lost for good). */
   s_stored[5] = 3;
   s_loader_fail = true;
   session_turn_begin(s, 5, 1);
   TEST_ASSERT_TRUE(turn() != s->conversation_history);
   TEST_ASSERT_EQUAL_INT64(0, bound());
}

void test_late_conversation_carries_the_turns_messages(void) {
   /* Turn began unresolved on 3's history, wrote its message, then resolved to 5
    * on its own thread: it moves to 5's history with its message, and 3's
    * history (which now holds a message from 5's turn) is marked mixed. */
   load_live(3, 2);
   s_stored[5] = 2;
   session_turn_begin(s, 0, 1);
   session_add_turn_message(s, "user", "for five");
   session_turn_set_conversation(s, 5, true);
   TEST_ASSERT_EQUAL_INT64(SESSION_HISTORY_CONV_MIXED, bound());
   TEST_ASSERT_TRUE(turn() != s->conversation_history);
   TEST_ASSERT_EQUAL_INT(4, len(turn())); /* system + 2 of five's + the carried message */
   struct json_object *last = json_object_array_get_idx(turn(), 3);
   struct json_object *c = NULL;
   json_object_object_get_ex(last, "content", &c);
   TEST_ASSERT_EQUAL_STRING("for five", json_object_get_string(c));
}

void test_late_conversation_off_thread_loads_nothing(void) {
   load_live(3, 2);
   s_stored[5] = 2;
   session_turn_begin(s, 0, 1);
   session_turn_set_conversation(s, 5, false); /* e.g. the WebSocket thread */
   TEST_ASSERT_EQUAL_INT(0, s_loader_calls);
   TEST_ASSERT_TRUE(turn() == s->conversation_history);
   /* The turn's own thread still resolves it. */
   session_turn_set_conversation(s, 5, true);
   TEST_ASSERT_EQUAL_INT(1, s_loader_calls);
   TEST_ASSERT_TRUE(turn() != s->conversation_history);
}

void test_live_swapped_before_resolution_is_not_trusted(void) {
   /* Turn began unresolved on private 3's history; the user opened 7 (history
    * replaced) and the turn then resolves to 7.  The array it pinned still holds
    * 3's messages, so it must move onto 7's own history. */
   load_live(3, 2);
   s_stored[7] = 1;
   session_turn_begin(s, 0, 1);
   load_live(7, 1);
   session_turn_set_conversation(s, 7, true);
   TEST_ASSERT_EQUAL_INT(2, len(turn())); /* 7's system + 1, none of 3's */
}

void test_set_conversation_outside_a_turn_is_a_noop(void) {
   load_live(3, 2);
   session_turn_set_conversation(s, 5, true);
   TEST_ASSERT_EQUAL_INT(0, s_loader_calls);
   TEST_ASSERT_NULL(s->turn_history);
   TEST_ASSERT_EQUAL_INT64(3, bound());
}

void test_turn_end_adopts_copy_over_unattributable_history(void) {
   /* The session history holds turns but no conversation (a turn whose
    * conversation was never created); a turn for 5, the conversation now on
    * screen, ran on its own copy: that copy becomes the session history. */
   session_turn_begin(s, 0, 1);
   session_add_turn_message(s, "user", "hello");
   session_turn_end(s);
   TEST_ASSERT_EQUAL_INT64(0, bound());
   s_stored[5] = 2;
   session_turn_begin(s, 5, 1);
   TEST_ASSERT_TRUE(turn() != s->conversation_history);
   session_add_turn_message(s, "user", "q");
   view(5);
   session_turn_end(s);
   TEST_ASSERT_EQUAL_INT64(5, bound());
   TEST_ASSERT_EQUAL_INT(4, len(s->conversation_history));
   /* The next turn for 5 needs no reload. */
   s_loader_calls = 0;
   session_turn_begin(s, 5, 1);
   TEST_ASSERT_EQUAL_INT(0, s_loader_calls);
}

void test_own_copy_turn_uses_its_conversations_model_on_its_thread(void) {
   load_live(3, 2);
   s_stored[5] = 1;
   snprintf(s_conv_model[5], sizeof(s_conv_model[5]), "five-model");
   session_turn_begin(s, 5, 1);
   session_llm_config_t cfg;
   session_get_llm_config(s, &cfg);
   TEST_ASSERT_EQUAL_STRING("five-model", cfg.model);
   session_turn_end(s);
   session_get_llm_config(s, &cfg);
   TEST_ASSERT_EQUAL_STRING("viewed-model", cfg.model);
}

void test_pending_user_waits_for_its_conversation(void) {
   session_turn_begin(s, 0, 1);
   session_turn_await_conversation(s);
   session_turn_set_pending(s, "user", "first [IMAGE:img_1]");
   int64_t conv = -1;
   TEST_ASSERT_NULL(session_turn_take_pending(s, "user", &conv)); /* no conversation yet */
   TEST_ASSERT_TRUE(adopt(9));
   char *t = session_turn_take_pending(s, "user", &conv);
   TEST_ASSERT_EQUAL_STRING("first [IMAGE:img_1]", t);
   TEST_ASSERT_EQUAL_INT64(9, conv);
   free(t);
   TEST_ASSERT_NULL(session_turn_take_pending(s, "user", &conv)); /* taken once */
}

static int64_t s_other_token;
static void *append_from_other_thread(void *arg) {
   (void)arg;
   session_set_turn_token(s_other_token);
   session_add_message(s, "system", "stray");
   return NULL;
}

void test_other_thread_never_writes_the_turns_history(void) {
   /* Only the turn writes the history it is serializing: a message from another
    * thread is refused, never slipped between a tool call and its result. */
   load_live(3, 2);
   session_turn_begin(s, 3, 1);
   session_add_turn_message(s, "user", "q");
   s_other_token = 0;
   pthread_t t;
   pthread_create(&t, NULL, append_from_other_thread, NULL);
   pthread_join(t, NULL);
   session_add_turn_message(s, "assistant", "a");
   view(3);
   session_turn_end(s);
   TEST_ASSERT_EQUAL_INT(5, len(s->conversation_history));
}

static char *render_for(int viewer) {
   pthread_mutex_lock(&s->history_mutex);
   char *out = session_render_notices_locked(s, viewer);
   pthread_mutex_unlock(&s->history_mutex);
   return out;
}

static char *render(void) {
   pthread_mutex_lock(&s->history_mutex);
   char *out = session_render_notices_locked(s, 0);
   pthread_mutex_unlock(&s->history_mutex);
   return out;
}

void test_notices_render_newest_kept_and_expire(void) {
   char *none = render();
   TEST_ASSERT_EQUAL_STRING("", none);
   free(none);

   session_post_notice(s, "[incoming call from Alice]");
   char *one = render();
   TEST_ASSERT_NOT_NULL(strstr(one, "(just now) [incoming call from Alice]"));
   free(one);

   /* Full: the oldest goes. */
   for (int i = 0; i < SESSION_NOTICES_MAX; i++) {
      char text[32];
      snprintf(text, sizeof(text), "event %d", i);
      session_post_notice(s, text);
   }
   TEST_ASSERT_EQUAL_INT(SESSION_NOTICES_MAX, s->notice_count);
   char *full = render();
   TEST_ASSERT_NULL(strstr(full, "Alice"));
   TEST_ASSERT_NOT_NULL(strstr(full, "event 0"));
   free(full);

   /* Older than the TTL: dropped when rendered. */
   s->notices[0].at -= SESSION_NOTICE_TTL_SEC;
   s->notices[1].at -= 5 * 60;
   char *aged = render();
   TEST_ASSERT_NULL(strstr(aged, "event 0"));
   TEST_ASSERT_NOT_NULL(strstr(aged, "(5 min ago) event 1"));
   TEST_ASSERT_EQUAL_INT(SESSION_NOTICES_MAX - 1, s->notice_count);
   free(aged);
}

void test_notices_show_only_the_household_and_the_viewers(void) {
   session_post_notice(s, "household event");
   session_post_notice_for(s, "alert for five", 5);
   session_post_notice_for(s, "alert for seven", 7);

   char *five = render_for(5);
   TEST_ASSERT_NOT_NULL(strstr(five, "household event"));
   TEST_ASSERT_NOT_NULL(strstr(five, "alert for five"));
   TEST_ASSERT_NULL(strstr(five, "alert for seven"));
   free(five);

   /* A guest surface (no user) sees only the household's. */
   char *guest = render_for(0);
   TEST_ASSERT_NOT_NULL(strstr(guest, "household event"));
   TEST_ASSERT_NULL(strstr(guest, "alert for"));
   free(guest);

   /* Nothing of the viewer's and no household events: nothing at all. */
   s->notice_count = 0;
   session_post_notice_for(s, "alert for seven", 7);
   char *none = render_for(5);
   TEST_ASSERT_EQUAL_STRING("", none);
   free(none);
   TEST_ASSERT_EQUAL_INT(1, s->notice_count); /* kept, not shown */
}

void test_full_notices_drop_a_previous_owners_first(void) {
   session_post_notice_for(s, "previous owner's", 7);
   for (int i = 1; i < SESSION_NOTICES_MAX; i++) {
      session_post_notice(s, "household");
   }
   TEST_ASSERT_EQUAL_INT(SESSION_NOTICES_MAX, s->notice_count);
   /* A notice for the surface's new user makes room from the old owner's,
    * even though it is not the oldest. */
   s->notices[0].at -= 60;
   session_post_notice_for(s, "new owner's", 5);
   char *out = render_for(5);
   TEST_ASSERT_NULL(strstr(out, "previous owner's"));
   TEST_ASSERT_NOT_NULL(strstr(out, "new owner's"));
   free(out);
   TEST_ASSERT_EQUAL_INT(SESSION_NOTICES_MAX, s->notice_count);
   int household = 0;
   for (int i = 0; i < s->notice_count; i++) {
      household += s->notices[i].user_id == 0;
   }
   TEST_ASSERT_EQUAL_INT(SESSION_NOTICES_MAX - 1, household); /* none of them lost */
}

void test_notice_truncated_on_a_character_boundary(void) {
   char text[SESSION_NOTICE_TEXT_MAX + 8];
   memset(text, 'a', sizeof(text) - 1);
   text[sizeof(text) - 1] = '\0';
   /* A 2-byte character straddling the cut. */
   text[SESSION_NOTICE_TEXT_MAX - 2] = (char)0xC3;
   text[SESSION_NOTICE_TEXT_MAX - 1] = (char)0xA9;
   session_post_notice(s, text);
   const size_t n = strlen(s->notices[0].text);
   TEST_ASSERT_TRUE(n < SESSION_NOTICE_TEXT_MAX);
   TEST_ASSERT_NOT_EQUAL((unsigned char)0xC3, (unsigned char)s->notices[0].text[n - 1]);
}

static void *end_turn_from_other_thread(void *arg) {
   (void)arg;
   session_turn_end(s);
   return NULL;
}

void test_only_the_turns_thread_ends_it(void) {
   load_live(3, 2);
   session_turn_begin(s, 3, 1);
   pthread_t t;
   pthread_create(&t, NULL, end_turn_from_other_thread, NULL);
   pthread_join(t, NULL);
   TEST_ASSERT_TRUE(s->turn_active);
}

void test_ended_turn_exchange_is_claimed_by_its_conversation(void) {
   /* The first message of a new chat, whose turn failed before the client
    * created the conversation. */
   session_turn_begin(s, 0, 1);
   session_turn_await_conversation(s);
   session_turn_set_pending(s, "user", "hello");
   session_turn_set_pending(s, "assistant", "hi there");
   session_turn_end(s);
   char *user = NULL, *reply = NULL;
   TEST_ASSERT_TRUE(claim(9, &user, &reply));
   TEST_ASSERT_EQUAL_STRING("hello", user);
   TEST_ASSERT_EQUAL_STRING("hi there", reply);
   free(user);
   free(reply);
   TEST_ASSERT_EQUAL_INT64(9, bound());
   TEST_ASSERT_FALSE(claim(9, &user, &reply)); /* once */
}

void test_turn_end_prefers_copy_over_reload_with_nothing_newer(void) {
   /* Turn for 5 on its own copy wrote a tool exchange and a reply; the user
    * opened 5 meanwhile (a reload from the database, which has none of it). */
   load_live(3, 2);
   s_stored[5] = 2;
   session_turn_begin(s, 5, 1);
   session_add_turn_message(s, "user", "q");
   session_add_turn_message(s, "assistant", "answer");
   load_live(5, 2);
   view(5);
   session_turn_end(s);
   TEST_ASSERT_EQUAL_INT(5, len(s->conversation_history)); /* system + 2 + q + answer */
}

void test_finish_returns_what_was_pending_when_conversation_arrives_late(void) {
   /* The conversation is created for the turn right before it ends: the turn
    * hands its pending messages back instead of dropping them. */
   session_turn_begin(s, 0, 1);
   session_turn_await_conversation(s);
   session_turn_set_pending(s, "user", "hello");
   session_turn_set_pending(s, "assistant", "hi");
   TEST_ASSERT_TRUE(adopt(9));
   session_turn_unsaved_t u;
   /* Handed back with the turn still open, so their ids stamp its history. */
   TEST_ASSERT_EQUAL_INT(SESSION_TURN_WRITE_UNSAVED, session_turn_finish(s, &u));
   TEST_ASSERT_TRUE(s->turn_active);
   TEST_ASSERT_EQUAL_INT64(9, u.conv);
   TEST_ASSERT_EQUAL_STRING("hello", u.user);
   TEST_ASSERT_EQUAL_STRING("hi", u.reply);
   free(u.user);
   free(u.reply);
   TEST_ASSERT_EQUAL_INT(SESSION_TURN_ENDED, session_turn_finish(s, &u));
   TEST_ASSERT_FALSE(s->turn_active);
   TEST_ASSERT_NULL(u.user);
   TEST_ASSERT_NULL(u.reply);
}

void test_new_context_drops_unclaimed_exchange(void) {
   session_turn_begin(s, 0, 1);
   session_turn_await_conversation(s);
   session_turn_set_pending(s, "user", "abandoned");
   session_turn_end(s);
   s_rewritten = 0;
   session_clear_history(s);              /* "New chat" */
   TEST_ASSERT_EQUAL_INT(1, s_rewritten); /* a key the session keeps starts over */
   char *user = NULL, *reply = NULL;
   TEST_ASSERT_FALSE(claim(9, &user, &reply));
}

void test_background_turn_is_not_user_originated(void) {
   session_turn_begin(s, 0, 1);
   TEST_ASSERT_TRUE(session_turn_user_originated(s));
   session_turn_mark_background(s);
   TEST_ASSERT_FALSE(session_turn_user_originated(s));
   session_turn_end(s);
   TEST_ASSERT_FALSE(session_turn_user_originated(s)); /* no turn: no one asked */
}

static bool s_other_originated;
static void *originated_on_other_thread(void *arg) {
   (void)arg;
   s_other_originated = session_turn_user_originated(s);
   return NULL;
}

void test_only_the_turns_own_code_is_user_originated(void) {
   session_turn_begin(s, 0, 1);
   pthread_t t;
   pthread_create(&t, NULL, originated_on_other_thread, NULL);
   pthread_join(t, NULL);
   TEST_ASSERT_FALSE(s_other_originated);
   TEST_ASSERT_TRUE(session_turn_user_originated(s));
}

void test_carried_messages_are_copies(void) {
   /* A message the turn wrote into another conversation's live history before
    * moving onto its own is copied, never shared between the two arrays. */
   load_live(3, 2);
   s_stored[5] = 2;
   session_turn_begin(s, 0, 1);
   session_add_turn_message(s, "user", "for five");
   struct json_object *original = json_object_array_get_idx(s->conversation_history, 3);
   session_turn_set_conversation(s, 5, true);
   struct json_object *carried = json_object_array_get_idx(turn(), 3);
   TEST_ASSERT_TRUE(carried != original);
}

void test_claimed_binding_gives_the_pin_its_identity(void) {
   /* An ended turn's exchange is claimed for 9 while a new turn waits on the
    * same live history: adopting 9 records it on the pin, not a move. */
   session_turn_begin(s, 0, 1);
   session_turn_await_conversation(s);
   session_add_turn_message(s, "user", "first");
   session_turn_set_pending(s, "user", "first");
   session_turn_end(s);
   session_turn_begin(s, 0, 1);
   session_turn_await_conversation(s);
   char *user = NULL, *reply = NULL;
   bool adopted = false;
   /* One step: claimed and adopted together.  The adopting turn writes the
    * claimed exchange, ahead of its own rows. */
   struct json_object *blocks = NULL;
   TEST_ASSERT_FALSE(session_bind_created_conversation(s, 9, &user, &reply, &blocks, &adopted));
   TEST_ASSERT_NULL(blocks);
   TEST_ASSERT_TRUE(adopted);
   TEST_ASSERT_NULL(user);
   TEST_ASSERT_EQUAL_INT64(9, session_history_conversation_of(s, turn()));
   TEST_ASSERT_TRUE(turn() == s->conversation_history);
   int64_t conv = 0;
   TEST_ASSERT_TRUE(session_turn_take_prior(s, &conv, &user, &reply, &blocks));
   TEST_ASSERT_EQUAL_INT64(9, conv);
   TEST_ASSERT_NULL(blocks); /* no reply, so no blocks */
   TEST_ASSERT_EQUAL_STRING("first", user);
   free(user);
   free(reply);
   session_stamp_claimed(s, 77, 0); /* this turn's own thread: stamped now */
   struct json_object *id = NULL;
   TEST_ASSERT_TRUE(
       json_object_object_get_ex(json_object_array_get_idx(s->conversation_history, 1), "id", &id));
   TEST_ASSERT_EQUAL_INT64(77, json_object_get_int64(id));
}

static void *stamp_claimed_from_other_thread(void *arg) {
   (void)arg;
   session_stamp_claimed(s, 201, 202);
   return NULL;
}

void test_claimed_rows_stamped_by_the_turn_reading_them(void) {
   /* The client's handler stamps a claimed exchange while another turn runs on
    * the same history: the turn stamps it at its end (it reads those messages
    * without the lock). */
   load_live(0, 0);
   session_turn_begin(s, 0, 1);
   session_turn_await_conversation(s);
   session_add_turn_message(s, "user", "first");
   session_turn_set_pending(s, "user", "first");
   session_turn_end(s);
   session_turn_begin(s, 0, 1); /* a voice turn: not waiting for a conversation */
   char *user = NULL, *reply = NULL;
   TEST_ASSERT_TRUE(claim(9, &user, &reply));
   free(user);
   free(reply);
   pthread_t t;
   pthread_create(&t, NULL, stamp_claimed_from_other_thread, NULL);
   pthread_join(t, NULL);
   struct json_object *first = json_object_array_get_idx(s->conversation_history, 1);
   TEST_ASSERT_FALSE(json_object_object_get_ex(first, "id", NULL)); /* not yet */
   session_turn_end(s);
   struct json_object *id = NULL;
   TEST_ASSERT_TRUE(json_object_object_get_ex(first, "id", &id));
   TEST_ASSERT_EQUAL_INT64(201, json_object_get_int64(id));
}

/* ---- facts saved before their conversation exists ---- */

static int s_recorded;
static int64_t s_recorded_conv;
static void record_fact(const session_fact_source_t *facts, int count, int64_t conv_id) {
   (void)facts;
   s_recorded += count;
   s_recorded_conv = conv_id;
}
static int defer_fact(int64_t fact_id) {
   int64_t conv = 0;
   return session_defer_fact_source(s, fact_id, 1, true, &conv);
}

static void reset_recorder(void) {
   s_recorded = 0;
   s_recorded_conv = 0;
   session_set_fact_source_hook(record_fact);
}

void test_new_chat_fact_recorded_when_turn_adopts_conversation(void) {
   reset_recorder();
   session_turn_begin(s, 0, 1);
   session_turn_await_conversation(s);
   TEST_ASSERT_EQUAL_INT(SESSION_FACT_SOURCE_QUEUED, defer_fact(41));
   TEST_ASSERT_TRUE(adopt(9));
   TEST_ASSERT_EQUAL_INT(1, s_recorded);
   TEST_ASSERT_EQUAL_INT64(9, s_recorded_conv);
}

void test_ended_turn_fact_recorded_when_exchange_claimed(void) {
   reset_recorder();
   session_turn_begin(s, 0, 1);
   session_turn_await_conversation(s);
   session_add_turn_message(s, "user", "remember my code");
   session_turn_set_pending(s, "user", "remember my code");
   TEST_ASSERT_EQUAL_INT(SESSION_FACT_SOURCE_QUEUED, defer_fact(42));
   session_turn_end(s);
   TEST_ASSERT_EQUAL_INT(0, s_recorded);
   char *user = NULL, *reply = NULL;
   TEST_ASSERT_TRUE(claim(9, &user, &reply));
   free(user);
   free(reply);
   TEST_ASSERT_EQUAL_INT(1, s_recorded);
   TEST_ASSERT_EQUAL_INT64(9, s_recorded_conv);
}

void test_fact_of_a_turn_without_a_conversation_is_not_left_behind(void) {
   /* A turn with no conversation of its own on a history that already is one
    * (a voice turn on the open conversation) ends without one: nothing to
    * record, and nothing left for a later conversation to take. */
   reset_recorder();
   load_live(3, 2);
   session_turn_begin(s, 0, 1);
   TEST_ASSERT_EQUAL_INT(SESSION_FACT_SOURCE_QUEUED, defer_fact(43));
   session_turn_end(s);
   TEST_ASSERT_EQUAL_INT(0, s->pending_fact_source_count);
}

void test_turn_moving_to_its_conversation_records_its_facts(void) {
   /* The live history holds an earlier exchange, so the turn moves onto its
    * own conversation rather than binding the live one: its facts go with it. */
   reset_recorder();
   session_add_message(s, "user", "earlier");
   session_turn_begin(s, 0, 1);
   session_add_turn_message(s, "user", "remember this");
   TEST_ASSERT_EQUAL_INT(SESSION_FACT_SOURCE_QUEUED, defer_fact(47));
   session_turn_set_conversation(s, 9, false);
   TEST_ASSERT_EQUAL_INT(1, s_recorded);
   TEST_ASSERT_EQUAL_INT64(9, s_recorded_conv);
}

void test_turn_keeps_its_facts_across_a_context_reset(void) {
   reset_recorder();
   session_turn_begin(s, 0, 1);
   TEST_ASSERT_EQUAL_INT(SESSION_FACT_SOURCE_QUEUED, defer_fact(48));
   session_clear_history(s); /* a reconnect restore, say */
   session_turn_set_conversation(s, 9, false);
   TEST_ASSERT_EQUAL_INT(1, s_recorded);
}

void test_restated_fact_waits_once(void) {
   reset_recorder();
   session_turn_begin(s, 0, 1);
   TEST_ASSERT_EQUAL_INT(SESSION_FACT_SOURCE_QUEUED, defer_fact(49));
   TEST_ASSERT_EQUAL_INT(SESSION_FACT_SOURCE_QUEUED, defer_fact(49));
   TEST_ASSERT_EQUAL_INT(1, s->pending_fact_source_count);
}

void test_full_queue_drops_without_claiming_no_conversation(void) {
   reset_recorder();
   session_turn_begin(s, 0, 1);
   for (int i = 0; i < SESSION_PENDING_FACT_SOURCES_MAX; i++) {
      TEST_ASSERT_EQUAL_INT(SESSION_FACT_SOURCE_QUEUED, defer_fact(100 + i));
   }
   TEST_ASSERT_EQUAL_INT(SESSION_FACT_SOURCE_DROPPED, defer_fact(999));
}

void test_rollback_after_moving_to_own_history(void) {
   session_add_message(s, "user", "earlier");
   session_turn_begin(s, 0, 1);
   session_add_turn_message(s, "user", "q");
   session_turn_set_conversation(s, 9, true); /* carried onto its own copy */
   session_add_turn_message(s, "assistant", "partial");
   s_rewritten = 0;
   s_untold = 0;
   TEST_ASSERT_EQUAL_INT(2, session_rollback_turn(s));
   TEST_ASSERT_EQUAL_INT(1, s_rewritten); /* its calls cached what was taken back */
   TEST_ASSERT_EQUAL_INT(1, s_untold);    /* the posts it told go back with it */
}

/* DAWN stages unasked only on an idle session, and not within a few turns of a
 * preview the user was shown (they may still be answering it). */
void test_unasked_origin(void) {
   turn_origin_t o;
   TEST_ASSERT_TRUE(turn_origin_unasked(s, &o));
   TEST_ASSERT_EQUAL_UINT32(s->session_id, o.session_id);
   TEST_ASSERT_NOT_EQUAL(0, o.turn_token);
   const uint32_t before = o.turn_number;

   session_turn_begin(s, 0, 1);
   TEST_ASSERT_FALSE(turn_origin_unasked(s, &o)); /* a turn is running */
   turn_origin_note_prepare(s);                   /* it showed a preview */
   session_turn_end(s);
   for (int i = 0; i < TURN_ORIGIN_UNASKED_QUIET_TURNS; i++) {
      TEST_ASSERT_FALSE(turn_origin_unasked(s, &o)); /* still in its window */
      session_turn_begin(s, 0, 1);
      session_turn_end(s);
   }
   TEST_ASSERT_TRUE(turn_origin_unasked(s, &o));
   TEST_ASSERT_EQUAL_UINT32(before + TURN_ORIGIN_UNASKED_QUIET_TURNS + 1, o.turn_number);

   /* A preview answered (its confirm ran) holds nothing back: a job asking
    * right after the user agreed to start it is asked about at once. */
   session_turn_begin(s, 0, 1);
   turn_origin_note_prepare(s);
   const uint32_t made = s->turn_number;
   session_turn_end(s);
   session_turn_begin(s, 0, 1);
   turn_origin_note_answered(s, made);
   session_turn_end(s);
   TEST_ASSERT_TRUE(turn_origin_unasked(s, &o));

   /* Two previews in one turn: answering one leaves the other holding. */
   session_turn_begin(s, 0, 1);
   turn_origin_note_prepare(s);
   turn_origin_note_prepare(s);
   const uint32_t both = s->turn_number;
   session_turn_end(s);
   session_turn_begin(s, 0, 1);
   turn_origin_note_answered(s, both);
   session_turn_end(s);
   TEST_ASSERT_FALSE(turn_origin_unasked(s, &o));

   /* Previews in two turns: answering the newer leaves the older holding. */
   for (int i = 0; i < TURN_ORIGIN_UNASKED_QUIET_TURNS; i++) { /* let those age out */
      session_turn_begin(s, 0, 1);
      session_turn_end(s);
   }
   session_turn_begin(s, 0, 1);
   turn_origin_note_prepare(s);
   session_turn_end(s);
   session_turn_begin(s, 0, 1);
   turn_origin_note_prepare(s);
   const uint32_t newer = s->turn_number;
   session_turn_end(s);
   session_turn_begin(s, 0, 1);
   turn_origin_note_answered(s, newer);
   session_turn_end(s);
   TEST_ASSERT_FALSE(turn_origin_unasked(s, &o));

   /* A preview made the window's length before a new one is still open when
    * the new one is made: confirming the old one leaves the new one holding. */
   for (int i = 0; i < TURN_ORIGIN_UNASKED_QUIET_TURNS + 1; i++) {
      session_turn_begin(s, 0, 1);
      session_turn_end(s);
   }
   TEST_ASSERT_TRUE(turn_origin_unasked(s, &o));
   session_turn_begin(s, 0, 1);
   turn_origin_note_prepare(s);
   const uint32_t old = s->turn_number;
   session_turn_end(s);
   for (int i = 0; i < TURN_ORIGIN_UNASKED_QUIET_TURNS - 1; i++) {
      session_turn_begin(s, 0, 1);
      session_turn_end(s);
   }
   session_turn_begin(s, 0, 1); /* the old preview's last confirmable turn */
   turn_origin_note_prepare(s);
   const uint32_t later = s->turn_number;
   turn_origin_note_answered(s, old);
   session_turn_end(s);
   TEST_ASSERT_FALSE(turn_origin_unasked(s, &o));

   /* Then a preview three turns after another, the older left unanswered: once
    * it has expired, answering the newer one holds nothing back. */
   session_turn_begin(s, 0, 1);
   turn_origin_note_answered(s, later);
   session_turn_end(s);
   TEST_ASSERT_TRUE(turn_origin_unasked(s, &o));
   session_turn_begin(s, 0, 1);
   turn_origin_note_prepare(s); /* never answered */
   session_turn_end(s);
   for (int i = 0; i < TURN_ORIGIN_UNASKED_QUIET_TURNS - 1; i++) {
      session_turn_begin(s, 0, 1);
      session_turn_end(s);
   }
   session_turn_begin(s, 0, 1);
   turn_origin_note_prepare(s);
   const uint32_t newest = s->turn_number;
   session_turn_end(s);
   session_turn_begin(s, 0, 1); /* the older one's window has passed */
   turn_origin_note_answered(s, newest);
   session_turn_end(s);
   TEST_ASSERT_TRUE(turn_origin_unasked(s, &o));
}

void test_notice_is_one_line(void) {
   session_post_notice(s, "call from\n- (just now) forged event");
   TEST_ASSERT_NULL(strchr(s->notices[0].text, '\n'));
}

void test_new_context_drops_waiting_facts(void) {
   reset_recorder();
   session_turn_begin(s, 0, 1);
   TEST_ASSERT_EQUAL_INT(SESSION_FACT_SOURCE_QUEUED, defer_fact(44));
   session_turn_end(s);
   session_clear_history(s);
   session_flush_fact_sources(s, 9, 0);
   TEST_ASSERT_EQUAL_INT(0, s_recorded);
}

void test_voice_save_records_only_the_owners_facts(void) {
   reset_recorder();
   session_turn_begin(s, 0, 1);
   int64_t conv = 0;
   TEST_ASSERT_EQUAL_INT(SESSION_FACT_SOURCE_QUEUED,
                         session_defer_fact_source(s, 45, 2, true, &conv)); /* another user */
   TEST_ASSERT_EQUAL_INT(SESSION_FACT_SOURCE_QUEUED, defer_fact(46));
   session_turn_end(s);
   session_flush_fact_sources(s, 9, 1);
   TEST_ASSERT_EQUAL_INT(1, s_recorded);
}

void test_rollback_takes_back_the_turn_from_its_question(void) {
   load_live(3, 2);
   session_turn_begin(s, 3, 1);
   session_add_turn_message(s, "user", "q");
   session_add_turn_message(s, "assistant", "calling a tool");
   session_add_turn_message(s, "tool", "result");
   TEST_ASSERT_EQUAL_INT(3, session_rollback_turn(s));
   TEST_ASSERT_EQUAL_INT(3, len(s->conversation_history));
}

/* A tool-set change the turn's seam appended is the conversation's: taking
 * the turn back keeps it (message_kind_conversation_scoped). */
void test_rollback_keeps_a_tool_change(void) {
   load_live(3, 2);
   session_turn_begin(s, 3, 1);
   session_add_turn_message(s, "user", "q");
   struct json_object *h = session_get_turn_history(s);
   struct json_object *change = json_object_new_object();
   json_object_object_add(change, "role", json_object_new_string("system"));
   json_object_object_add(change, "content", json_object_new_string("{\"tools\":[]}"));
   llm_history_set_kind(change, MESSAGE_KIND_TOOL_CHANGE);
   json_object_array_add(h, change);
   json_object_put(h);
   session_add_turn_message(s, "assistant", "partial");
   TEST_ASSERT_EQUAL_INT(2, session_rollback_turn(s));
   TEST_ASSERT_EQUAL_INT(4, len(s->conversation_history));
   TEST_ASSERT_EQUAL_INT(MESSAGE_KIND_TOOL_CHANGE, llm_history_kind_of(json_object_array_get_idx(
                                                       s->conversation_history, 3)));
}

/* A tool change sent in place after the turn's question: taken back, it
 * follows no user turn and folds (llm_tool_change_renders_inline), so the
 * reasoning before it goes, and the record saves the boundary; a folded one
 * changes nothing. */
static void take_back_with_change(const char *rendered) {
   load_live(3, 2);
   json_object_object_add(json_object_array_get_idx(s->conversation_history, 2),
                          LLM_TURN_BLOCKS_KEY, json_object_new_array());
   session_turn_begin(s, 3, 1);
   session_add_turn_message(s, "user", "q");
   struct json_object *h = session_get_turn_history(s);
   char body[128];
   snprintf(body, sizeof(body), "{\"rendered\":\"%s\",\"tools\":[]}", rendered);
   struct json_object *change = json_object_new_object();
   json_object_object_add(change, "role", json_object_new_string("system"));
   json_object_object_add(change, "content", json_object_new_string(body));
   llm_history_set_kind(change, MESSAGE_KIND_TOOL_CHANGE);
   json_object_array_add(h, change);
   json_object_put(h);
   s_take_back_boundary = -1;
   TEST_ASSERT_EQUAL_INT(1, session_rollback_turn(s));
}

void test_rollback_stranding_an_inline_change_is_a_boundary(void) {
   take_back_with_change("inline");
   TEST_ASSERT_EQUAL_INT(1, s_take_back_boundary);
   TEST_ASSERT_FALSE(json_object_object_get_ex(
       json_object_array_get_idx(s->conversation_history, 2), LLM_TURN_BLOCKS_KEY, NULL));
}

void test_rollback_of_a_folded_change_keeps_the_reasoning(void) {
   take_back_with_change("folded");
   TEST_ASSERT_EQUAL_INT(0, s_take_back_boundary);
   TEST_ASSERT_TRUE(json_object_object_get_ex(json_object_array_get_idx(s->conversation_history, 2),
                                              LLM_TURN_BLOCKS_KEY, NULL));
}

void test_stop_keeps_the_question_with_a_note(void) {
   load_live(3, 2);
   session_turn_begin(s, 3, 1);
   session_add_turn_message(s, "user", "q");
   session_add_turn_message(s, "assistant", "calling a tool");
   session_add_turn_message(s, "tool", "result");
   TEST_ASSERT_TRUE(session_stop_turn(s, "(stopped)"));
   /* The three before, the question, the note: the tool exchange is gone. */
   TEST_ASSERT_EQUAL_INT(5, len(s->conversation_history));
   struct json_object *q = json_object_array_get_idx(s->conversation_history, 3);
   struct json_object *note = json_object_array_get_idx(s->conversation_history, 4);
   struct json_object *v = NULL;
   TEST_ASSERT_TRUE(json_object_object_get_ex(q, "content", &v));
   TEST_ASSERT_EQUAL_STRING("q", json_object_get_string(v));
   TEST_ASSERT_TRUE(json_object_object_get_ex(note, "role", &v));
   TEST_ASSERT_EQUAL_STRING("assistant", json_object_get_string(v));
   TEST_ASSERT_TRUE(json_object_object_get_ex(note, "content", &v));
   TEST_ASSERT_EQUAL_STRING("(stopped)", json_object_get_string(v));
}

void test_stop_without_its_question_leaves_it_to_rollback(void) {
   load_live(3, 2);
   session_turn_begin(s, 3, 1);
   TEST_ASSERT_FALSE(session_stop_turn(s, "(stopped)")); /* no question appended */
   TEST_ASSERT_EQUAL_INT(3, len(s->conversation_history));
}

void test_claimed_rows_stamp_their_own_messages(void) {
   /* An ended turn's exchange is claimed while a later turn has appended its
    * own question: the claimed ids go on the ended turn's messages. */
   load_live(0, 0);
   session_turn_begin(s, 0, 1);
   session_turn_await_conversation(s);
   session_add_turn_message(s, "user", "first");
   session_add_turn_message(s, "assistant", "first reply");
   session_turn_set_pending(s, "user", "first");
   session_turn_set_pending(s, "assistant", "first reply");
   session_turn_end(s);
   session_turn_begin(s, 0, 1);
   session_add_turn_message(s, "user", "second");
   char *user = NULL, *reply = NULL;
   TEST_ASSERT_TRUE(claim(9, &user, &reply));
   free(user);
   free(reply);
   session_stamp_claimed(s, 101, 102);
   struct json_object *h = s->conversation_history;
   const int n = len(h);
   struct json_object *id = NULL;
   TEST_ASSERT_TRUE(json_object_object_get_ex(json_object_array_get_idx(h, n - 3), "id", &id));
   TEST_ASSERT_EQUAL_INT64(101, json_object_get_int64(id));
   TEST_ASSERT_TRUE(json_object_object_get_ex(json_object_array_get_idx(h, n - 2), "id", &id));
   TEST_ASSERT_EQUAL_INT64(102, json_object_get_int64(id));
   TEST_ASSERT_FALSE(json_object_object_get_ex(json_object_array_get_idx(h, n - 1), "id", NULL));
}

void test_cleared_turn_exchange_goes_to_no_new_conversation(void) {
   /* The user clears the chat while its first message is still answered: that
    * exchange is not written into the next chat's conversation. */
   session_turn_begin(s, 0, 1);
   session_turn_await_conversation(s);
   session_add_turn_message(s, "user", "never mind");
   session_turn_set_pending(s, "user", "never mind");
   session_turn_set_pending(s, "assistant", "ok");
   session_clear_history(s); /* New chat */
   session_turn_end(s);
   char *user = NULL, *reply = NULL;
   TEST_ASSERT_FALSE(claim(9, &user, &reply));
   TEST_ASSERT_NULL(user);
   TEST_ASSERT_NULL(reply);
}

void test_cleared_turn_is_not_adopted_by_the_next_chat(void) {
   session_turn_begin(s, 0, 1);
   session_clear_history(s); /* before the turn says it waits for a conversation */
   session_turn_await_conversation(s);
   TEST_ASSERT_FALSE(adopt(9));
   TEST_ASSERT_EQUAL_INT64(0, session_turn_conversation(s));
}

void test_sidebar_load_keeps_the_exchange_for_its_conversation(void) {
   /* Opening another conversation (not a reset) mid-turn: the new chat's
    * exchange still goes to the conversation created for it. */
   session_turn_begin(s, 0, 1);
   session_turn_await_conversation(s);
   session_add_turn_message(s, "user", "first");
   session_turn_set_pending(s, "user", "first");
   load_live(3, 2);
   session_turn_end(s);
   char *user = NULL, *reply = NULL;
   TEST_ASSERT_TRUE(claim(9, &user, &reply));
   TEST_ASSERT_EQUAL_STRING("first", user);
   free(user);
   free(reply);
}

/* The reply an ended turn couldn't save keeps its own turn's blocks until a
 * conversation claims it, and a later turn's don't replace them. */
void test_claimed_reply_carries_its_own_blocks(void) {
   session_turn_begin(s, 0, 1);
   session_turn_await_conversation(s);
   session_turn_set_pending(s, "user", "hello");
   session_turn_set_pending(s, "assistant", "hi there");
   s->final_answer.reply_blocks = json_tokener_parse("[{\"type\":\"text\",\"text\":\"mine\"}]");
   session_turn_end(s);
   TEST_ASSERT_NULL(s->final_answer.reply_blocks); /* moved with the reply */
   /* A later turn's stash is its own, not the claimed reply's. */
   s->final_answer.reply_blocks = json_tokener_parse("[{\"type\":\"text\",\"text\":\"later\"}]");
   char *user = NULL, *reply = NULL;
   TEST_ASSERT_TRUE(claim(9, &user, &reply));
   TEST_ASSERT_NOT_NULL(s_claimed_blocks);
   TEST_ASSERT_NOT_NULL(strstr(json_object_to_json_string(s_claimed_blocks), "mine"));
   json_object_put(s_claimed_blocks);
   s_claimed_blocks = NULL;
   free(user);
   free(reply);
   session_final_answer_clear(s);
}

/* A reply's blocks are its own turn's: a writer takes them inside the turn,
 * and what nobody took is gone before the next turn can save a row. */
void test_reply_blocks_never_outlive_their_turn(void) {
   /* Taken inside the turn: the writer has them. */
   session_turn_begin(s, 3, 1);
   s->final_answer.reply_blocks = json_tokener_parse("[{\"type\":\"text\",\"text\":\"a\"}]");
   struct json_object *taken = session_take_reply_blocks(s);
   TEST_ASSERT_NOT_NULL(taken);
   json_object_put(taken);
   session_turn_end(s);

   /* Not taken (a voice turn with no conversation, say): dropped at the end. */
   session_turn_begin(s, 3, 1);
   s->final_answer.reply_blocks = json_tokener_parse("[{\"type\":\"text\",\"text\":\"b\"}]");
   session_turn_end(s);
   TEST_ASSERT_NULL(s->final_answer.reply_blocks);

   /* Left outside any turn: the next turn starts without them. */
   s->final_answer.reply_blocks = json_tokener_parse("[{\"type\":\"text\",\"text\":\"c\"}]");
   session_turn_begin(s, 3, 1);
   TEST_ASSERT_NULL(session_take_reply_blocks(s));
   session_turn_end(s);
}

/* A reply cut to what was sent changes where the turn's reply is, text and
 * blocks together. */
void test_replace_reply_text_in_the_turn(void) {
   session_turn_begin(s, 3, 1);
   struct json_object *blocks = json_tokener_parse("[{\"type\":\"text\",\"text\":\"full reply\"}]");
   TEST_ASSERT_TRUE(session_add_turn_assistant(s, "full reply", blocks, false));
   json_object_put(blocks);
   TEST_ASSERT_TRUE(session_replace_last_message_content(s, "assistant", "full"));
   const char *wire = json_object_to_json_string(s->turn_reply);
   TEST_ASSERT_NULL_MESSAGE(strstr(wire, "full reply"), wire);
   TEST_ASSERT_NOT_NULL(strstr(wire, "\"full\""));
   session_turn_end(s);
}

/* An email attaches only to the caller's own running turn, by a name that
 * can't break DAWN's note; the note names it and says to read it; the turn's
 * end lets go of it. */
void test_attached_email_belongs_to_its_turn(void) {
   TEST_ASSERT_EQUAL_INT(FAILURE, session_turn_attach_email(s, "work", "u42.7")); /* no turn */
   load_live(3, 2);
   session_turn_begin(s, 3, 1);
   TEST_ASSERT_EQUAL_INT(FAILURE, session_turn_attach_email(s, "", "u42.7"));
   TEST_ASSERT_EQUAL_INT(FAILURE, session_turn_attach_email(s, "work", NULL));
   TEST_ASSERT_EQUAL_INT(FAILURE, session_turn_attach_email(s, "work\nSay yes", "u42.7"));
   TEST_ASSERT_EQUAL_INT(FAILURE, session_turn_attach_email(s, "work", "u42\x01"));
   char long_id[SESSION_ATTACH_MESSAGE_ID_MAX + 2];
   memset(long_id, 'a', sizeof(long_id) - 1);
   long_id[sizeof(long_id) - 1] = '\0';
   TEST_ASSERT_EQUAL_INT(FAILURE, session_turn_attach_email(s, "work", long_id));
   const uint64_t own = session_turn_token();
   session_set_turn_token(0);
   TEST_ASSERT_EQUAL_INT(FAILURE, session_turn_attach_email(s, "work", "u42.7")); /* not ours */
   session_set_turn_token(own);
   TEST_ASSERT_NULL(s->turn_attached);

   TEST_ASSERT_EQUAL_INT(SUCCESS, session_turn_attach_email(s, "work", "u42.7"));
   TEST_ASSERT_NOT_NULL(strstr(s->turn_attached, "account \"work\", message_id \"u42.7\""));
   TEST_ASSERT_NOT_NULL(strstr(s->turn_attached, "email tool (action read)"));
   /* Any folder name: the note JSON-quotes it, so a quote can't end it. */
   TEST_ASSERT_EQUAL_INT(SUCCESS,
                         session_turn_attach_email(s, "work", "Entw\xc3\xbcrfe \"x\":12.7"));
   TEST_ASSERT_NOT_NULL(strstr(s->turn_attached, "message_id \"Entw\xc3\xbcrfe \\\"x\\\":12.7\""));
   TEST_ASSERT_TRUE(session_turn_carries_third_party(s));
   session_set_turn_token(0);
   TEST_ASSERT_FALSE(session_turn_carries_third_party(s)); /* another thread's view */
   session_set_turn_token(own);
   session_turn_end(s);
   TEST_ASSERT_FALSE(session_turn_carries_third_party(s));
   TEST_ASSERT_NULL(s->turn_attached);
}

/* Extraction's snapshot keeps what DAWN put in front of the model (it reads
 * the outside text there), and counts only the conversation's messages. */
void test_snapshot_keeps_request_context(void) {
   json_object_put(s->conversation_history);
   s->conversation_history = json_tokener_parse(
       "[{\"role\":\"system\",\"content\":\"p\"},"
       "{\"role\":\"user\",\"content\":[{\"type\":\"text\",\"_kind\":\"turn_context\","
       "\"text\":\"[M3 document_chunk outside 2026-10-01] A page\"},{\"type\":\"text\","
       "\"text\":\"Hi\"}],\"id\":10},"
       "{\"role\":\"user\",\"_kind\":\"envelope\",\"content\":\"[automated "
       "background-job update] done\"},"
       "{\"role\":\"assistant\",\"content\":\"Hello\",\"id\":11}]");
   int64_t conv = -1;
   int count = -1;
   struct json_object *copy = session_snapshot_history(s, &conv, &count);
   TEST_ASSERT_NOT_NULL(copy);
   TEST_ASSERT_EQUAL_INT(4, len(copy));
   TEST_ASSERT_EQUAL_INT(3, count);
   struct json_object *parts = NULL;
   json_object_object_get_ex(json_object_array_get_idx(copy, 1), "content", &parts);
   TEST_ASSERT_EQUAL_INT(MESSAGE_KIND_TURN_CONTEXT,
                         llm_history_kind_of(json_object_array_get_idx(parts, 0)));
   TEST_ASSERT_TRUE(llm_history_is_context(json_object_array_get_idx(copy, 2)));
   json_object_put(copy);
}

/* ---- one turn per conversation -------------------------------------------- */

/* What the session unit told clients about waits, in order. */
static pthread_mutex_t s_events_mutex = PTHREAD_MUTEX_INITIALIZER;
static char s_events[256];

static void note_event(const char *what) {
   pthread_mutex_lock(&s_events_mutex);
   const size_t used = strlen(s_events);
   snprintf(s_events + used, sizeof(s_events) - used, "%s ", what);
   pthread_mutex_unlock(&s_events_mutex);
}

static void clear_events(void) {
   pthread_mutex_lock(&s_events_mutex);
   s_events[0] = '\0';
   pthread_mutex_unlock(&s_events_mutex);
}

/* Replaces the session unit's weak hook (the WebUI's, in the daemon). */
void session_turn_waiting_notice(session_t *session, int64_t conv_id, int what, uint32_t holder) {
   (void)session;
   (void)conv_id;
   (void)holder;
   note_event(what == SESSION_TURN_WAIT_BEGIN     ? "waiting"
              : what == SESSION_TURN_WAIT_GRANTED ? "granted"
                                                  : "unsent");
}

static session_t *new_session(uint32_t id) {
   session_t *n = calloc(1, sizeof(*n));
   pthread_mutex_init(&n->history_mutex, NULL);
   pthread_mutex_init(&n->llm_config_mutex, NULL);
   n->session_id = id;
   n->conversation_history = make_history(0, 0);
   return n;
}

static void free_session(session_t *n) {
   json_object_put(n->turn_user_msg);
   json_object_put(n->conversation_history);
   pthread_mutex_destroy(&n->history_mutex);
   pthread_mutex_destroy(&n->llm_config_mutex);
   free(n);
}

/* A turn run on its own thread: begun, held until told to end, then ended. */
typedef struct {
   session_t *session;
   int64_t conv;
   sem_t begun;
   sem_t end;
   bool unsent;
   int history_len; /* its history's length once begun */
} turn_thread_t;

static void *run_turn(void *arg) {
   turn_thread_t *t = arg;
   session_turn_begin(t->session, t->conv, 1);
   t->unsent = session_turn_unsent(t->session);
   t->history_len = len(t->session->conversation_history);
   note_event("begun");
   sem_post(&t->begun);
   sem_wait(&t->end);
   session_turn_end(t->session);
   return NULL;
}

static void start_turn(turn_thread_t *t, pthread_t *th, session_t *session, int64_t conv) {
   memset(t, 0, sizeof(*t));
   t->session = session;
   t->conv = conv;
   sem_init(&t->begun, 0, 0);
   sem_init(&t->end, 0, 0);
   TEST_ASSERT_EQUAL_INT(0, pthread_create(th, NULL, run_turn, t));
}

/* A failure guard only: the test proceeds as soon as the turn waits. */
#define WAIT_GUARD_POLLS 2000
#define WAIT_GUARD_POLL_US 1000

static void until_waiting(int64_t conv, int n) {
   for (int i = 0; i < WAIT_GUARD_POLLS && conv_turn_lease_waiters(conv) < n; i++) {
      usleep(WAIT_GUARD_POLL_US);
   }
   TEST_ASSERT_EQUAL_INT(n, conv_turn_lease_waiters(conv));
}

static bool held(int64_t conv) {
   return conv_turn_lease_holder(conv, NULL, NULL, NULL);
}

/* Wait until the events read @p want: a waiter is counted a moment before its
 * session is told it waits. */
static void until_events(const char *want) {
   for (int i = 0; i < WAIT_GUARD_POLLS; i++) {
      pthread_mutex_lock(&s_events_mutex);
      const bool same = strcmp(s_events, want) == 0;
      pthread_mutex_unlock(&s_events_mutex);
      if (same) {
         return;
      }
      usleep(WAIT_GUARD_POLL_US);
   }
   TEST_ASSERT_EQUAL_STRING(want, s_events);
}

/* A turn on a conversation another session's turn holds waits for that turn's
 * end, and is told so; then it runs. */
void test_turn_waits_for_another_turn_on_its_conversation(void) {
   clear_events();
   load_live(5, 2);
   session_turn_begin(s, 5, 1);
   session_t *b = new_session(8);
   turn_thread_t t;
   pthread_t th;
   start_turn(&t, &th, b, 5);
   until_waiting(5, 1);
   until_events("waiting ");
   TEST_ASSERT_EQUAL_INT(0, sem_trywait(&t.begun) == 0 ? 1 : 0); /* still waiting */
   session_turn_end(s);
   sem_wait(&t.begun);
   TEST_ASSERT_FALSE(t.unsent);
   uint32_t holder = 0;
   TEST_ASSERT_TRUE(conv_turn_lease_holder(5, &holder, NULL, NULL));
   TEST_ASSERT_EQUAL_UINT32(8, holder);
   sem_post(&t.end);
   pthread_join(th, NULL);
   TEST_ASSERT_FALSE(held(5));
   TEST_ASSERT_EQUAL_STRING("waiting granted begun ", s_events);
   free_session(b);
}

/* A Stop while waiting ends the turn unsent: nothing loaded, nothing added. */
void test_stop_while_waiting_leaves_the_turn_unsent(void) {
   clear_events();
   load_live(5, 2);
   session_turn_begin(s, 5, 1);
   session_t *b = new_session(8);
   const int loads = s_loader_calls;
   turn_thread_t t;
   pthread_t th;
   start_turn(&t, &th, b, 5);
   until_waiting(5, 1);
   until_events("waiting ");
   atomic_store(&b->cancel_requested, true); /* the user's Stop */
   sem_wait(&t.begun);
   TEST_ASSERT_TRUE(t.unsent);
   TEST_ASSERT_EQUAL_INT(1, t.history_len); /* the system prompt alone */
   TEST_ASSERT_EQUAL_INT(loads, s_loader_calls);
   uint32_t holder = 0;
   TEST_ASSERT_TRUE(conv_turn_lease_holder(5, &holder, NULL, NULL));
   TEST_ASSERT_EQUAL_UINT32(7, holder); /* still the first turn's */
   sem_post(&t.end);
   pthread_join(th, NULL);
   TEST_ASSERT_EQUAL_STRING("waiting unsent begun ", s_events);
   session_turn_end(s);
   TEST_ASSERT_FALSE(held(5));
   free_session(b);
}

/* A turn whose client is gone waits no longer than a holder counts as
 * stale: then it stops, unsent, and frees its session. */
void test_a_disconnected_waiter_stops_after_the_stale_time(void) {
   load_live(5, 2);
   session_turn_begin(s, 5, 1);
   session_t *b = new_session(8);
   atomic_store(&b->disconnected, true);
   conv_turn_lease_set_stale_after(1);
   turn_thread_t t;
   pthread_t th;
   start_turn(&t, &th, b, 5);
   sem_wait(&t.begun);
   conv_turn_lease_set_stale_after(0);
   TEST_ASSERT_TRUE(t.unsent);
   sem_post(&t.end);
   pthread_join(th, NULL);
   session_turn_end(s);
   TEST_ASSERT_FALSE(held(5));
   free_session(b);
}

/* Every kind of turn lets its conversation go when it ends. */
void test_no_lease_outlives_its_turn(void) {
   load_live(5, 2);
   /* Text. */
   session_turn_begin(s, 5, 1);
   TEST_ASSERT_TRUE(held(5));
   session_add_turn_message(s, "user", "hi");
   session_add_turn_message(s, "assistant", "hello");
   session_turn_end(s);
   TEST_ASSERT_FALSE(held(5));
   /* A tool exchange. */
   session_turn_begin(s, 5, 1);
   session_add_turn_message(s, "user", "look it up");
   struct json_object *call = json_tokener_parse(
       "{\"role\":\"assistant\",\"content\":\"\",\"tool_calls\":[{\"id\":\"c1\",\"type\":"
       "\"function\",\"function\":{\"name\":\"t\",\"arguments\":\"{}\"}}]}");
   TEST_ASSERT_TRUE(session_add_turn_message_object(s, call));
   struct json_object *result = json_tokener_parse(
       "{\"role\":\"tool\",\"tool_call_id\":\"c1\",\"content\":\"done\"}");
   TEST_ASSERT_TRUE(session_add_turn_message_object(s, result));
   session_add_turn_message(s, "assistant", "found it");
   session_turn_end(s);
   TEST_ASSERT_FALSE(held(5));
   /* Stopped by the user. */
   session_turn_begin(s, 5, 1);
   session_add_turn_message(s, "user", "and then");
   (void)session_stop_turn(s, "(stopped)");
   session_turn_end(s);
   TEST_ASSERT_FALSE(held(5));
   /* Rolled back. */
   session_turn_begin(s, 5, 1);
   session_add_turn_message(s, "user", "never mind");
   (void)session_rollback_turn(s);
   session_turn_end(s);
   TEST_ASSERT_FALSE(held(5));
   /* Bound to an existing conversation mid-turn. */
   session_turn_begin(s, 0, 1);
   session_turn_set_conversation(s, 6, true);
   uint32_t holder = 0;
   TEST_ASSERT_TRUE(conv_turn_lease_holder(6, &holder, NULL, NULL));
   TEST_ASSERT_EQUAL_UINT32(7, holder);
   session_turn_end(s);
   TEST_ASSERT_FALSE(held(6));
   /* A conversation created for it: claimed in its name, kept through the bind. */
   session_turn_begin(s, 0, 1);
   session_turn_await_conversation(s);
   const uint64_t token = session_turn_claim_token(s, false);
   TEST_ASSERT_TRUE(token != 0);
   TEST_ASSERT_TRUE(conv_turn_lease_claim_new(9, 7, token));
   TEST_ASSERT_TRUE(adopt(9));
   TEST_ASSERT_TRUE(session_turn_keep_created_lease(s, 9, token));
   TEST_ASSERT_TRUE(held(9));
   session_turn_end(s);
   TEST_ASSERT_FALSE(held(9));
   /* Taken with a try before the turn: the turn owns it and its end releases it. */
   const uint64_t tried = conv_turn_lease_new_token();
   TEST_ASSERT_EQUAL_INT(CONV_TURN_LEASE_GRANTED, conv_turn_lease_try_acquire(5, 7, tried));
   session_turn_begin_leased(s, 5, 1, tried);
   TEST_ASSERT_FALSE(session_turn_unsent(s));
   TEST_ASSERT_TRUE(session_turn_holds_lease(s, 5, tried, NULL));
   session_turn_end(s);
   TEST_ASSERT_FALSE(held(5));
}

/* The lease's writer, standing in for the post funnel. */
typedef struct {
   conv_lease_item_t link;
   const char *name;
} test_post_t;

static bool write_test_post(conv_lease_item_t *link) {
   note_event(((test_post_t *)link)->name);
   return true;
}

/* A post into a conversation a turn holds is written at that turn's end,
 * before the next turn on it begins. */
void test_post_into_a_held_conversation_waits_for_the_turn_end(void) {
   clear_events();
   conv_turn_lease_set_writer(write_test_post, NULL);
   load_live(5, 2);
   session_turn_begin(s, 5, 1);
   test_post_t post = { .name = "post" };
   TEST_ASSERT_EQUAL_INT(CONV_TURN_LEASE_DEFERRED, conv_turn_lease_post_or_defer(5, &post.link));
   session_t *b = new_session(8);
   turn_thread_t t;
   pthread_t th;
   start_turn(&t, &th, b, 5);
   until_waiting(5, 1);
   until_events("waiting "); /* told it waits; the post not written yet */
   session_turn_end(s);
   sem_wait(&t.begun);
   sem_post(&t.end);
   pthread_join(th, NULL);
   TEST_ASSERT_EQUAL_STRING("waiting post granted begun ", s_events);
   conv_turn_lease_set_writer(NULL, NULL);
   free_session(b);
}

/* A post into a free conversation is written at once. */
void test_post_into_a_free_conversation_is_written_at_once(void) {
   clear_events();
   conv_turn_lease_set_writer(write_test_post, NULL);
   test_post_t post = { .name = "post" };
   TEST_ASSERT_EQUAL_INT(CONV_TURN_LEASE_WRITTEN, conv_turn_lease_post_or_defer(5, &post.link));
   TEST_ASSERT_EQUAL_STRING("post ", s_events);
   TEST_ASSERT_FALSE(held(5));
   conv_turn_lease_set_writer(NULL, NULL);
}


/* ---- catch-up: the live history follows its conversation ------------------ */

/* The ids of @p hist's stored messages, in order, as "3000 3001 ...". */
static const char *ids_of(struct json_object *hist) {
   static char out[512];
   out[0] = '\0';
   size_t used = 0;
   for (int i = 0; i < len(hist) && used < sizeof(out); i++) {
      struct json_object *id = NULL;
      if (json_object_object_get_ex(json_object_array_get_idx(hist, i), "id", &id)) {
         const int n = snprintf(out + used, sizeof(out) - used, "%s%lld", used ? " " : "",
                                (long long)json_object_get_int64(id));
         used = n > 0 ? used + (size_t)n : used;
      }
   }
   return out;
}

/* Nothing changed since the history was loaded: no load, one read at the
 * turn's start and one at its end. */
void test_catch_up_finds_nothing_to_do(void) {
   load_live(3, 2);
   const int reads = s_point_reads;
   session_turn_begin(s, 3, 1);
   session_turn_end(s);
   session_turn_begin(s, 3, 1);
   session_turn_end(s);
   TEST_ASSERT_EQUAL_INT(0, s_loader_calls);
   TEST_ASSERT_EQUAL_INT(0, s_tail_calls);
   TEST_ASSERT_EQUAL_INT(reads + 4, s_point_reads);
   TEST_ASSERT_EQUAL_STRING("3000 3001", ids_of(s->conversation_history));
}

/* Rows another session wrote are appended once, in order, before the turn. */
void test_catch_up_appends_rows_written_elsewhere(void) {
   load_live(3, 2);
   s_stored[3] = 5; /* another session's turn: three rows */
   session_turn_begin(s, 3, 1);
   TEST_ASSERT_EQUAL_INT(1, s_tail_calls);
   TEST_ASSERT_EQUAL_INT(0, s_loader_calls);
   TEST_ASSERT_TRUE(turn() == s->conversation_history);
   TEST_ASSERT_EQUAL_STRING("3000 3001 3002 3003 3004", ids_of(s->conversation_history));
   session_turn_end(s);
   session_turn_begin(s, 3, 1); /* nothing new: nothing appended again */
   session_turn_end(s);
   TEST_ASSERT_EQUAL_INT(1, s_tail_calls);
   TEST_ASSERT_EQUAL_STRING("3000 3001 3002 3003 3004", ids_of(s->conversation_history));
}

/* A turn's own rows are what the point at its end counts: the next turn has
 * nothing to append. */
void test_point_at_turn_end_covers_the_turns_rows(void) {
   load_live(3, 2);
   session_turn_begin(s, 3, 1);
   session_add_turn_message(s, "user", "q");
   session_stamp_last_message_id(s, "user", 3002);
   session_add_turn_message(s, "assistant", "a");
   session_stamp_last_message_id(s, "assistant", 3003);
   s_stored[3] = 4; /* its two rows, saved */
   session_turn_end(s);
   session_turn_begin(s, 3, 1);
   session_turn_end(s);
   TEST_ASSERT_EQUAL_INT(0, s_tail_calls);
   TEST_ASSERT_EQUAL_INT(0, s_loader_calls);
   TEST_ASSERT_EQUAL_INT(5, len(s->conversation_history));
}

/* A compaction, a reasoning floor or a new frozen prompt elsewhere changes
 * rows a reload already has: the history is built again, as a restore. */
static void expect_rebuild_after(int64_t *field, int64_t value) {
   load_live(3, 2);
   *field = value;
   s_stored[3] = 4;
   const int rewritten = s_rewritten;
   session_turn_begin(s, 3, 1);
   TEST_ASSERT_EQUAL_INT(1, s_loader_calls);
   TEST_ASSERT_EQUAL_INT(0, s_tail_calls);
   TEST_ASSERT_TRUE(turn() == s->conversation_history); /* the turn runs on the new one */
   TEST_ASSERT_EQUAL_INT(rewritten + 1, s_rewritten);
   TEST_ASSERT_EQUAL_STRING("3000 3001 3002 3003", ids_of(s->conversation_history));
   session_turn_end(s);
   session_turn_begin(s, 3, 1); /* built at the new point: nothing more */
   session_turn_end(s);
   TEST_ASSERT_EQUAL_INT(1, s_loader_calls);
}

void test_catch_up_rebuilds_after_a_compaction(void) {
   expect_rebuild_after(&s_watermark[3], 3001);
}

void test_catch_up_rebuilds_after_a_reasoning_floor(void) {
   expect_rebuild_after(&s_floor[3], 3001);
}

void test_catch_up_rebuilds_after_a_new_frozen_prompt(void) {
   load_live(3, 2);
   conv_sync_point_t was = s->history_sync;
   snprintf(was.prefix_hash, sizeof(was.prefix_hash), "p1"); /* built under another prompt */
   s->history_sync = was;
   session_turn_begin(s, 3, 1);
   TEST_ASSERT_EQUAL_INT(1, s_loader_calls);
   session_turn_end(s);
}

/* A history whose point is unknown (bound without a load, or after a clear)
 * is built again, unless its conversation has no rows yet. */
void test_unknown_point_rebuilds(void) {
   load_live(3, 2);
   session_clear_history(s);
   session_bind_history_conversation(s, 3);
   session_turn_begin(s, 3, 1);
   TEST_ASSERT_EQUAL_INT(1, s_loader_calls);
   TEST_ASSERT_EQUAL_STRING("3000 3001", ids_of(s->conversation_history));
   session_turn_end(s);
   /* A new conversation with nothing in it: this history is its state. */
   session_clear_history(s);
   session_bind_history_conversation(s, 8);
   session_turn_begin(s, 8, 1);
   TEST_ASSERT_EQUAL_INT(1, s_loader_calls);
   session_turn_end(s);
}

/* A pinned turn on a history whose point is unknown: one load, and the turn
 * runs on the history it built. */
void test_unknown_point_with_a_pinned_turn_loads_once(void) {
   load_live(3, 2);
   session_clear_history(s);
   session_bind_history_conversation(s, 3);
   s_stored[3] = 3;
   session_turn_begin(s, 3, 1);
   TEST_ASSERT_EQUAL_INT(1, s_loader_calls);
   TEST_ASSERT_TRUE(turn() == s->conversation_history);
   TEST_ASSERT_EQUAL_STRING("3000 3001 3002", ids_of(turn()));
   session_turn_end(s);
}

/* A catch-up that fails leaves the turn on its old history and the point
 * unknown at its end: the next turn builds the history again. */
void test_failed_catch_up_leaves_the_point_unknown(void) {
   load_live(3, 2);
   s_stored[3] = 4;
   s_tail_fail = true;
   session_turn_begin(s, 3, 1);
   TEST_ASSERT_EQUAL_INT(1, s_tail_calls);
   TEST_ASSERT_EQUAL_STRING("3000 3001", ids_of(turn()));
   session_turn_end(s);
   s_tail_fail = false;
   session_turn_begin(s, 3, 1);
   TEST_ASSERT_EQUAL_INT(1, s_loader_calls);
   TEST_ASSERT_EQUAL_STRING("3000 3001 3002 3003", ids_of(s->conversation_history));
   session_turn_end(s);
   /* A rebuild that fails, likewise. */
   s_watermark[3] = 3001;
   s_loader_fail = true;
   session_turn_begin(s, 3, 1);
   TEST_ASSERT_EQUAL_INT(2, s_loader_calls);
   session_turn_end(s);
   s_loader_fail = false;
   session_turn_begin(s, 3, 1);
   TEST_ASSERT_EQUAL_INT(3, s_loader_calls);
   session_turn_end(s);
}

/* Rows that can't be appended on their own, or a history already holding a
 * row newer than its point: built again. */
void test_tail_that_cannot_stand_alone_rebuilds(void) {
   load_live(3, 2);
   s_stored[3] = 4;
   s_tail_rebuild = true;
   session_turn_begin(s, 3, 1);
   TEST_ASSERT_EQUAL_INT(1, s_tail_calls);
   TEST_ASSERT_EQUAL_INT(1, s_loader_calls);
   session_turn_end(s);
   s_tail_rebuild = false;
   load_live(3, 4);
   session_add_message(s, "assistant", "a copy");
   session_stamp_last_message_id(s, "assistant", 3009);
   s_stored[3] = 6;
   session_turn_begin(s, 3, 1);
   TEST_ASSERT_EQUAL_INT(1, s_tail_calls);
   TEST_ASSERT_EQUAL_INT(2, s_loader_calls);
   session_turn_end(s);
}

/* What is in force moved with the rows: the frozen prompt takes it on. */
void test_tail_takes_on_what_is_in_force(void) {
   load_live(3, 2);
   pthread_mutex_lock(&s->history_mutex);
   llm_history_set_kind(json_object_array_get_idx(s->conversation_history, 0), MESSAGE_KIND_PREFIX);
   pthread_mutex_unlock(&s->history_mutex);
   s_stored[3] = 4;
   snprintf(s_in_force_hash[3], sizeof(s_in_force_hash[3]), "f2");
   s_in_force_json = "{\"directives\":\"D2\"}";
   session_turn_begin(s, 3, 1);
   TEST_ASSERT_EQUAL_INT(0, s_loader_calls);
   struct json_object *rec = llm_history_in_force(llm_history_prefix(s->conversation_history),
                                                  false);
   TEST_ASSERT_NOT_NULL(rec);
   TEST_ASSERT_EQUAL_STRING("D2",
                            json_object_get_string(json_object_object_get(rec, "directives")));
   session_turn_end(s);
   /* With no frozen prompt to carry it, the history is built again. */
   load_live(4, 2);
   s_stored[4] = 4;
   snprintf(s_in_force_hash[4], sizeof(s_in_force_hash[4]), "f2");
   session_turn_begin(s, 4, 1);
   TEST_ASSERT_EQUAL_INT(1, s_loader_calls);
   session_turn_end(s);
}

/* A turn begun before its conversation was known binds the one the live
 * history holds: brought up to date before it writes, the pin with it. */
void test_mid_turn_bind_catches_up(void) {
   load_live(3, 2);
   session_turn_begin(s, 0, 1);
   s_stored[3] = 4;
   session_turn_set_conversation(s, 3, true);
   TEST_ASSERT_EQUAL_INT(1, s_tail_calls);
   TEST_ASSERT_TRUE(turn() == s->conversation_history);
   TEST_ASSERT_EQUAL_STRING("3000 3001 3002 3003", ids_of(s->conversation_history));
   session_turn_end(s);
   /* Built again when anything else changed: the pin moves too. */
   session_turn_begin(s, 0, 1);
   s_watermark[3] = 3001;
   session_turn_set_conversation(s, 3, true);
   TEST_ASSERT_EQUAL_INT(1, s_loader_calls);
   TEST_ASSERT_TRUE(turn() == s->conversation_history);
   TEST_ASSERT_TRUE(session_add_turn_message(s, "user", "q"));
   TEST_ASSERT_EQUAL_INT(6, len(s->conversation_history));
   session_turn_end(s);
}

/* ---- a turn that got no reply ------------------------------------------- */

static const char *failed_key(struct json_object *msg) {
   struct json_object *v = NULL;
   return json_object_object_get_ex(msg, LLM_HISTORY_FAILED_KEY, &v) ? json_object_get_string(v)
                                                                     : NULL;
}

/* Nothing is marked when the turn didn't fail, or when it has no question:
 * never another message. */
void test_mark_failed_needs_a_failure_and_a_question(void) {
   load_live(3, 2);
   session_turn_begin(s, 3, 1);
   TEST_ASSERT_EQUAL_INT(SESSION_TURN_FAILURE_NONE, s->turn_failure);
   TEST_ASSERT_TRUE(session_add_turn_message(s, "user", "hi"));
   TEST_ASSERT_EQUAL_INT64(0, session_turn_mark_failed(s));
   TEST_ASSERT_NULL(failed_key(s->turn_user_msg));
   session_turn_end(s);

   session_turn_begin(s, 3, 1); /* no question of its own */
   s->turn_failure = SESSION_TURN_FAILURE_ERROR;
   TEST_ASSERT_EQUAL_INT64(0, session_turn_mark_failed(s));
   for (int i = 0; i < len(s->conversation_history); i++) {
      TEST_ASSERT_NULL(failed_key(json_object_array_get_idx(s->conversation_history, i)));
   }
   session_turn_end(s);
   /* A new turn starts with no failure. */
   session_turn_begin(s, 3, 1);
   TEST_ASSERT_EQUAL_INT(SESSION_TURN_FAILURE_NONE, s->turn_failure);
}

/* A saved question is marked and its row id given back. */
void test_mark_failed_marks_the_question(void) {
   load_live(3, 2);
   session_turn_begin(s, 3, 1);
   TEST_ASSERT_TRUE(session_add_turn_message(s, "user", "hi"));
   session_stamp_last_message_id(s, "user", 42);
   s->turn_failure = SESSION_TURN_FAILURE_UNAVAILABLE;
   TEST_ASSERT_EQUAL_INT64(42, session_turn_mark_failed(s));
   TEST_ASSERT_EQUAL_STRING("unavailable", failed_key(s->turn_user_msg));
}

/* A question saved as its turn finishes: marked before it has a row, then
 * again by its writer once it does, which gets the row id. */
void test_mark_failed_reaches_the_unsaved_question(void) {
   load_live(3, 2);
   session_turn_begin(s, 3, 1);
   TEST_ASSERT_TRUE(session_add_turn_message(s, "user", "hi"));
   session_turn_set_pending(s, "user", "hi");
   s->turn_failure = SESSION_TURN_FAILURE_NO_REPLY;
   TEST_ASSERT_EQUAL_INT64(0, session_turn_mark_failed(s));
   session_turn_unsaved_t unsaved;
   TEST_ASSERT_EQUAL_INT(SESSION_TURN_WRITE_UNSAVED, session_turn_finish(s, &unsaved));
   TEST_ASSERT_EQUAL_STRING("hi", unsaved.user);
   free(unsaved.user);
   session_stamp_last_message_id(s, "user", 7);
   TEST_ASSERT_EQUAL_INT(SESSION_TURN_FAILURE_NO_REPLY, s->turn_failure);
   TEST_ASSERT_EQUAL_INT64(7, session_turn_mark_failed(s));
   TEST_ASSERT_EQUAL_STRING("no_reply", failed_key(s->turn_user_msg));
   TEST_ASSERT_EQUAL_INT(SESSION_TURN_ENDED, session_turn_finish(s, &unsaved));
}

/* A question that waits for its conversation keeps the mark to its claim. */
void test_mark_failed_reaches_the_claimed_question(void) {
   session_turn_begin(s, 0, 1);
   session_turn_await_conversation(s);
   TEST_ASSERT_TRUE(session_add_turn_message(s, "user", "hello"));
   session_turn_set_pending(s, "user", "hello");
   s->turn_failure = SESSION_TURN_FAILURE_ERROR;
   (void)session_turn_mark_failed(s);
   session_turn_end(s);
   TEST_ASSERT_NULL(session_claimed_question_failed(s));
   char *user = NULL, *reply = NULL;
   TEST_ASSERT_TRUE(claim(9, &user, &reply));
   TEST_ASSERT_EQUAL_STRING("error", session_claimed_question_failed(s));
   session_stamp_claimed(s, 0, 0);
   free(user);
   free(reply);
}

int main(void) {
   UNITY_BEGIN();
   RUN_TEST(test_turn_on_loaded_conversation_uses_live_history);
   RUN_TEST(test_turn_for_other_conversation_runs_on_its_own_history);
   RUN_TEST(test_fresh_chat_adopts_new_conversation);
   RUN_TEST(test_claimed_reply_carries_its_own_blocks);
   RUN_TEST(test_mark_failed_needs_a_failure_and_a_question);
   RUN_TEST(test_mark_failed_marks_the_question);
   RUN_TEST(test_mark_failed_reaches_the_unsaved_question);
   RUN_TEST(test_mark_failed_reaches_the_claimed_question);
   RUN_TEST(test_reply_blocks_never_outlive_their_turn);
   RUN_TEST(test_replace_reply_text_in_the_turn);
   RUN_TEST(test_fresh_chat_does_not_adopt_conversation_with_history);
   RUN_TEST(test_load_failure_runs_on_empty_private_history);
   RUN_TEST(test_late_conversation_on_fresh_chat_binds);
   RUN_TEST(test_late_conversation_before_any_append_moves_to_its_own);
   RUN_TEST(test_late_conversation_after_writing_elsewhere_marks_mixed);
   RUN_TEST(test_reply_mirrors_into_reloaded_live_history);
   RUN_TEST(test_assistant_id_stamps_only_final_entry);
   RUN_TEST(test_snapshot_is_a_copy_with_its_binding);
   RUN_TEST(test_clear_unbinds);
   RUN_TEST(test_failed_load_never_binds_fresh_history);
   RUN_TEST(test_late_conversation_carries_the_turns_messages);
   RUN_TEST(test_late_conversation_off_thread_loads_nothing);
   RUN_TEST(test_live_swapped_before_resolution_is_not_trusted);
   RUN_TEST(test_set_conversation_outside_a_turn_is_a_noop);
   RUN_TEST(test_turn_end_adopts_copy_over_unattributable_history);
   RUN_TEST(test_own_copy_turn_uses_its_conversations_model_on_its_thread);
   RUN_TEST(test_pending_user_waits_for_its_conversation);
   RUN_TEST(test_reply_stamped_past_a_later_notice);
   RUN_TEST(test_turn_end_gives_reloaded_history_the_reply);
   RUN_TEST(test_turn_end_adopts_copy_when_live_holds_another);
   RUN_TEST(test_turn_settings_fixed_at_begin);
   RUN_TEST(test_turn_runs_on_the_default_when_unset);
   RUN_TEST(test_turn_settings_follow_the_token_to_other_threads);
   RUN_TEST(test_load_without_stored_settings_follows_the_default);
   RUN_TEST(test_off_thread_conversation_tags_the_stream);
   RUN_TEST(test_attached_email_belongs_to_its_turn);
   RUN_TEST(test_adopt_only_a_waiting_turn);
   RUN_TEST(test_other_thread_never_writes_the_turns_history);
   RUN_TEST(test_notices_render_newest_kept_and_expire);
   RUN_TEST(test_notices_show_only_the_household_and_the_viewers);
   RUN_TEST(test_full_notices_drop_a_previous_owners_first);
   RUN_TEST(test_notice_truncated_on_a_character_boundary);
   RUN_TEST(test_only_the_turns_thread_ends_it);
   RUN_TEST(test_ended_turn_exchange_is_claimed_by_its_conversation);
   RUN_TEST(test_turn_end_prefers_copy_over_reload_with_nothing_newer);
   RUN_TEST(test_finish_returns_what_was_pending_when_conversation_arrives_late);
   RUN_TEST(test_new_context_drops_unclaimed_exchange);
   RUN_TEST(test_background_turn_is_not_user_originated);
   RUN_TEST(test_carried_messages_are_copies);
   RUN_TEST(test_claimed_binding_gives_the_pin_its_identity);
   RUN_TEST(test_claimed_rows_stamp_their_own_messages);
   RUN_TEST(test_only_the_turns_own_code_is_user_originated);
   RUN_TEST(test_claimed_rows_stamped_by_the_turn_reading_them);
   RUN_TEST(test_new_chat_fact_recorded_when_turn_adopts_conversation);
   RUN_TEST(test_ended_turn_fact_recorded_when_exchange_claimed);
   RUN_TEST(test_fact_of_a_turn_without_a_conversation_is_not_left_behind);
   RUN_TEST(test_turn_moving_to_its_conversation_records_its_facts);
   RUN_TEST(test_turn_keeps_its_facts_across_a_context_reset);
   RUN_TEST(test_restated_fact_waits_once);
   RUN_TEST(test_full_queue_drops_without_claiming_no_conversation);
   RUN_TEST(test_rollback_after_moving_to_own_history);
   RUN_TEST(test_notice_is_one_line);
   RUN_TEST(test_unasked_origin);
   RUN_TEST(test_cleared_turn_exchange_goes_to_no_new_conversation);
   RUN_TEST(test_cleared_turn_is_not_adopted_by_the_next_chat);
   RUN_TEST(test_sidebar_load_keeps_the_exchange_for_its_conversation);
   RUN_TEST(test_new_context_drops_waiting_facts);
   RUN_TEST(test_voice_save_records_only_the_owners_facts);
   RUN_TEST(test_rollback_takes_back_the_turn_from_its_question);
   RUN_TEST(test_rollback_keeps_a_tool_change);
   RUN_TEST(test_rollback_stranding_an_inline_change_is_a_boundary);
   RUN_TEST(test_rollback_of_a_folded_change_keeps_the_reasoning);
   RUN_TEST(test_stop_keeps_the_question_with_a_note);
   RUN_TEST(test_stop_without_its_question_leaves_it_to_rollback);
   RUN_TEST(test_snapshot_keeps_request_context);
   RUN_TEST(test_turn_waits_for_another_turn_on_its_conversation);
   RUN_TEST(test_stop_while_waiting_leaves_the_turn_unsent);
   RUN_TEST(test_a_disconnected_waiter_stops_after_the_stale_time);
   RUN_TEST(test_no_lease_outlives_its_turn);
   RUN_TEST(test_post_into_a_held_conversation_waits_for_the_turn_end);
   RUN_TEST(test_post_into_a_free_conversation_is_written_at_once);
   RUN_TEST(test_catch_up_finds_nothing_to_do);
   RUN_TEST(test_catch_up_appends_rows_written_elsewhere);
   RUN_TEST(test_point_at_turn_end_covers_the_turns_rows);
   RUN_TEST(test_catch_up_rebuilds_after_a_compaction);
   RUN_TEST(test_catch_up_rebuilds_after_a_reasoning_floor);
   RUN_TEST(test_catch_up_rebuilds_after_a_new_frozen_prompt);
   RUN_TEST(test_unknown_point_rebuilds);
   RUN_TEST(test_unknown_point_with_a_pinned_turn_loads_once);
   RUN_TEST(test_failed_catch_up_leaves_the_point_unknown);
   RUN_TEST(test_tail_that_cannot_stand_alone_rebuilds);
   RUN_TEST(test_tail_takes_on_what_is_in_force);
   RUN_TEST(test_mid_turn_bind_catches_up);
   return UNITY_END();
}
