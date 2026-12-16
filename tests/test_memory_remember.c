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
 *
 * Unit tests for the remember tool (memoryCallback) on a real schema: the
 * conversation a remembered fact is recorded as learned in, and the refusal
 * when a turn has more facts waiting for its conversation than it can track.
 */

#define AUTH_DB_INTERNAL_ALLOWED

#include <json-c/json.h>
#include <math.h>
#include <pthread.h>
#include <sqlite3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "auth/auth_db.h"
#include "auth/auth_db_internal.h"
#include "auth/auth_db_messages.h"
#include "bench_prompt_pieces.h"
#include "config/dawn_config.h"
#include "core/embedding_engine.h"
#include "core/outside_kind.h"
#include "core/session_manager.h"
#include "dawn_error.h"
#include "llm/llm_third_party.h"
#include "memory/memory_db.h"
#include "memory/memory_db_entities.h"
#include "memory/memory_embeddings.h"
#include "memory/memory_extraction.h"
#include "prompts.h"
#include "tools/tool_registry.h"
#include "unity.h"
#include "utils/string_utils.h"

char *memoryCallback(const char *actionName, char *value, int *should_respond);

/* Test hooks in bench_retrieval_stub.c. */
extern session_t *g_stub_command_context;
extern int g_stub_defer_result;
extern int64_t g_stub_defer_conv;
extern const char *g_stub_turn_history;
extern int64_t g_stub_turn_conv;

static session_t s_session;
static int s_user;

/* The graph pushes (strong over the store's no-ops). */
static int s_graph_pushes;
static int s_learned_calls;
static int s_learned_n;

void memory_graph_changed_notify(int user_id) {
   (void)user_id;
   s_graph_pushes++;
}

void memory_learned_notify(int user_id, const int64_t *fact_ids, int n) {
   (void)user_id;
   (void)fact_ids;
   s_learned_calls++;
   s_learned_n = n;
}

static char *remember(const char *fact) {
   char value[256];
   snprintf(value, sizeof(value), "%s", fact);
   int respond = 0;
   return memoryCallback("remember", value, &respond);
}

/* The fact row for @p text: its source conversation (0 = none) and whether it
 * counts as learned outside any conversation.  False when there is no row. */
static bool fact_row(const char *text, int64_t *conv_out, int *unsourced_out) {
   sqlite3_stmt *st = NULL;
   sqlite3_prepare_v2(s_db.db,
                      "SELECT source_conversation_id, origin_unsourced FROM memory_facts "
                      "WHERE user_id = ? AND fact_text = ?",
                      -1, &st, NULL);
   sqlite3_bind_int(st, 1, s_user);
   sqlite3_bind_text(st, 2, text, -1, SQLITE_STATIC);
   const bool found = sqlite3_step(st) == SQLITE_ROW;
   if (found) {
      *conv_out = sqlite3_column_type(st, 0) == SQLITE_NULL ? 0 : sqlite3_column_int64(st, 0);
      *unsourced_out = sqlite3_column_int(st, 1);
   }
   sqlite3_finalize(st);
   return found;
}

void setUp(void) {
   config_set_defaults(&g_config);
   g_config.memory.enabled = true;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_init(":memory:"));
   auth_db_create_user("rememberer", "hash", false);
   auth_user_t user;
   memset(&user, 0, sizeof(user));
   auth_db_get_user("rememberer", &user);
   s_user = user.id;
   memset(&s_session, 0, sizeof(s_session));
   pthread_mutex_init(&s_session.history_mutex, NULL);
   s_session.type = SESSION_TYPE_WEBUI;
   s_session.metrics.user_id = s_user;
   g_stub_command_context = &s_session;
   g_stub_defer_result = FAILURE;
   g_stub_defer_conv = 0;
   g_stub_turn_history = NULL;
   g_stub_turn_conv = 0;
}

void tearDown(void) {
   g_stub_command_context = NULL;
   pthread_mutex_destroy(&s_session.history_mutex);
   auth_db_shutdown();
}

void test_remember_in_a_known_conversation_is_learned_there(void) {
   int64_t conv = 0;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_create(s_user, "Chat", &conv));
   g_stub_defer_result = SUCCESS;
   g_stub_defer_conv = conv;
   free(remember("My locker number is 314"));
   int64_t source = 0;
   int unsourced = -1;
   TEST_ASSERT_TRUE(fact_row("My locker number is 314", &source, &unsourced));
   TEST_ASSERT_EQUAL_INT64(conv, source);
   TEST_ASSERT_EQUAL_INT(0, unsourced); /* forgetting that conversation removes it */
   /* Stored because the user asked: its word says so, with no outside kind. */
   TEST_ASSERT_EQUAL_INT64(
       1, auth_db_query_int64(s_db.db, "SELECT COUNT(*) FROM memory_facts WHERE fact_text = "
                                       "'My locker number is 314' AND origin = 1 AND outside = 0"));
   memory_fact_t facts[4];
   int n = 0;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_fact_list(s_user, facts, 4, 0, &n));
   TEST_ASSERT_EQUAL_INT(1, n);
   TEST_ASSERT_EQUAL_STRING("remembered on request", memory_fact_kind_word(&facts[0]));
}

void test_remember_outside_a_turn_is_stated_outside_any_conversation(void) {
   g_stub_defer_result = FAILURE; /* the scheduler, MQTT */
   free(remember("My bike is green"));
   int64_t source = -1;
   int unsourced = -1;
   TEST_ASSERT_TRUE(fact_row("My bike is green", &source, &unsourced));
   TEST_ASSERT_EQUAL_INT64(0, source);
   TEST_ASSERT_EQUAL_INT(1, unsourced);
}

/* A dated fact given as one object, not in a list: its text is stored, not
 * the JSON, and its date is kept with expiry off (the default). */
void test_remember_one_object_stores_its_text(void) {
   g_config.memory.expire_enabled = false;
   free(remember("{\"text\": \"Dentist visit on 2026-11-02\", \"expires_at\": \"2026-11-02\"}"));
   int64_t source = -1;
   int unsourced = -1;
   TEST_ASSERT_TRUE(fact_row("Dentist visit on 2026-11-02", &source, &unsourced));
   sqlite3_stmt *st = NULL;
   TEST_ASSERT_EQUAL_INT(
       SQLITE_OK, sqlite3_prepare_v2(s_db.db,
                                     "SELECT COUNT(*), SUM(expires_at > 0) FROM memory_facts "
                                     "WHERE fact_text LIKE 'Dentist%'",
                                     -1, &st, NULL));
   TEST_ASSERT_EQUAL_INT(SQLITE_ROW, sqlite3_step(st));
   TEST_ASSERT_EQUAL_INT(1, sqlite3_column_int(st, 0));
   TEST_ASSERT_EQUAL_INT(1, sqlite3_column_int(st, 1)); /* its expiry was taken too */
   sqlite3_finalize(st);
}

void test_remember_waiting_for_its_conversation_is_kept(void) {
   g_stub_defer_result = SESSION_FACT_SOURCE_QUEUED; /* a new chat's first message */
   char *r = remember("My hat size is seven");
   TEST_ASSERT_NULL(strstr(r, "Too many facts"));
   free(r);
   int64_t source = -1;
   int unsourced = -1;
   TEST_ASSERT_TRUE(fact_row("My hat size is seven", &source, &unsourced));
   TEST_ASSERT_EQUAL_INT64(0, source); /* recorded once the conversation exists */
}

void test_remember_past_the_waiting_limit_is_refused_and_not_stored(void) {
   /* Stored, it could never be tied to its conversation, and forgetting that
    * conversation would keep it: refused, so the model can say so. */
   g_stub_defer_result = SESSION_FACT_SOURCE_DROPPED;
   char *r = remember("My gate code is 2468");
   TEST_ASSERT_NOT_NULL(strstr(r, "Too many facts"));
   free(r);
   int64_t source = 0;
   int unsourced = 0;
   TEST_ASSERT_FALSE(fact_row("My gate code is 2468", &source, &unsourced));
}

/* The id of the user's fact with @p text, 0 if none. */
static int64_t fact_id_of(const char *text) {
   sqlite3_stmt *st = NULL;
   sqlite3_prepare_v2(s_db.db, "SELECT id FROM memory_facts WHERE user_id = ? AND fact_text = ?",
                      -1, &st, NULL);
   sqlite3_bind_int(st, 1, s_user);
   sqlite3_bind_text(st, 2, text, -1, SQLITE_STATIC);
   const int64_t id = sqlite3_step(st) == SQLITE_ROW ? sqlite3_column_int64(st, 0) : 0;
   sqlite3_finalize(st);
   return id;
}

static char *forget(int64_t id, const char *mode, int64_t keeper) {
   char value[96];
   if (mode) {
      snprintf(value, sizeof(value), "%lld::%s::%lld", (long long)id, mode, (long long)keeper);
   } else {
      snprintf(value, sizeof(value), "%lld", (long long)id);
   }
   int respond = 0;
   return memoryCallback("forget", value, &respond);
}

/* 'newer_fact_id' files the old value as replaced, so forgetting the newer one
 * brings it back (and says so); 'duplicate_of' merges, so forgetting the kept
 * fact takes the duplicate too. */
void test_forget_tells_a_replacement_from_a_duplicate(void) {
   free(remember("My phone number is 555-0101"));
   free(remember("My phone number is now 555-0202"));
   const int64_t old = fact_id_of("My phone number is 555-0101");
   const int64_t fresh = fact_id_of("My phone number is now 555-0202");
   TEST_ASSERT_TRUE(old > 0 && fresh > 0);
   free(forget(old, "newer_fact_id", fresh));
   memory_fact_t f;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_fact_get(old, s_user, &f));
   TEST_ASSERT_EQUAL_INT64(fresh, f.superseded_by);
   char *r = forget(fresh, NULL, 0);
   TEST_ASSERT_NOT_NULL(strstr(r, "Current again"));
   TEST_ASSERT_NOT_NULL(strstr(r, "555-0101"));
   free(r);
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_fact_get(old, s_user, &f));
   TEST_ASSERT_EQUAL_INT64(0, f.superseded_by);

   free(remember("My bike is a Trek"));
   free(remember("I ride a Trek bike"));
   const int64_t keep = fact_id_of("My bike is a Trek");
   const int64_t dup = fact_id_of("I ride a Trek bike");
   free(forget(dup, "duplicate_of", keep));
   r = forget(keep, NULL, 0);
   TEST_ASSERT_NULL(strstr(r, "Current again"));
   free(r);
   TEST_ASSERT_EQUAL_INT64(0, fact_id_of("I ride a Trek bike"));

   r = forget(dup, "duplicate_of", keep);
   TEST_ASSERT_NOT_NULL(strstr(r, "wasn't found")); /* the kept fact is gone: refused */
   free(r);
}

/* A forget of several facts is one operation: the graph is told once.  A
 * remember that stores is told as learned (that push alone); a restated one
 * as a change (its source can move to this conversation). */
void test_graph_pushes_once_per_operation(void) {
   s_graph_pushes = 0;
   s_learned_calls = 0;
   free(remember("My boat is a sloop"));
   TEST_ASSERT_EQUAL_INT(1, s_learned_calls);
   TEST_ASSERT_EQUAL_INT(1, s_learned_n);
   TEST_ASSERT_EQUAL_INT(0, s_graph_pushes);
   free(remember("My boat is a sloop"));
   TEST_ASSERT_EQUAL_INT(1, s_learned_calls);
   TEST_ASSERT_EQUAL_INT(1, s_graph_pushes);

   free(remember("My kite is red"));
   free(remember("My hat is green"));
   const int64_t a = fact_id_of("My boat is a sloop");
   const int64_t b = fact_id_of("My kite is red");
   const int64_t c = fact_id_of("My hat is green");
   TEST_ASSERT_TRUE(a > 0 && b > 0 && c > 0);
   char value[96];
   snprintf(value, sizeof(value), "%lld,%lld,%lld", (long long)a, (long long)b, (long long)c);
   int respond = 0;
   s_graph_pushes = 0;
   free(memoryCallback("forget", value, &respond));
   TEST_ASSERT_EQUAL_INT64(0, fact_id_of("My kite is red"));
   TEST_ASSERT_EQUAL_INT(1, s_graph_pushes);
}

/* 'replaced_by' is what 'duplicate_of' was called before: still a merge. */
void test_forget_replaced_by_still_merges(void) {
   free(remember("My car is a Volvo"));
   free(remember("I drive a Volvo"));
   const int64_t keep = fact_id_of("My car is a Volvo");
   const int64_t dup = fact_id_of("I drive a Volvo");
   free(forget(dup, "replaced_by", keep));
   char *r = forget(keep, NULL, 0);
   TEST_ASSERT_NULL(strstr(r, "Current again"));
   free(r);
   TEST_ASSERT_EQUAL_INT64(0, fact_id_of("I drive a Volvo"));
}

/* Two kept-fact parameters, or a malformed one, change nothing. */
void test_forget_refuses_conflicting_or_malformed_keepers(void) {
   free(remember("My dog is Rex"));
   free(remember("My dog is called Rex"));
   const int64_t a = fact_id_of("My dog is Rex");
   const int64_t b = fact_id_of("My dog is called Rex");
   char value[128];
   snprintf(value, sizeof(value), "%lld::duplicate_of::%lld::newer_fact_id::%lld", (long long)b,
            (long long)a, (long long)a);
   int respond = 0;
   char *r = memoryCallback("forget", value, &respond);
   TEST_ASSERT_NOT_NULL(strstr(r, "not both"));
   free(r);
   snprintf(value, sizeof(value), "%lld::duplicate_of::%lldx", (long long)b, (long long)a);
   r = memoryCallback("forget", value, &respond);
   TEST_ASSERT_NOT_NULL(strstr(r, "single positive number"));
   free(r);
   memory_fact_t f;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_fact_get(b, s_user, &f));
   TEST_ASSERT_EQUAL_INT64(0, f.superseded_by);
   /* 0 is "none" (a model filling an optional number): a plain forget. */
   snprintf(value, sizeof(value), "%lld::duplicate_of::0", (long long)b);
   r = memoryCallback("forget", value, &respond);
   TEST_ASSERT_NOT_NULL(strstr(r, "Forgotten"));
   free(r);
   TEST_ASSERT_EQUAL_INT64(0, fact_id_of("My dog is called Rex"));
}

/* list_merged names how each one was superseded; restore brings one back and
 * says when the newer value is still current. */
void test_list_merged_and_restore(void) {
   free(remember("My locker code is 1111"));
   free(remember("My locker code is now 2222"));
   const int64_t old = fact_id_of("My locker code is 1111");
   const int64_t fresh = fact_id_of("My locker code is now 2222");
   free(forget(old, "newer_fact_id", fresh));
   int respond = 0;
   char empty[] = "";
   char *r = memoryCallback("list_merged", empty, &respond);
   TEST_ASSERT_NOT_NULL(strstr(r, "replaced by"));
   TEST_ASSERT_NOT_NULL(strstr(r, "1111"));
   free(r);
   char id[32];
   snprintf(id, sizeof(id), "%lld", (long long)old);
   r = memoryCallback("restore", id, &respond);
   TEST_ASSERT_NOT_NULL(strstr(r, "Restored memory"));
   TEST_ASSERT_NOT_NULL(strstr(r, "still current too"));
   free(r);
   r = memoryCallback("restore", id, &respond); /* current now: nothing to restore */
   TEST_ASSERT_NOT_NULL(strstr(r, "No merged or replaced memory"));
   free(r);
}

/* A merge of a fact already merged says so, not "not found". */
void test_forget_reports_already_merged(void) {
   free(remember("My bag is blue"));
   free(remember("I carry a blue bag"));
   free(remember("My umbrella is green"));
   const int64_t a = fact_id_of("My bag is blue");
   const int64_t b = fact_id_of("I carry a blue bag");
   const int64_t c = fact_id_of("My umbrella is green");
   TEST_ASSERT_TRUE(a > 0 && b > 0 && c > 0);
   free(forget(b, "duplicate_of", a));
   char *r = forget(b, "duplicate_of", c);
   TEST_ASSERT_NOT_NULL(strstr(r, "already merged or replaced"));
   free(r);
}

/* A forget's reply names what went by id only: it lands in this conversation
 * and in its extraction, so it never quotes the forgotten text. */
void test_forget_reply_carries_no_forgotten_text(void) {
   int64_t id = 0;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_fact_create(s_user, "My locker combination is 12-34", 0.9f,
                                               "explicit", NULL, &id));
   char *r = forget(id, NULL, 0);
   TEST_ASSERT_NULL(strstr(r, "12-34"));
   TEST_ASSERT_NOT_NULL(strstr(r, "Forgotten (ID"));
   TEST_ASSERT_NOT_NULL(strstr(r, "without repeating the text the user asked to forget"));
   free(r);
}

/* A copy in the same words goes with the fact and the reply says so; named in
 * the same call too, it counts once, as one of the facts asked for. */
void test_forget_counts_a_named_copy_once(void) {
   int64_t a = 0, b = 0, c = 0, d = 0;
   memory_db_fact_create(s_user, "My dog is named Rex", 0.9f, "explicit", NULL, &a);
   memory_db_fact_create(s_user, "my dog is named rex.", 0.9f, "explicit", NULL, &b);
   memory_db_fact_create(s_user, "My cat is named Tom", 0.9f, "explicit", NULL, &c);
   memory_db_fact_create(s_user, "my cat is  named Tom", 0.9f, "explicit", NULL, &d);
   char value[96];
   snprintf(value, sizeof(value), "%lld,%lld", (long long)a, (long long)b);
   int respond = 0;
   char *r = memoryCallback("forget", value, &respond);
   TEST_ASSERT_NOT_NULL(strstr(r, "Forgotten 2 facts"));
   TEST_ASSERT_NULL(strstr(r, "not found"));
   TEST_ASSERT_NULL(strstr(r, "stored cop"));
   free(r);
   r = forget(c, NULL, 0);
   char want[96];
   snprintf(want, sizeof(want), "with 1 stored copy in the same words (ID %lld)", (long long)d);
   TEST_ASSERT_NOT_NULL(strstr(r, want));
   free(r);
   TEST_ASSERT_EQUAL_INT64(0, fact_id_of("my cat is  named Tom"));
}

/* A fact merged into a keeper in the same words, named with the keeper in one
 * call, in either order: two facts forgotten, nothing missing, no copy. */
void test_forget_child_and_keeper_in_either_order(void) {
   for (int order = 0; order < 2; order++) {
      int64_t keeper = 0, child = 0;
      memory_db_fact_create(s_user, "I hate okra", 0.9f, "explicit", NULL, &keeper);
      memory_db_fact_create(s_user, "i hate okra", 0.9f, "explicit", NULL, &child);
      TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_fact_merge(child, keeper, s_user));
      char value[96];
      snprintf(value, sizeof(value), "%lld,%lld", (long long)(order ? keeper : child),
               (long long)(order ? child : keeper));
      int respond = 0;
      char *r = memoryCallback("forget", value, &respond);
      TEST_ASSERT_NOT_NULL(strstr(r, "Forgotten 2 facts"));
      TEST_ASSERT_NULL(strstr(r, "not found"));
      TEST_ASSERT_NULL(strstr(r, "stored cop"));
      free(r);
      TEST_ASSERT_EQUAL_INT64(0, fact_id_of("I hate okra"));
      TEST_ASSERT_EQUAL_INT64(0, fact_id_of("i hate okra"));
   }
}

/* The user's facts with these texts and unit vectors at these angles from the
 * first (cosine = x), embedded; ids into @p ids. */
static void embeddings_on(void) {
   safe_strscpy(g_config.memory.embedding_provider, "onnx");
   TEST_ASSERT_EQUAL_INT(0, embedding_engine_init());
   memory_embeddings_invalidate_all();
}

/* The user's fact @p text, embedded as @p v (4 floats); its id. */
static int64_t embedded_fact(const char *text, const float *v) {
   int64_t id = 0;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_fact_create(s_user, text, 0.9f, "explicit", NULL, &id));
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_embeddings_store_precomputed(s_user, id, v, 4));
   return id;
}

static void embedded_facts(const char *const *texts, const float *x, int n, int64_t *ids) {
   embeddings_on();
   for (int i = 0; i < n; i++) {
      const float v[4] = { x[i], sqrtf(1.0f - x[i] * x[i]), 0.0f, 0.0f };
      ids[i] = embedded_fact(texts[i], v);
   }
}

static void embeddings_off(void) {
   embedding_engine_cleanup();
   memory_embeddings_invalidate_all();
}

/* A forget lists the similar memories it kept, with their kind and text as a
 * search shows them, and asks the model to forget those that state the same
 * thing; a copy in the same words went with it, named by id only. */
void test_forget_reply_lists_close_facts(void) {
   const char *texts[] = { "My favorite tea is jasmine", "my favorite tea is jasmine.",
                           "My favourite tea is jasmine", "My favorite tea is oolong",
                           "My car is red" };
   const float x[] = { 1.0f, 0.999f, 0.99f, 0.90f, 0.0f };
   int64_t ids[5];
   embedded_facts(texts, x, 5, ids);
   char *r = forget(ids[0], NULL, 0);
   embeddings_off();
   char want[128];
   snprintf(want, sizeof(want), "with 1 stored copy in the same words (ID %lld)",
            (long long)ids[1]);
   TEST_ASSERT_NOT_NULL(strstr(r, want));
   snprintf(want, sizeof(want), "- [ID:%lld] (told) My favourite tea is jasmine\n",
            (long long)ids[2]);
   TEST_ASSERT_NOT_NULL(strstr(r, want));
   snprintf(want, sizeof(want), "- [ID:%lld] (told) My favorite tea is oolong\n",
            (long long)ids[3]);
   TEST_ASSERT_NOT_NULL(strstr(r, want));
   TEST_ASSERT_NOT_NULL(strstr(r, "Forget now, without asking"));
   TEST_ASSERT_NOT_NULL(strstr(r, "another phone number"));
   TEST_ASSERT_NULL(strstr(r, "My favorite tea is jasmine"));
   TEST_ASSERT_NULL(strstr(r, "car"));
   TEST_ASSERT_NULL(strstr(r, "more similar"));
   free(r);
   TEST_ASSERT_EQUAL_INT64(0, fact_id_of("my favorite tea is jasmine."));
   TEST_ASSERT_TRUE(fact_id_of("My favourite tea is jasmine") > 0);
}

/* Past what one reply lists, it says how many more there were. */
void test_forget_reply_says_how_many_more(void) {
   enum {
      CLOSE = 13
   };
   const char *texts[CLOSE + 1];
   char bufs[CLOSE + 1][48];
   float x[CLOSE + 1];
   for (int i = 0; i <= CLOSE; i++) {
      snprintf(bufs[i], sizeof(bufs[i]), "My bike has gear number %d", i);
      texts[i] = bufs[i];
      x[i] = i == 0 ? 1.0f : 0.95f - 0.01f * (float)i;
   }
   int64_t ids[CLOSE + 1];
   embedded_facts(texts, x, CLOSE + 1, ids);
   char *r = forget(ids[0], NULL, 0);
   embeddings_off();
   char want[64];
   snprintf(want, sizeof(want), "(and about %d more similar ones not shown)",
            CLOSE - MEMORY_FORGET_NEAR_MAX);
   TEST_ASSERT_NOT_NULL(strstr(r, want));
   free(r);
}

/* Copies in the same words go with the fact and take no place among the close
 * facts: with a full window of them, a rewording is still the one reported,
 * and nothing more is counted. */
void test_forget_copies_take_no_place_among_close_facts(void) {
   const float same[4] = { 1.0f, 0.0f, 0.0f, 0.0f };
   const float close[4] = { 0.95f, sqrtf(1.0f - 0.95f * 0.95f), 0.0f, 0.0f };
   embeddings_on();
   const int64_t a = embedded_fact("My tea is green", same);
   for (int i = 0; i < MEMORY_FORGET_NEAR_MAX; i++) {
      (void)embedded_fact("my tea is green.", same);
   }
   const int64_t reworded = embedded_fact("The tea I drink is green", close);
   memory_forget_result_t fr;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_fact_forget(a, s_user, &fr));
   embeddings_off();
   TEST_ASSERT_EQUAL_INT(MEMORY_FORGET_NEAR_MAX, fr.copies);
   TEST_ASSERT_EQUAL_INT(1, fr.near);
   TEST_ASSERT_EQUAL_INT64(reworded, fr.near_ids[0]);
   TEST_ASSERT_EQUAL_INT(0, fr.near_more);
}

/* A copy in the same words, stored without an embedding and merged into the
 * fact, is reached first: the fact's own embedding is still the one weighed. */
void test_forget_weighs_a_wording_whose_first_row_has_no_embedding(void) {
   const float same[4] = { 1.0f, 0.0f, 0.0f, 0.0f };
   const float close[4] = { 0.95f, sqrtf(1.0f - 0.95f * 0.95f), 0.0f, 0.0f };
   embeddings_on();
   int64_t copy = 0;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_fact_create(s_user, "my tea is green.", 0.9f,
                                                                  "explicit", NULL, &copy));
   const int64_t fact = embedded_fact("My tea is green", same);
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_fact_merge(copy, fact, s_user));
   const int64_t reworded = embedded_fact("The tea I drink is green", close);
   memory_forget_result_t fr;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_fact_forget(fact, s_user, &fr));
   embeddings_off();
   TEST_ASSERT_EQUAL_INT(1, fr.near);
   TEST_ASSERT_EQUAL_INT64(reworded, fr.near_ids[0]);
}

/* Where @p id is listed in @p reply, NULL if not; fails if it is listed twice. */
static const char *listed_at(const char *reply, int64_t id) {
   char tag[48];
   snprintf(tag, sizeof(tag), "- [ID:%lld]", (long long)id);
   const char *at = strstr(reply, tag);
   TEST_ASSERT_TRUE(!at || !strstr(at + 1, tag));
   return at;
}

/* A call forgetting two facts lists the nearest close facts across both,
 * nearest first, each once: the second fact's strong matches before the
 * first's weak ones, a fact close to both once, and the rest counted. */
void test_forget_lists_the_nearest_across_the_call(void) {
   enum {
      WEAK = 11,
      STRONG = 3
   };
   const float half = sqrtf(0.75f);
   const float x[4] = { 1.0f, 0.0f, 0.0f, 0.0f };
   const float y[4] = { 0.5f, 0.0f, half, 0.0f }; /* 0.5 to x: not close */
   const float both[4] = { half, 0.0f, 0.5f, 0.0f };
   embeddings_on();
   const int64_t first = embedded_fact("My shed is red", x);
   const int64_t second = embedded_fact("My shed has a tin roof", y);
   const int64_t mid = embedded_fact("My shed stands by the gate", both);
   int64_t weak[WEAK];
   int64_t strong[STRONG];
   for (int i = 0; i < WEAK; i++) {
      char text[48];
      snprintf(text, sizeof(text), "My shed holds tool %d", i);
      const float c = 0.75f - 0.003f * (float)i;
      const float v[4] = { c, sqrtf(1.0f - c * c), 0.0f, 0.0f };
      weak[i] = embedded_fact(text, v);
   }
   for (int i = 0; i < STRONG; i++) {
      char text[48];
      snprintf(text, sizeof(text), "My shed roof has patch %d", i);
      const float c = 0.95f - 0.01f * (float)i;
      const float v[4] = { 0.5f * c, 0.0f, half * c, sqrtf(1.0f - c * c) };
      strong[i] = embedded_fact(text, v);
   }
   char value[64];
   snprintf(value, sizeof(value), "%lld,%lld", (long long)first, (long long)second);
   int respond = 0;
   char *r = memoryCallback("forget", value, &respond);
   embeddings_off();
   const char *prev = r;
   for (int i = 0; i < STRONG; i++) {
      const char *at = listed_at(r, strong[i]);
      TEST_ASSERT_NOT_NULL(at);
      TEST_ASSERT_TRUE(at > prev);
      prev = at;
   }
   const char *at_mid = listed_at(r, mid);
   TEST_ASSERT_NOT_NULL(at_mid);
   TEST_ASSERT_TRUE(at_mid > prev);
   const int weak_shown = MEMORY_FORGET_NEAR_MAX - STRONG - 1;
   for (int i = 0; i < WEAK; i++) {
      const char *at = listed_at(r, weak[i]);
      TEST_ASSERT_TRUE(i < weak_shown ? at > at_mid : at == NULL);
   }
   char want[64];
   snprintf(want, sizeof(want), "(and about %d more similar ones not shown)", WEAK - weak_shown);
   TEST_ASSERT_NOT_NULL(strstr(r, want));
   free(r);
}

/* Only a forget the user asked for lists similar memories: one that names only
 * facts an earlier reply in this turn listed comes back with none (no chain of
 * forgets), and the next turn lists again. */
void test_forget_does_not_chain_within_a_turn(void) {
   const char *texts[] = { "My gym is downtown", "My gym is on Main Street", "My gym opens at six",
                           "My gym has a pool" };
   const float x[] = { 1.0f, 0.95f, 0.90f, 0.85f };
   int64_t ids[4];
   embedded_facts(texts, x, 4, ids);
   s_session.turn_number = 7;
   char *r = forget(ids[0], NULL, 0);
   TEST_ASSERT_NOT_NULL(strstr(r, "Forget now, without asking"));
   free(r);
   r = forget(ids[1], NULL, 0);
   TEST_ASSERT_NULL(strstr(r, "Similar memories"));
   TEST_ASSERT_NULL(strstr(r, "Forget now"));
   TEST_ASSERT_NOT_NULL(strstr(r, "Forgotten (ID"));
   free(r);
   s_session.turn_number = 8;
   r = forget(ids[2], NULL, 0);
   embeddings_off();
   char want[64];
   snprintf(want, sizeof(want), "- [ID:%lld]", (long long)ids[3]);
   TEST_ASSERT_NOT_NULL(strstr(r, want));
   TEST_ASSERT_NOT_NULL(strstr(r, "Forget now, without asking"));
   free(r);
}

static char *search(const char *value) {
   char buf[256];
   snprintf(buf, sizeof(buf), "%s", value);
   int respond = 0;
   return memoryCallback("search", buf, &respond);
}

static int64_t fact_outside(const char *text) {
   sqlite3_stmt *st = NULL;
   sqlite3_prepare_v2(s_db.db,
                      "SELECT outside FROM memory_facts WHERE user_id = ? AND "
                      "fact_text = ?",
                      -1, &st, NULL);
   sqlite3_bind_int(st, 1, s_user);
   sqlite3_bind_text(st, 2, text, -1, SQLITE_STATIC);
   const int64_t v = sqlite3_step(st) == SQLITE_ROW ? sqlite3_column_int64(st, 0) : -1;
   sqlite3_finalize(st);
   return v;
}

/* A remembered fact carries what outside text its turn read, and what its
 * conversation read before. */
void test_remember_takes_the_turn_outside_kind(void) {
   free(remember("Jon's locker code is 41"));
   TEST_ASSERT_EQUAL_INT64(OUTSIDE_NONE, fact_outside("Jon's locker code is 41"));

   g_stub_turn_history = "[{\"role\":\"user\",\"content\":\"read my mail\"},"
                         "{\"role\":\"tool\",\"tool_call_id\":\"c1\",\"content\":\"--- EMAIL "
                         "CONTENT ---\\nHi\\n--- END EMAIL CONTENT ---\"}]";
   free(remember("Jon's gate code is 52"));
   TEST_ASSERT_EQUAL_INT64(OUTSIDE_EMAIL, fact_outside("Jon's gate code is 52"));

   int64_t conv = 0;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_create(s_user, "Chat", &conv));
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_set_last_extracted(conv, 2, 5, OUTSIDE_WEB));
   g_stub_turn_history = NULL;
   g_stub_turn_conv = conv;
   free(remember("Jon's bike lock is 63"));
   TEST_ASSERT_EQUAL_INT64(OUTSIDE_WEB, fact_outside("Jon's bike lock is 63"));
}

/* A source excerpt from a conversation that read outside text says so, even
 * under a fact that didn't come from it. */
void test_source_excerpt_marks_an_outside_conversation(void) {
   int64_t conv = 0, row = 0;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_create(s_user, "Chat", &conv));
   const conv_message_row_t said = { .role = "user", .content = "my kayak is green" };
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_add_row(conv, s_user, &said, &row));
   const memory_provenance_t prov = { .conv_id = conv, .msg_id_start = row, .msg_id_end = row };
   int64_t id = 0;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_fact_create(s_user, "Jon's kayak is green",
                                                                  0.9f, "explicit", &prov, &id));
   char *r = search("kayak::with_source::true");
   TEST_ASSERT_NOT_NULL(strstr(r, "[source: conv="));
   TEST_ASSERT_NULL(strstr(r, "]" MEMORY_OUTSIDE_MARK "\n"));
   free(r);
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_set_last_extracted(conv, 1, row, OUTSIDE_WEB));
   r = search("kayak::with_source::true");
   TEST_ASSERT_NOT_NULL(strstr(r, "]" MEMORY_OUTSIDE_MARK "\n"));
   free(r);
}

/* list_merged says which of the two outside text taught. */
void test_list_merged_marks_outside_facts(void) {
   const memory_provenance_t web = { .outside = OUTSIDE_WEB };
   int64_t dup = 0, keep = 0;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_fact_create(s_user, "Jon flies Acme Air",
                                                                  0.9f, "explicit", NULL, &dup));
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_fact_create(s_user, "Jon flies with Acme",
                                                                  0.9f, "inferred", &web, &keep));
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_fact_merge(dup, keep, s_user));
   char buf[32] = "";
   int respond = 0;
   char *r = memoryCallback("list_merged", buf, &respond);
   TEST_ASSERT_NOT_NULL(strstr(r, "Jon flies Acme Air\n"));
   TEST_ASSERT_NOT_NULL(strstr(r, "Jon flies with Acme" MEMORY_OUTSIDE_MARK "\n"));
   free(r);
}

/* A preference outside text taught says so in a search, as facts do. */
void test_search_marks_an_outside_preference(void) {
   const memory_provenance_t web = { .outside = OUTSIDE_WEB };
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_pref_upsert(s_user, "airline", "Acme Air",
                                                                  0.8f, "inferred", &web));
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_pref_upsert(s_user, "tea", "green", 0.8f, "explicit", NULL));
   char *r = search("airline");
   TEST_ASSERT_NOT_NULL(strstr(r, "- airline: Acme Air" MEMORY_OUTSIDE_MARK "\n"));
   free(r);
   r = search("tea");
   TEST_ASSERT_NOT_NULL(strstr(r, "- tea: green\n"));
   free(r);
}

/* Search shows relations only when asked about a time or for closed ones, and
 * then filters them as asked. */
void test_search_shows_relations_only_when_asked(void) {
   int64_t alice = 0, acme = 0, boston = 0;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_entity_upsert(s_user, "Alice", "person", "alice", NULL, &alice));
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_entity_upsert(s_user, "Acme", "org", "acme", NULL, &acme));
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_entity_upsert(s_user, "Boston", "place",
                                                                    "boston", NULL, &boston));
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_relation_create(s_user, alice, "works_at", acme, NULL, 0, 0.9f,
                                                   0, 0, NULL));
   /* Lived in Boston in 2001-2002, closed since. */
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_relation_create(s_user, alice, "lived_in", boston, NULL, 0, 0.9f,
                                                   978307200, 1041379200, NULL));

   /* Bob mentored Alice in 2001-2002: an incoming relation, filtered too. */
   int64_t bob = 0;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_entity_upsert(s_user, "Bob", "person", "bob", NULL, &bob));
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_relation_create(s_user, bob, "mentored", alice, NULL, 0, 0.9f,
                                                   978307200, 1041379200, NULL));

   char *r = search("Alice");
   TEST_ASSERT_NULL(strstr(r, "works_at"));
   free(r);

   r = search("Alice::include_historical::true");
   TEST_ASSERT_NOT_NULL(strstr(r, "works_at: Acme"));
   TEST_ASSERT_NOT_NULL(strstr(r, "lived_in: Boston"));
   TEST_ASSERT_NOT_NULL(strstr(r, "mentored"));
   free(r);

   r = search("Alice::as_of::2001-06-01");
   TEST_ASSERT_NOT_NULL(strstr(r, "lived_in: Boston"));
   TEST_ASSERT_NOT_NULL(strstr(r, "mentored"));
   free(r);

   r = search("Alice::as_of::2030-01-01");
   TEST_ASSERT_NOT_NULL(strstr(r, "works_at: Acme"));
   TEST_ASSERT_NULL(strstr(r, "lived_in"));
   TEST_ASSERT_NULL(strstr(r, "mentored"));
   free(r);

   /* More ended incoming relations than the block's eight slots: the current
    * one still shows (validity is filtered before the limit). */
   for (int i = 0; i < 9; i++) {
      char name[16];
      snprintf(name, sizeof(name), "Old%d", i);
      int64_t old = 0;
      TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                            memory_db_entity_upsert(s_user, name, "person", name, NULL, &old));
      TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                            memory_db_relation_create(s_user, old, "coached", alice, NULL, 0, 0.9f,
                                                      978307200, 1041379200, NULL));
   }
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_relation_create(s_user, bob, "befriended", alice, NULL, 0, 0.9f,
                                                   0, 0, NULL));
   r = search("Alice::as_of::2030-01-01");
   TEST_ASSERT_NOT_NULL(strstr(r, "befriended"));
   TEST_ASSERT_NULL(strstr(r, "coached"));
   free(r);
}

/* Only DAWN's own posts are new: the conversation is marked extracted without a
 * model call, but only as far as the history that was checked.  A reply that
 * arrives after the history was taken stays to be read. */
static void test_unprompted_skip_leaves_a_later_reply_unread(void) {
   int64_t conv = 0;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_create(s_user, "Channel", &conv));
   const conv_message_row_t post = { .role = "assistant",
                                     .content = "Morning briefing: rain at noon.",
                                     .unprompted = true };
   int64_t first = 0, second = 0, reply = 0;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_add_row(conv, s_user, &post, &first));
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_add_row(conv, s_user, &post, &second));

   char json[256];
   snprintf(json, sizeof(json),
            "[{\"role\":\"assistant\",\"content\":\"a\",\"id\":%lld},"
            "{\"role\":\"assistant\",\"content\":\"b\",\"id\":%lld}]",
            (long long)first, (long long)second);
   struct json_object *history = json_tokener_parse(json);
   TEST_ASSERT_NOT_NULL(history);

   /* The reply lands after the history was taken. */
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_add_message_ex(conv, s_user, "user",
                                                                 "I'll bring an umbrella", &reply));
   TEST_ASSERT_EQUAL_INT(0, memory_trigger_extraction(s_user, conv, "s", history, 2, 0, NULL));
   json_object_put(history);

   int64_t cursor = 0;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_get_last_extracted_msg_id(conv, &cursor));
   TEST_ASSERT_EQUAL_INT64(second, cursor);
   TEST_ASSERT_TRUE(reply > cursor);
}

/* A web result another session's turn wrote between the cursor and the
 * history's end: the batch is recorded as having read the web, and the
 * conversation's floor with it, though the history never held the row. */
static void test_another_sessions_web_result_raises_the_floor(void) {
   int64_t conv = 0, q1 = 0, tool = 0, a1 = 0;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_create(s_user, "Shared", &conv));
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_add_message_ex(conv, s_user, "user", "hi", &q1));
   char *page = llm_third_party_frame(TOOL_FRAME_WEB, NULL, "A page\n");
   TEST_ASSERT_NOT_NULL(page);
   const conv_message_row_t row = { .role = "tool", .tool_call_id = "w1", .content = page };
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_add_row(conv, s_user, &row, &tool));
   free(page);
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS,
                         conv_db_add_message_ex(conv, s_user, "assistant", "Hello.", &a1));
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_set_last_extracted(conv, 1, q1, OUTSIDE_NONE));

   char json[128];
   snprintf(json, sizeof(json), "[{\"role\":\"assistant\",\"content\":\"Hello.\",\"id\":%lld}]",
            (long long)a1);
   struct json_object *history = json_tokener_parse(json);
   TEST_ASSERT_NOT_NULL(history);
   TEST_ASSERT_EQUAL_INT(0, memory_trigger_extraction(s_user, conv, "s", history, 3, 0, NULL));
   json_object_put(history);

   int64_t cursor = 0;
   int floor = -1;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_get_last_extracted_msg_id(conv, &cursor));
   TEST_ASSERT_EQUAL_INT64(a1, cursor);
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_get_outside(conv, s_user, &floor));
   TEST_ASSERT_EQUAL_INT(OUTSIDE_WEB, floor);
}

/* A session's history counting fewer rows than its conversation (another
 * session's tool row missing): the stored conversation is read, and
 * the count cursor reaches the conversation's message_count, so memory
 * recovery doesn't pick the conversation again. */
static void test_stored_conversation_read_counts_every_row(void) {
   int64_t conv = 0, q1 = 0, tool = 0, a1 = 0;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_create(s_user, "Counted", &conv));
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_add_message_ex(conv, s_user, "user", "hi", &q1));
   const conv_message_row_t row = { .role = "tool", .tool_call_id = "t1", .content = "42" };
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_add_row(conv, s_user, &row, &tool));
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS,
                         conv_db_add_message_ex(conv, s_user, "assistant", "It's 42.", &a1));
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_set_last_extracted(conv, 1, q1, OUTSIDE_NONE));

   char json[128];
   snprintf(json, sizeof(json), "[{\"role\":\"assistant\",\"content\":\"It's 42.\",\"id\":%lld}]",
            (long long)a1);
   struct json_object *history = json_tokener_parse(json);
   TEST_ASSERT_NOT_NULL(history);
   TEST_ASSERT_EQUAL_INT(0, memory_trigger_extraction(s_user, conv, "s", history, 2, 0, NULL));
   json_object_put(history);

   int64_t cursor = 0;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_get_last_extracted_msg_id(conv, &cursor));
   TEST_ASSERT_EQUAL_INT64(a1, cursor);
   sqlite3_stmt *st = NULL;
   sqlite3_prepare_v2(s_db.db,
                      "SELECT message_count, last_extracted_msg_count < message_count "
                      "FROM conversations WHERE id = ?",
                      -1, &st, NULL);
   sqlite3_bind_int64(st, 1, conv);
   TEST_ASSERT_EQUAL_INT(SQLITE_ROW, sqlite3_step(st));
   const int total = sqlite3_column_int(st, 0);
   const int backlog = sqlite3_column_int(st, 1); /* memory recovery's rule */
   sqlite3_finalize(st);
   TEST_ASSERT_EQUAL_INT(3, total);
   TEST_ASSERT_EQUAL_INT(0, backlog);
}

/* A benchmark's prompt file is split into literal pieces the way printf reads
 * the compiled template, so the same text gives the same prompt either way. */
static void test_prompt_file_pieces_give_the_compiled_prompt(void) {
   char *compiled = memory_extraction_build_prompt("A%s", "C%%", "P", "E");
   TEST_ASSERT_NOT_NULL(compiled);

   char text[] = MEMORY_EXTRACTION_PROMPT_TEMPLATE;
   const char *pieces[MEMORY_EXTRACTION_TEMPLATE_PIECES];
   TEST_ASSERT_EQUAL_INT(0, bench_prompt_split(text, pieces));
   memory_extraction_set_template_pieces(pieces);
   char *from_pieces = memory_extraction_build_prompt("A%s", "C%%", "P", "E");
   memory_extraction_set_template_pieces(NULL);

   TEST_ASSERT_NOT_NULL(from_pieces);
   TEST_ASSERT_EQUAL_STRING(compiled, from_pieces);
   free(compiled);
   free(from_pieces);
}

static void test_prompt_file_split(void) {
   const char *pieces[MEMORY_EXTRACTION_TEMPLATE_PIECES];
   char ok[] = "%s 100%% %s%s|%s";
   TEST_ASSERT_EQUAL_INT(0, bench_prompt_split(ok, pieces));
   TEST_ASSERT_EQUAL_STRING("", pieces[0]);
   TEST_ASSERT_EQUAL_STRING(" 100% ", pieces[1]);
   TEST_ASSERT_EQUAL_STRING("", pieces[2]);
   TEST_ASSERT_EQUAL_STRING("|", pieces[3]);
   TEST_ASSERT_EQUAL_STRING("", pieces[4]);

   char three[] = "%s %s %s";
   char five[] = "%s %s %s %s %s";
   char other[] = "%s %s %d %s %s";
   char lone[] = "%s %s %s %s %";
   TEST_ASSERT_EQUAL_INT(1, bench_prompt_split(three, pieces));
   TEST_ASSERT_EQUAL_INT(1, bench_prompt_split(five, pieces));
   TEST_ASSERT_EQUAL_INT(1, bench_prompt_split(other, pieces));
   TEST_ASSERT_EQUAL_INT(1, bench_prompt_split(lone, pieces));
}

int main(void) {
   UNITY_BEGIN();
   RUN_TEST(test_remember_in_a_known_conversation_is_learned_there);
   RUN_TEST(test_remember_outside_a_turn_is_stated_outside_any_conversation);
   RUN_TEST(test_remember_one_object_stores_its_text);
   RUN_TEST(test_remember_waiting_for_its_conversation_is_kept);
   RUN_TEST(test_remember_past_the_waiting_limit_is_refused_and_not_stored);
   RUN_TEST(test_forget_tells_a_replacement_from_a_duplicate);
   RUN_TEST(test_forget_replaced_by_still_merges);
   RUN_TEST(test_graph_pushes_once_per_operation);
   RUN_TEST(test_forget_refuses_conflicting_or_malformed_keepers);
   RUN_TEST(test_list_merged_and_restore);
   RUN_TEST(test_forget_reports_already_merged);
   RUN_TEST(test_forget_reply_carries_no_forgotten_text);
   RUN_TEST(test_forget_counts_a_named_copy_once);
   RUN_TEST(test_forget_child_and_keeper_in_either_order);
   RUN_TEST(test_forget_reply_lists_close_facts);
   RUN_TEST(test_forget_reply_says_how_many_more);
   RUN_TEST(test_forget_copies_take_no_place_among_close_facts);
   RUN_TEST(test_forget_weighs_a_wording_whose_first_row_has_no_embedding);
   RUN_TEST(test_forget_lists_the_nearest_across_the_call);
   RUN_TEST(test_forget_does_not_chain_within_a_turn);
   RUN_TEST(test_search_shows_relations_only_when_asked);
   RUN_TEST(test_search_marks_an_outside_preference);
   RUN_TEST(test_remember_takes_the_turn_outside_kind);
   RUN_TEST(test_source_excerpt_marks_an_outside_conversation);
   RUN_TEST(test_list_merged_marks_outside_facts);
   RUN_TEST(test_unprompted_skip_leaves_a_later_reply_unread);
   RUN_TEST(test_another_sessions_web_result_raises_the_floor);
   RUN_TEST(test_stored_conversation_read_counts_every_row);
   RUN_TEST(test_prompt_file_pieces_give_the_compiled_prompt);
   RUN_TEST(test_prompt_file_split);
   return UNITY_END();
}
