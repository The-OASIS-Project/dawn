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
 * Unit tests for the consolidation record's readers on a real schema: undo of
 * each op kind, and the stale check that keeps an undo from removing what a
 * later change made; owner checks (a user only ever acts on their own
 * batches); Keep (a candidate set aside, stored with the outside text it was
 * recorded with, never as the user's own word, and never once forgotten);
 * listing, the counterpart's status, the record's caps, expiry and prune.
 * Batches come from the consolidator with the model's replies scripted, or
 * are recorded directly where that is simpler.
 */

#define AUTH_DB_INTERNAL_ALLOWED

#include <json-c/json.h>
#include <sqlite3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "auth/auth_db.h"
#include "auth/auth_db_internal.h"
#include "auth/auth_db_messages.h"
#include "config/dawn_config.h"
#include "core/outside_kind.h"
#include "core/strbuf.h"
#include "dawn_error.h"
#include "memory/memory_consolidate.h"
#include "memory/memory_consolidation_undo.h"
#include "memory/memory_db.h"
#include "memory/memory_db_aliases.h"
#include "memory/memory_db_consolidation.h"
#include "memory/memory_db_entities.h"
#include "memory/memory_db_provenance.h"
#include "memory/memory_forgotten.h"
#include "unity.h"
#include "utils/string_utils.h"

static int s_user;
static int s_other_user;
static int64_t s_conv;
static memory_forgotten_list_t s_forgotten;

/* The scripted model: reply i to call i (NULL: the call fails). */
#define SCRIPT_MAX 4
static const char *s_replies[SCRIPT_MAX];
static int s_calls;

static char *scripted(struct json_object *history,
                      const llm_resolved_config_t *cfg,
                      int *prompt_tokens,
                      int *output_tokens) {
   (void)history;
   (void)cfg;
   const int call = s_calls++;
   *prompt_tokens = 1000;
   *output_tokens = 0;
   const char *reply = call < SCRIPT_MAX ? s_replies[call] : NULL;
   return reply ? strdup(reply) : NULL;
}

static void script(const char *plan) {
   memset(s_replies, 0, sizeof(s_replies));
   s_replies[0] = plan;
}

static int user_named(const char *name) {
   auth_db_create_user(name, "hash", false);
   auth_user_t user;
   memset(&user, 0, sizeof(user));
   auth_db_get_user(name, &user);
   return user.id;
}

void setUp(void) {
   config_set_defaults(&g_config);
   g_config.memory.enabled = true;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_init(":memory:"));
   s_user = user_named("jonathan");
   s_other_user = user_named("mallory");
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_create(s_user, "Chat", &s_conv));
   memset(&s_forgotten, 0, sizeof(s_forgotten));
   s_forgotten.user_id = s_user;
   s_calls = 0;
   memory_consolidate_set_model_fn(scripted);
}

void tearDown(void) {
   memory_forgotten_free(&s_forgotten);
   memory_consolidate_set_model_fn(NULL);
   auth_db_shutdown();
}

static int64_t q(const char *sql, int64_t a, const char *text) {
   sqlite3_stmt *st = NULL;
   TEST_ASSERT_EQUAL_INT(SQLITE_OK, sqlite3_prepare_v2(s_db.db, sql, -1, &st, NULL));
   sqlite3_bind_int64(st, 1, a);
   if (text) {
      sqlite3_bind_text(st, 2, text, -1, SQLITE_STATIC);
   }
   const int64_t v = sqlite3_step(st) == SQLITE_ROW ? sqlite3_column_int64(st, 0) : -1;
   sqlite3_finalize(st);
   return v;
}

static void exec(const char *sql) {
   char *err = NULL;
   TEST_ASSERT_EQUAL_INT_MESSAGE(SQLITE_OK, sqlite3_exec(s_db.db, sql, NULL, NULL, &err), err);
}

static int64_t stored(const char *text, const char *source) {
   memory_provenance_t prov = { .conv_id = s_conv, .msg_id_start = 1, .msg_id_end = 1 };
   int64_t id = 0;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_fact_create(s_user, text, 0.7f, source, &prov, &id));
   return id;
}

/* A batch of this test's conversation, read from @p round0 (tagged @p outside). */
static int64_t run(const char *round0, int outside) {
   struct json_object *history = json_object_new_array();
   struct json_object *msg = json_object_new_object();
   json_object_object_add(msg, "role", json_object_new_string("user"));
   json_object_object_add(msg, "content", json_object_new_string("Extract what to remember."));
   json_object_array_add(history, msg);
   const llm_resolved_config_t cfg = { .type = LLM_CLOUD,
                                       .cloud_provider = CLOUD_PROVIDER_CLAUDE,
                                       .model = "claude-haiku-5-5" };
   const memory_provenance_t prov = { .conv_id = s_conv,
                                      .msg_id_start = 1,
                                      .msg_id_end = 5,
                                      .outside = outside };
   const memory_consolidate_input_t in = { .user_id = s_user,
                                           .conversation_id = s_conv,
                                           .session_id = "test",
                                           .message_count = 4,
                                           .prov = &prov,
                                           .first_msg_id = 1,
                                           .forgotten = &s_forgotten,
                                           .cfg = &cfg,
                                           .history = history,
                                           .reply = round0 };
   memory_consolidate_result_t res;
   memset(&res, 0, sizeof(res));
   TEST_ASSERT_EQUAL_INT(SUCCESS, memory_consolidate_batch(&in, &res));
   json_object_put(history);
   TEST_ASSERT_TRUE(res.batch_id > 0);
   return res.batch_id;
}

static int64_t current(const char *text) {
   const int64_t id = q("SELECT id FROM memory_facts WHERE user_id = ?1 AND fact_text = ?2 AND "
                        "superseded_by IS NULL",
                        s_user, text);
   return id < 0 ? 0 : id;
}

static int64_t superseded_by(int64_t fact_id) {
   return q("SELECT COALESCE(superseded_by, 0) FROM memory_facts WHERE id = ?1", fact_id, NULL);
}

/* The first op @p op of @p batch (0: none). */
static int64_t op_of(int64_t batch, const char *op) {
   const int64_t id = q("SELECT id FROM memory_consolidation_ops WHERE batch_id = ?1 AND op = ?2 "
                        "AND status != 'refused' ORDER BY seq LIMIT 1",
                        batch, op);
   return id < 0 ? 0 : id;
}

static char s_status[16];
static const char *status_of(int64_t op_id) {
   sqlite3_stmt *st = NULL;
   sqlite3_prepare_v2(s_db.db, "SELECT status FROM memory_consolidation_ops WHERE id = ?1", -1, &st,
                      NULL);
   sqlite3_bind_int64(st, 1, op_id);
   s_status[0] = '\0';
   if (sqlite3_step(st) == SQLITE_ROW) {
      safe_strscpy(s_status, (const char *)sqlite3_column_text(st, 0));
   }
   sqlite3_finalize(st);
   return s_status;
}

static int undo(int64_t batch, int64_t op) {
   return memory_db_consolidation_undo_op(s_user, batch, op, NULL, NULL);
}

static void outcome(memory_consolidation_outcome_t *io,
                    memory_consolidation_action_t action,
                    int user_id,
                    int64_t batch,
                    int64_t op) {
   memset(io, 0, sizeof(*io));
   io->action = action;
   io->user_id = user_id;
   io->batch_id = batch;
   io->op_id = op;
   memory_consolidation_run(io);
}

#define ONE_FACT(text) "{\"facts\": [{\"text\": \"" text "\", \"subject\": \"Jonathan Smith\"}]}"
#define TWO_FACTS(a, b)                                                    \
   "{\"facts\": [{\"text\": \"" a "\", \"subject\": \"Jonathan Smith\"}, " \
   "{\"text\": \"" b "\", \"subject\": \"Jonathan Smith\"}]}"
#define CELLO "Jonathan Smith plays the cello"

/* ---- undo, each op kind ---- */

void test_undo_added_deletes_the_fact_and_is_idempotent(void) {
   script(NULL);
   const int64_t batch = run(ONE_FACT(CELLO), 0);
   const int64_t added = op_of(batch, "added");
   TEST_ASSERT_TRUE(current(CELLO) > 0);
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, undo(batch, added));
   TEST_ASSERT_EQUAL_INT(0, current(CELLO));
   TEST_ASSERT_EQUAL_STRING("undone", status_of(added));
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, undo(batch, added)); /* again: nothing more */
   TEST_ASSERT_TRUE(q("SELECT undone_at IS NOT NULL FROM memory_consolidation_batches WHERE id = "
                      "?1",
                      batch, NULL) == 1);
}

/* A restatement's pre-image is taken before the store: the expiry, subject
 * and relations the store set on the stored fact are what the undo takes back. */
void test_undo_reinforced_puts_back_what_the_restatement_set(void) {
   g_config.memory.expire_enabled = true;
   const int64_t fact = stored(CELLO, "inferred");
   script(NULL);
   const int64_t batch = run("{\"facts\": [{\"text\": \"" CELLO "\", \"subject\": \"Jonathan "
                             "Smith\", \"source\": \"explicit\", \"expires_at\": \"2099-01-01\", "
                             "\"relations\": [{\"subject\": \"Jonathan Smith\", \"predicate\": "
                             "\"plays\", \"object\": \"cello\"}]}]}",
                             0);
   const int64_t op = op_of(batch, "reinforced");
   TEST_ASSERT_TRUE(op > 0);
   TEST_ASSERT_EQUAL_INT(1, q("SELECT expires_at IS NOT NULL AND subject_entity_id IS NOT NULL AND "
                              "source = 'explicit' FROM memory_facts WHERE id = ?1",
                              fact, NULL));
   TEST_ASSERT_EQUAL_INT(1,
                         q("SELECT COUNT(*) FROM memory_relations WHERE fact_id = ?1", fact, NULL));
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, undo(batch, op));
   TEST_ASSERT_EQUAL_INT(1, q("SELECT expires_at IS NULL AND subject_entity_id IS NULL AND "
                              "source = 'inferred' AND ABS(confidence - 0.7) < 0.001 FROM "
                              "memory_facts WHERE id = ?1",
                              fact, NULL));
   TEST_ASSERT_EQUAL_INT(0,
                         q("SELECT COUNT(*) FROM memory_relations WHERE fact_id = ?1", fact, NULL));
   TEST_ASSERT_EQUAL_INT64(fact, current(CELLO)); /* the fact itself stays */
}

/* The same for a reinforce the plan decided (a candidate merged into a
 * stored fact with other words): its undo takes back what it set. */
void test_undo_planned_reinforce_puts_back_what_the_restatement_set(void) {
   g_config.memory.expire_enabled = true;
   const int64_t fact = stored(CELLO, "inferred");
   script("{\"ops\": [{\"op\": \"merge\", \"c\": \"C1\", \"into\": \"S1\"}], "
          "\"finish\": true}");
   const int64_t batch = run("{\"facts\": [{\"text\": \"" CELLO " every evening\", \"subject\": "
                             "\"Jonathan Smith\", \"expires_at\": \"2099-01-01\", \"relations\": "
                             "[{\"subject\": \"Jonathan Smith\", \"predicate\": \"plays\", "
                             "\"object\": \"cello\"}]}]}",
                             0);
   const int64_t op = op_of(batch, "reinforced");
   TEST_ASSERT_TRUE(op > 0);
   TEST_ASSERT_EQUAL_INT(1, q("SELECT expires_at IS NOT NULL AND subject_entity_id IS NOT NULL "
                              "FROM memory_facts WHERE id = ?1",
                              fact, NULL));
   TEST_ASSERT_EQUAL_INT(1,
                         q("SELECT COUNT(*) FROM memory_relations WHERE fact_id = ?1", fact, NULL));
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, undo(batch, op));
   TEST_ASSERT_EQUAL_INT(1, q("SELECT expires_at IS NULL AND subject_entity_id IS NULL AND "
                              "ABS(confidence - 0.7) < 0.001 FROM memory_facts WHERE id = ?1",
                              fact, NULL));
   TEST_ASSERT_EQUAL_INT(0,
                         q("SELECT COUNT(*) FROM memory_relations WHERE fact_id = ?1", fact, NULL));
   TEST_ASSERT_EQUAL_INT64(fact, current(CELLO));
}

void test_undo_merged_restores_the_duplicate(void) {
   const int64_t short_one = stored("Jonathan Smith works at Acme", "explicit");
   script("{\"ops\": [{\"op\": \"merge\", \"from\": \"S1\", \"into\": \"C1\"}], \"finish\": true}");
   const int64_t batch = run(ONE_FACT("Jonathan Smith works at Acme as a senior engineer"), 0);
   const int64_t merged = op_of(batch, "merged");
   TEST_ASSERT_TRUE(superseded_by(short_one) > 0);
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, undo(batch, merged));
   TEST_ASSERT_EQUAL_INT(0, superseded_by(short_one));
}

void test_undo_replaced_restores_the_old_value(void) {
   const int64_t old = stored("Jonathan Smith lives in Portland", "explicit");
   script("{\"ops\": [{\"op\": \"replace\", \"old\": \"S1\", \"by\": \"C1\"}], \"finish\": true}");
   const int64_t batch = run(ONE_FACT("Jonathan Smith lives in Springfield"), 0);
   TEST_ASSERT_TRUE(superseded_by(old) > 0);
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, undo(batch, op_of(batch, "replaced")));
   TEST_ASSERT_EQUAL_INT(0, superseded_by(old));
}

#define GREEN_REPLY                                                                        \
   "{\"facts\": [{\"text\": \"Jonathan Smith's favorite color is green\", \"subject\": "   \
   "\"Jonathan Smith\", \"relations\": [{\"subject\": \"Jonathan Smith\", \"predicate\": " \
   "\"favorite_color\", \"object\": \"green\"}]}]}"
#define CLOSE_PLAN                                                                             \
   "{\"ops\": [{\"op\": \"add\", \"c\": \"C1\"}, {\"op\": \"close_relation\", \"r\": \"R1\", " \
   "\"valid_to\": \"2026-10-01\", \"by\": \"C1\"}], \"finish\": true}"

static int64_t blue_relation(void) {
   bool created = false;
   int64_t jon = 0;
   memory_db_entity_upsert(s_user, "Jonathan Smith", "person", "jonathan smith", &created, &jon);
   const int64_t old = stored("Jonathan Smith's favorite color is blue", "explicit");
   memory_db_relation_create(s_user, jon, "favorite_color", 0, "blue", old, 0.9f, 0, 0, NULL);
   return q("SELECT id FROM memory_relations WHERE object_value = 'blue'", 0, NULL);
}

/* The whole batch undone, the last op first: the close is reopened while the
 * value that closed it is still open (as before the close), then that goes. */
void test_undo_whole_batch_reopens_a_closed_relation(void) {
   const int64_t blue = blue_relation();
   script(CLOSE_PLAN);
   const int64_t batch = run(GREEN_REPLY, 0);
   TEST_ASSERT_EQUAL_INT(1, q("SELECT valid_to IS NOT NULL FROM memory_relations WHERE id = ?1",
                              blue, NULL));
   memory_consolidation_outcome_t io;
   outcome(&io, MEMORY_CONSOLIDATION_UNDO_BATCH, s_user, batch, 0);
   TEST_ASSERT_EQUAL_INT(MEMORY_CONSOLIDATION_OK, io.status);
   TEST_ASSERT_EQUAL_INT(2, io.n_undone);
   TEST_ASSERT_EQUAL_INT(1, q("SELECT valid_to IS NULL AND closed_by_fact_id IS NULL FROM "
                              "memory_relations WHERE id = ?1",
                              blue, NULL));
   TEST_ASSERT_EQUAL_INT(0, current("Jonathan Smith's favorite color is green"));
   TEST_ASSERT_EQUAL_INT(0, q("SELECT COUNT(*) FROM memory_relations WHERE object_value = "
                              "'green'",
                              0, NULL));
}

/* A link, recorded as the consolidator records one. */
static int64_t linked_batch(int64_t *link_out, int64_t *source_out, int64_t *target_out) {
   bool created = false;
   memory_db_entity_upsert(s_user, "Jon Smith", "person", "jon smith", &created, source_out);
   memory_db_entity_upsert(s_user, "Jonathan Smith", "person", "jonathan smith", &created,
                           target_out);
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_entity_alias_link(s_user, *source_out, *target_out, "soft",
                                                     "test", 0.9f, NULL, link_out));
   const memory_consolidation_batch_t b = { .user_id = s_user,
                                            .conversation_id = s_conv,
                                            .path = "agent",
                                            .stop = "finished" };
   int64_t batch = 0;
   memory_db_consolidation_batch_add(&b, &batch);
   char post[64];
   snprintf(post, sizeof(post), "{\"link_id\": %lld}", (long long)*link_out);
   const memory_consolidation_op_t op = { .batch_id = batch,
                                          .user_id = s_user,
                                          .seq = 1,
                                          .op = "linked",
                                          .entity_id = *source_out,
                                          .other_entity_id = *target_out,
                                          .link_id = *link_out,
                                          .text = "Jon Smith",
                                          .target_text = "Jonathan Smith",
                                          .post_image = post };
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_consolidation_op_add(&op, NULL));
   return batch;
}

void test_undo_linked_splits_the_entities(void) {
   int64_t link = 0;
   int64_t source = 0;
   int64_t target = 0;
   const int64_t batch = linked_batch(&link, &source, &target);
   TEST_ASSERT_EQUAL_INT64(target, q("SELECT canonical_id FROM memory_entities WHERE id = ?1",
                                     source, NULL));
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, undo(batch, op_of(batch, "linked")));
   TEST_ASSERT_EQUAL_INT(1, q("SELECT canonical_id IS NULL FROM memory_entities WHERE id = ?1",
                              source, NULL));
   TEST_ASSERT_EQUAL_INT(1, q("SELECT unlinked_at IS NOT NULL FROM memory_entity_aliases WHERE "
                              "id = ?1",
                              link, NULL));
}

#define PREF_REPLY(value)                                                                    \
   "{\"facts\": [], \"preferences\": [{\"category\": \"coffee\", \"value\": \"" value "\", " \
   "\"confidence\": 0.8}]}"

void test_undo_pref_set_removes_a_new_preference(void) {
   script(NULL);
   const int64_t batch = run(PREF_REPLY("oat latte"), 0);
   memory_preference_t p;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_pref_get(s_user, "coffee", &p));
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, undo(batch, op_of(batch, "pref_set")));
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_NOT_FOUND, memory_db_pref_get(s_user, "coffee", &p));
}

void test_undo_pref_set_puts_the_old_value_back(void) {
   memory_db_pref_upsert(s_user, "coffee", "espresso", 0.6f, "inferred", NULL);
   script(NULL);
   const int64_t batch = run(PREF_REPLY("oat latte"), 0);
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, undo(batch, op_of(batch, "pref_set")));
   memory_preference_t p;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_pref_get(s_user, "coffee", &p));
   TEST_ASSERT_EQUAL_STRING("espresso", p.value);
}

/* Undone, the value goes back with where it was learned: forgetting the
 * undone batch's conversation keeps it; the USER MEMORY blocks are withdrawn. */
void test_undo_pref_set_puts_the_old_source_back(void) {
   int64_t conv_a = 0;
   conv_db_create(s_user, "A", &conv_a);
   const memory_provenance_t prov_a = { .conv_id = conv_a, .msg_id_start = 2, .msg_id_end = 4 };
   memory_db_pref_upsert(s_user, "coffee", "espresso", 0.6f, "inferred", &prov_a);
   script(NULL);
   const int64_t batch = run(PREF_REPLY("oat latte"), 0);
   memory_consolidation_undo_effect_t eff = { 0 };
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_consolidation_undo_op(s_user, batch, op_of(batch, "pref_set"),
                                                         &eff, NULL));
   TEST_ASSERT_TRUE(eff.memory_bodies);
   TEST_ASSERT_EQUAL_INT64(conv_a, q("SELECT source_conversation_id FROM memory_preferences WHERE "
                                     "user_id = ?1 AND category = ?2",
                                     s_user, "coffee"));
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_conversations_forget(s_user, &s_conv, 1, NULL));
   memory_preference_t p;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_pref_get(s_user, "coffee", &p));
   TEST_ASSERT_EQUAL_STRING("espresso", p.value);
   TEST_ASSERT_EQUAL_INT64(conv_a, q("SELECT source_conversation_id FROM memory_preferences WHERE "
                                     "user_id = ?1 AND category = ?2",
                                     s_user, "coffee"));
   TEST_ASSERT_EQUAL_INT(1, q("SELECT COUNT(*) FROM memory_preference_sources WHERE "
                              "conversation_id = ?1",
                              conv_a, NULL));
}

/* The conversation that taught the value before is forgotten: the record
 * drops it, and an undo can't bring the value back. */
void test_undo_pref_after_forgetting_the_old_values_conversation(void) {
   int64_t conv_a = 0;
   conv_db_create(s_user, "A", &conv_a);
   const memory_provenance_t prov_a = { .conv_id = conv_a, .msg_id_start = 2, .msg_id_end = 4 };
   memory_db_pref_upsert(s_user, "coffee", "espresso", 0.6f, "inferred", &prov_a);
   script(NULL);
   const int64_t batch = run(PREF_REPLY("oat latte"), 0);
   const int64_t op = op_of(batch, "pref_set");
   TEST_ASSERT_TRUE(op > 0);
   /* Forget A: "oat latte" (taught by the batch's conversation) stays. */
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_conversations_forget(s_user, &conv_a, 1, NULL));
   memory_preference_t p;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_pref_get(s_user, "coffee", &p));
   TEST_ASSERT_EQUAL_STRING("oat latte", p.value);
   /* The record must not keep the forgotten value, and an undo must not
    * restore it. */
   const int64_t quoted = q("SELECT COUNT(*) FROM memory_consolidation_ops WHERE id = ?1 "
                            "AND pre_image LIKE '%espresso%'",
                            op, NULL);
   memory_consolidation_undo_effect_t eff = { 0 };
   (void)memory_db_consolidation_undo_op(s_user, batch, op, &eff, NULL);
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_pref_get(s_user, "coffee", &p));
   TEST_ASSERT_NOT_EQUAL_MESSAGE(0, strcmp("espresso", p.value),
                                 "undo brought back a forgotten conversation's preference");
   TEST_ASSERT_EQUAL_INT_MESSAGE(0, quoted,
                                 "record still quotes the forgotten conversation's value");
}

/* A preference the batch created goes with its sources. */
void test_undo_created_pref_drops_its_sources(void) {
   script(NULL);
   const int64_t batch = run(PREF_REPLY("oat latte"), 0);
   TEST_ASSERT_EQUAL_INT(1, q("SELECT COUNT(*) FROM memory_preference_sources WHERE "
                              "conversation_id = ?1",
                              s_conv, NULL));
   memory_consolidation_undo_effect_t eff = { 0 };
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_consolidation_undo_op(s_user, batch, op_of(batch, "pref_set"),
                                                         &eff, NULL));
   TEST_ASSERT_TRUE(eff.memory_bodies);
   TEST_ASSERT_EQUAL_INT(0, q("SELECT COUNT(*) FROM memory_preference_sources", 0, NULL));
   TEST_ASSERT_EQUAL_INT(0, q("SELECT COUNT(*) FROM memory_preferences WHERE user_id = ?1", s_user,
                              NULL));
}

/* A pre-image recorded without its provenance undoes the value only. */
void test_undo_pref_old_pre_image(void) {
   int64_t conv_a = 0;
   conv_db_create(s_user, "A", &conv_a);
   const memory_provenance_t prov_a = { .conv_id = conv_a, .msg_id_start = 2, .msg_id_end = 4 };
   memory_db_pref_upsert(s_user, "coffee", "espresso", 0.6f, "inferred", &prov_a);
   script(NULL);
   const int64_t batch = run(PREF_REPLY("oat latte"), 0);
   const int64_t op = op_of(batch, "pref_set");
   exec("UPDATE memory_consolidation_ops SET pre_image = json_remove(pre_image, "
        "'$.sources', '$.source_conversation_id', '$.msg_id_start', '$.msg_id_end', "
        "'$.origin_unsourced') WHERE op = 'pref_set'");
   memory_consolidation_undo_effect_t eff = { 0 };
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_consolidation_undo_op(s_user, batch, op, &eff, NULL));
   memory_preference_t p;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_pref_get(s_user, "coffee", &p));
   TEST_ASSERT_EQUAL_STRING("espresso", p.value);
   TEST_ASSERT_EQUAL_INT64(s_conv, q("SELECT source_conversation_id FROM memory_preferences WHERE "
                                     "user_id = ?1 AND category = ?2",
                                     s_user, "coffee"));
}

/* Same value, new confidence (a reinforcement): the batch's conversation
 * leaves the sources and the range comes back. */
void test_undo_pref_reinforcement(void) {
   int64_t conv_a = 0;
   conv_db_create(s_user, "A", &conv_a);
   const memory_provenance_t prov_a = { .conv_id = conv_a, .msg_id_start = 2, .msg_id_end = 4 };
   memory_db_pref_upsert(s_user, "coffee", "oat latte", 0.6f, "inferred", &prov_a);
   script(NULL);
   const int64_t batch = run(PREF_REPLY("oat latte"), 0);
   const int64_t op = op_of(batch, "pref_set");
   TEST_ASSERT_TRUE(op > 0);
   TEST_ASSERT_EQUAL_INT(2, q("SELECT COUNT(*) FROM memory_preference_sources", 0, NULL));
   memory_consolidation_undo_effect_t eff = { 0 };
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_consolidation_undo_op(s_user, batch, op, &eff, NULL));
   TEST_ASSERT_EQUAL_INT(1, q("SELECT COUNT(*) FROM memory_preference_sources WHERE "
                              "conversation_id = ?1",
                              conv_a, NULL));
   TEST_ASSERT_EQUAL_INT(0, q("SELECT COUNT(*) FROM memory_preference_sources WHERE "
                              "conversation_id = ?1",
                              s_conv, NULL));
   TEST_ASSERT_EQUAL_INT64(2, q("SELECT source_msg_id_start FROM memory_preferences WHERE "
                                "user_id = ?1 AND category = ?2",
                                s_user, "coffee"));
}

/* A reinforcement of a value two conversations taught, one forgotten: the
 * undo puts back the other alone, as the row's own source. */
void test_undo_pref_reinforcement_after_forgetting_one_source(void) {
   int64_t conv_a = 0;
   int64_t conv_b = 0;
   conv_db_create(s_user, "A", &conv_a);
   conv_db_create(s_user, "B", &conv_b);
   const memory_provenance_t prov_a = { .conv_id = conv_a, .msg_id_start = 2, .msg_id_end = 4 };
   const memory_provenance_t prov_b = { .conv_id = conv_b, .msg_id_start = 5, .msg_id_end = 6 };
   memory_db_pref_upsert(s_user, "coffee", "oat latte", 0.5f, "inferred", &prov_b);
   memory_db_pref_upsert(s_user, "coffee", "oat latte", 0.6f, "inferred", &prov_a);
   script(NULL);
   const int64_t batch = run(PREF_REPLY("oat latte"), 0);
   const int64_t op = op_of(batch, "pref_set");
   TEST_ASSERT_TRUE(op > 0);
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_conversations_forget(s_user, &conv_a, 1, NULL));
   /* The record keeps B alone. */
   TEST_ASSERT_EQUAL_INT64(conv_b, q("SELECT group_concat(j.value) FROM memory_consolidation_ops "
                                     "o, json_each(o.pre_image, '$.sources') j WHERE o.id = ?1",
                                     op, NULL));
   TEST_ASSERT_EQUAL_INT64(0, q("SELECT json_extract(pre_image, '$.source_conversation_id') FROM "
                                "memory_consolidation_ops WHERE id = ?1",
                                op, NULL));
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, undo(batch, op));
   TEST_ASSERT_EQUAL_INT(0, q("SELECT COUNT(*) FROM memory_preference_sources WHERE "
                              "conversation_id = ?1",
                              conv_a, NULL));
   TEST_ASSERT_EQUAL_INT(1, q("SELECT COUNT(*) FROM memory_preference_sources WHERE "
                              "conversation_id = ?1",
                              conv_b, NULL));
   TEST_ASSERT_EQUAL_INT64(conv_b, q("SELECT source_conversation_id FROM memory_preferences WHERE "
                                     "user_id = ?1 AND category = ?2",
                                     s_user, "coffee"));
   TEST_ASSERT_EQUAL_INT64(0, q("SELECT COALESCE(source_msg_id_start, 0) FROM memory_preferences "
                                "WHERE user_id = ?1 AND category = ?2",
                                s_user, "coffee"));
}

/* Undone, the value's reinforcement count and update time are the ones
 * before the batch. */
void test_undo_pref_restores_count_and_updated_at(void) {
   memory_db_pref_upsert(s_user, "coffee", "espresso", 0.6f, "inferred", NULL);
   exec("UPDATE memory_preferences SET reinforcement_count = 5, updated_at = 1000");
   script(NULL);
   const int64_t batch = run(PREF_REPLY("oat latte"), 0);
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, undo(batch, op_of(batch, "pref_set")));
   TEST_ASSERT_EQUAL_INT64(5, q("SELECT reinforcement_count FROM memory_preferences WHERE "
                                "user_id = ?1 AND category = ?2",
                                s_user, "coffee"));
   TEST_ASSERT_EQUAL_INT64(1000, q("SELECT updated_at FROM memory_preferences WHERE "
                                   "user_id = ?1 AND category = ?2",
                                   s_user, "coffee"));
}

/* The conversation the value before was learned from was deleted since: the
 * value comes back learned outside any conversation, with no range. */
void test_undo_pref_after_deleting_the_old_values_conversation(void) {
   int64_t conv_a = 0;
   conv_db_create(s_user, "A", &conv_a);
   const memory_provenance_t prov_a = { .conv_id = conv_a, .msg_id_start = 2, .msg_id_end = 4 };
   memory_db_pref_upsert(s_user, "coffee", "espresso", 0.6f, "inferred", &prov_a);
   script(NULL);
   const int64_t batch = run(PREF_REPLY("oat latte"), 0);
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_delete(conv_a, s_user));
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, undo(batch, op_of(batch, "pref_set")));
   memory_preference_t p;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_pref_get(s_user, "coffee", &p));
   TEST_ASSERT_EQUAL_STRING("espresso", p.value);
   TEST_ASSERT_EQUAL_INT64(1, q("SELECT origin_unsourced FROM memory_preferences WHERE "
                                "user_id = ?1 AND category = ?2",
                                s_user, "coffee"));
   TEST_ASSERT_EQUAL_INT64(0, q("SELECT COALESCE(source_conversation_id, 0) + "
                                "COALESCE(source_msg_id_start, 0) + COALESCE(source_msg_id_end, 0) "
                                "FROM memory_preferences WHERE user_id = ?1 AND category = ?2",
                                s_user, "coffee"));
}

/* ---- undo never removes what a later batch changed (stale) ---- */

static void assert_stale(int64_t batch, int64_t op) {
   TEST_ASSERT_EQUAL_INT(MEMORY_CONSOLIDATION_STALE, undo(batch, op));
   TEST_ASSERT_EQUAL_STRING("stale", status_of(op));
}

/* Refused because later work stands on it (@p why: this batch's or a later
 * one's): nothing done, and the op not marked, so a later try checks again. */
static void assert_blocked(int64_t batch, int64_t op, int why) {
   TEST_ASSERT_EQUAL_INT(why, undo(batch, op));
   TEST_ASSERT_EQUAL_STRING("applied", status_of(op));
}

/* Forget A clears the pre-image's own source to 0; B, the last remaining
 * source, is then deleted; the undo counts the value as learned outside any
 * conversation, as a conversation delete would. */
void test_undo_pref_after_forget_then_delete_last_source(void) {
   int64_t conv_a = 0, conv_b = 0;
   conv_db_create(s_user, "A", &conv_a);
   conv_db_create(s_user, "B", &conv_b);
   const memory_provenance_t pb = { .conv_id = conv_b, .msg_id_start = 5, .msg_id_end = 6 };
   const memory_provenance_t pa = { .conv_id = conv_a, .msg_id_start = 2, .msg_id_end = 4 };
   memory_db_pref_upsert(s_user, "coffee", "espresso", 0.5f, "inferred", &pb);
   memory_db_pref_upsert(s_user, "coffee", "espresso", 0.6f, "inferred", &pa);
   script(NULL);
   const int64_t batch = run(PREF_REPLY("oat latte"), 0);
   const int64_t op = op_of(batch, "pref_set");
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_conversations_forget(s_user, &conv_a, 1, NULL));
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_delete(conv_b, s_user));
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, undo(batch, op));
   TEST_ASSERT_EQUAL_INT(0, q("SELECT COUNT(*) FROM memory_preference_sources", 0, NULL));
   TEST_ASSERT_EQUAL_INT64(0,
                           q("SELECT COALESCE(source_conversation_id, 0) FROM memory_preferences "
                             "WHERE user_id = ?1 AND category = ?2",
                             s_user, "coffee"));
   TEST_ASSERT_EQUAL_INT64_MESSAGE(1,
                                   q("SELECT origin_unsourced FROM memory_preferences WHERE "
                                     "user_id = ?1 AND category = ?2",
                                     s_user, "coffee"),
                                   "orphan: no source and origin_unsourced 0");
}

/* A conversation that taught the value before teaches the batch's new value
 * since: the undo would put the old value back over it, so it is stale. */
void test_stale_pref_old_source_reteaches_new_value(void) {
   int64_t conv_a = 0;
   conv_db_create(s_user, "A", &conv_a);
   const memory_provenance_t pa = { .conv_id = conv_a, .msg_id_start = 2, .msg_id_end = 4 };
   memory_db_pref_upsert(s_user, "coffee", "espresso", 0.6f, "inferred", &pa);
   script(NULL);
   const int64_t batch = run(PREF_REPLY("oat latte"), 0);
   const memory_provenance_t pa2 = { .conv_id = conv_a, .msg_id_start = 20, .msg_id_end = 24 };
   memory_db_pref_upsert(s_user, "coffee", "oat latte", 0.8f, "inferred", &pa2);
   assert_stale(batch, op_of(batch, "pref_set"));
}

/* Another conversation taught the batch's value since, outside the record:
 * the undo would take its teaching; it stays, with its source. */
void test_stale_pref_another_conversation_taught_it(void) {
   script(NULL);
   const int64_t batch = run(PREF_REPLY("oat latte"), 0);
   int64_t conv_c = 0;
   conv_db_create(s_user, "C", &conv_c);
   const memory_provenance_t prov_c = { .conv_id = conv_c, .msg_id_start = 7, .msg_id_end = 9 };
   memory_db_pref_upsert(s_user, "coffee", "oat latte", 0.8f, "inferred", &prov_c);
   assert_stale(batch, op_of(batch, "pref_set"));
   TEST_ASSERT_EQUAL_INT(1, q("SELECT COUNT(*) FROM memory_preference_sources WHERE "
                              "conversation_id = ?1",
                              conv_c, NULL));
}

/* Learned outside any conversation since (an import): stale too. */
void test_stale_pref_learned_unsourced_since(void) {
   script(NULL);
   const int64_t batch = run(PREF_REPLY("oat latte"), 0);
   memory_db_pref_upsert(s_user, "coffee", "oat latte", 0.8f, "imported", NULL);
   assert_stale(batch, op_of(batch, "pref_set"));
   memory_preference_t p;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_pref_get(s_user, "coffee", &p));
}

void test_stale_added_another_conversation_taught_it(void) {
   script(NULL);
   const int64_t batch = run(ONE_FACT(CELLO), 0);
   int64_t conv2 = 0;
   conv_db_create(s_user, "Later", &conv2);
   memory_db_fact_provenance_extend(current(CELLO), s_user, conv2, 7, 9);
   assert_stale(batch, op_of(batch, "added"));
   TEST_ASSERT_TRUE(current(CELLO) > 0);
}

void test_stale_added_something_since_merged_into_it(void) {
   script(NULL);
   const int64_t batch = run(ONE_FACT(CELLO), 0);
   const int64_t other = stored("Jonathan Smith plays cello", "inferred");
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_fact_merge(other, current(CELLO), s_user));
   assert_stale(batch, op_of(batch, "added"));
   TEST_ASSERT_TRUE(current(CELLO) > 0);
}

void test_stale_reinforced_made_told_since(void) {
   const int64_t fact = stored(CELLO, "inferred");
   script(NULL);
   const int64_t batch = run(ONE_FACT(CELLO), 0);
   memory_db_fact_mark_explicit(fact, s_user);
   assert_stale(batch, op_of(batch, "reinforced"));
}

/* A fact another writer confirmed since, outside the record (another
 * conversation's source added to it): the undo would demote what it said. */
void test_stale_reinforced_confirmed_outside_the_record_since(void) {
   const int64_t fact = stored(CELLO, "inferred");
   script(NULL);
   const int64_t batch = run("{\"facts\": [{\"text\": \"" CELLO "\", \"subject\": \"Jonathan "
                             "Smith\", \"source\": \"explicit\"}]}",
                             0);
   TEST_ASSERT_EQUAL_INT(1, q("SELECT source = 'explicit' FROM memory_facts WHERE id = ?1", fact,
                              NULL));
   int64_t conv_c = 0;
   conv_db_create(s_user, "C", &conv_c);
   memory_db_fact_provenance_extend(fact, s_user, conv_c, 7, 9);
   assert_stale(batch, op_of(batch, "reinforced"));
   TEST_ASSERT_EQUAL_INT(1, q("SELECT source = 'explicit' FROM memory_facts WHERE id = ?1", fact,
                              NULL));
}

/* A restatement whose relation is created already ended: undone, not stale. */
void test_undo_reinforced_takes_back_a_relation_created_closed(void) {
   const int64_t fact = stored(CELLO, "inferred");
   script(NULL);
   const int64_t batch = run("{\"facts\": [{\"text\": \"" CELLO "\", \"subject\": \"Jonathan "
                             "Smith\", \"relations\": [{\"subject\": \"Jonathan Smith\", "
                             "\"predicate\": \"plays\", \"object\": \"cello\", \"valid_from\": "
                             "\"2019-01-01\", \"valid_to\": \"2020-01-01\"}]}]}",
                             0);
   TEST_ASSERT_EQUAL_INT(1, q("SELECT COUNT(*) FROM memory_relations WHERE fact_id = ?1 AND "
                              "valid_to IS NOT NULL",
                              fact, NULL));
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, undo(batch, op_of(batch, "reinforced")));
   TEST_ASSERT_EQUAL_INT(0,
                         q("SELECT COUNT(*) FROM memory_relations WHERE fact_id = ?1", fact, NULL));
}

/* An entity only a restatement's pre-image names (the subject it moved the
 * fact from) outlives a forget of another fact about it, so the undo can put
 * it back; once the op is undone it no longer holds the entity. */
void test_forget_keeps_the_subject_a_pre_image_holds(void) {
   char sql[768];
   snprintf(sql, sizeof(sql),
            "INSERT INTO memory_entities (user_id, name, entity_type, canonical_name) VALUES "
            "(%d, 'Old Subject', 'person', 'old subject'), (%d, 'New Subject', 'person', "
            "'new subject')",
            s_user, s_user);
   exec(sql);
   const int64_t was = q("SELECT id FROM memory_entities WHERE canonical_name = ?2", 0,
                         "old subject");
   const int64_t now = q("SELECT id FROM memory_entities WHERE canonical_name = ?2", 0,
                         "new subject");
   const int64_t fact = stored(CELLO, "inferred");
   const int64_t other = stored("Old Subject plays the drums", "inferred");
   snprintf(sql, sizeof(sql),
            "UPDATE memory_facts SET subject_entity_id = %lld WHERE id = %lld;"
            "UPDATE memory_facts SET subject_entity_id = %lld WHERE id = %lld;"
            "INSERT INTO memory_consolidation_batches (user_id, conversation_id, path, stop, "
            "created_at) VALUES (%d, %lld, 'agent', 'finish', 1);"
            "INSERT INTO memory_consolidation_ops (batch_id, user_id, seq, op, fact_id, "
            "pre_image, post_image, created_at) SELECT MAX(id), %d, 1, 'reinforced', %lld, "
            "'{\"subject_entity_id\": %lld, \"confidence\": 0.7, \"expires_at\": 0, "
            "\"relation_ids\": []}', '{\"subject_entity_id\": %lld, \"confidence\": 0.7}', 1 "
            "FROM memory_consolidation_batches;",
            (long long)now, (long long)fact, (long long)was, (long long)other, s_user,
            (long long)s_conv, s_user, (long long)fact, (long long)was, (long long)now);
   exec(sql);
   const int64_t batch = q("SELECT MAX(id) FROM memory_consolidation_batches", 0, NULL);
   const int64_t op = op_of(batch, "reinforced");

   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_fact_forget(other, s_user, NULL));
   TEST_ASSERT_EQUAL_INT(1, q("SELECT COUNT(*) FROM memory_entities WHERE id = ?1", was, NULL));
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, undo(batch, op));
   TEST_ASSERT_EQUAL_INT64(was, q("SELECT subject_entity_id FROM memory_facts WHERE id = ?1", fact,
                                  NULL));

   /* Undone, the pre-image no longer holds it: forgetting the fact takes it. */
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_fact_forget(fact, s_user, NULL));
   TEST_ASSERT_EQUAL_INT(0, q("SELECT COUNT(*) FROM memory_entities WHERE id = ?1", was, NULL));
}

/* Conversations made in the order given (older first), the batch's the last. */
static void convs(int64_t *ids, int n) {
   for (int i = 0; i < n; i++) {
      TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_create(s_user, "Chat", &ids[i]));
   }
   s_conv = ids[n - 1];
}

static int64_t stored_in(int64_t conv, const char *text) {
   const memory_provenance_t prov = { .conv_id = conv, .msg_id_start = 2, .msg_id_end = 3 };
   int64_t id = 0;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_fact_create(s_user, text, 0.7f, "inferred", &prov, &id));
   return id;
}

/* The fact's source before the batch is forgotten: its reinforce no longer
 * quotes it; undone, the fact takes another source, never the forgotten
 * one.  Taught by the forgotten conversation alone, the row goes. */
void test_undo_reinforced_after_forgetting_the_old_source(void) {
   int64_t c[3]; /* C, A, the batch's */
   convs(c, 3);
   const int64_t fact = stored_in(c[1], CELLO);
   memory_db_fact_provenance_extend(fact, s_user, c[0], 5, 6); /* older: A stays its own */
   script(NULL);
   const int64_t batch = run(ONE_FACT(CELLO), 0);
   const int64_t op = op_of(batch, "reinforced");
   TEST_ASSERT_EQUAL_INT64(c[1], q("SELECT json_extract(pre_image, '$.source_conversation_id') "
                                   "FROM memory_consolidation_ops WHERE id = ?1",
                                   op, NULL));
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_conversations_forget(s_user, &c[1], 1, NULL));
   TEST_ASSERT_EQUAL_INT64(0, q("SELECT json_extract(pre_image, '$.source_conversation_id') FROM "
                                "memory_consolidation_ops WHERE id = ?1",
                                op, NULL));
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, undo(batch, op));
   TEST_ASSERT_EQUAL_INT64(c[0], q("SELECT source_conversation_id FROM memory_facts WHERE id = ?1",
                                   fact, NULL));
   for (int i = 1; i < 3; i++) { /* the forgotten one, and the batch's */
      TEST_ASSERT_EQUAL_INT(0, q("SELECT COUNT(*) FROM memory_fact_sources WHERE "
                                 "conversation_id = ?1",
                                 c[i], NULL));
   }

   /* Learned from the forgotten conversation alone before the batch: the
    * undo would leave it taught by nothing, so the row goes. */
   const int64_t other = stored_in(c[1], "Jonathan Smith collects stamps");
   script(NULL);
   const int64_t second = run(ONE_FACT("Jonathan Smith collects stamps"), 0);
   const int64_t op2 = op_of(second, "reinforced");
   TEST_ASSERT_TRUE(op2 > 0);
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_conversations_forget(s_user, &c[1], 1, NULL));
   TEST_ASSERT_EQUAL_INT(0, q("SELECT COUNT(*) FROM memory_consolidation_ops WHERE id = ?1", op2,
                              NULL));
   TEST_ASSERT_EQUAL_INT64(other, current("Jonathan Smith collects stamps"));
}

/* The fact's source before the batch was deleted since: undone, the fact is
 * learned outside any conversation, with no source left pointing at it. */
void test_undo_reinforced_after_deleting_the_old_source(void) {
   int64_t c[2]; /* A, the batch's */
   convs(c, 2);
   const int64_t fact = stored_in(c[0], CELLO);
   script(NULL);
   const int64_t batch = run(ONE_FACT(CELLO), 0);
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_delete(c[0], s_user));
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, undo(batch, op_of(batch, "reinforced")));
   TEST_ASSERT_EQUAL_INT(1, q("SELECT source_conversation_id IS NULL AND source_msg_id_start IS "
                              "NULL AND origin_unsourced = 1 FROM memory_facts WHERE id = ?1",
                              fact, NULL));
   TEST_ASSERT_EQUAL_INT(0, q("SELECT COUNT(*) FROM memory_fact_sources WHERE fact_id = ?1", fact,
                              NULL));
}

/* Both conversations that taught a fact forgotten in turn (A, then C), the
 * batch only restated it: the second forget re-checks the row the first
 * cleared, and it goes (its undo would leave a fact taught by nothing). */
void test_undo_reinforced_after_forgetting_both_teachers(void) {
   int64_t c[3]; /* C, A, the batch's */
   convs(c, 3);
   const int64_t fact = stored_in(c[1], CELLO);
   memory_db_fact_provenance_extend(fact, s_user, c[0], 5, 6);
   script(NULL);
   const int64_t batch = run(ONE_FACT(CELLO), 0);
   const int64_t op = op_of(batch, "reinforced");
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_conversations_forget(s_user, &c[1], 1, NULL));
   TEST_ASSERT_EQUAL_INT(1, q("SELECT COUNT(*) FROM memory_consolidation_ops WHERE id = ?1", op,
                              NULL));
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_conversations_forget(s_user, &c[0], 1, NULL));
   TEST_ASSERT_EQUAL_INT(0, q("SELECT COUNT(*) FROM memory_consolidation_ops WHERE id = ?1", op,
                              NULL));
   TEST_ASSERT_TRUE(current(CELLO) > 0); /* the batch's conversation still teaches it */
}

/* Forgetting A clears the old source; the other teacher is then deleted: the
 * undo leaves the fact learned outside any conversation, never orphaned. */
void test_undo_reinforced_after_forgetting_one_teacher_and_deleting_the_other(void) {
   int64_t c[3]; /* C, A, the batch's */
   convs(c, 3);
   const int64_t fact = stored_in(c[1], CELLO);
   memory_db_fact_provenance_extend(fact, s_user, c[0], 5, 6);
   script(NULL);
   const int64_t batch = run(ONE_FACT(CELLO), 0);
   const int64_t op = op_of(batch, "reinforced");
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_conversations_forget(s_user, &c[1], 1, NULL));
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_delete(c[0], s_user));
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, undo(batch, op));
   TEST_ASSERT_EQUAL_INT(1, q("SELECT source_conversation_id IS NULL AND origin_unsourced = 1 FROM "
                              "memory_facts WHERE id = ?1",
                              fact, NULL));
}

/* A taught, B reinforced, C taught after (outside the record), A forgotten:
 * the row survives, and its undo is stale (C confirmed it since). */
void test_stale_reinforced_after_forgetting_the_old_source_with_a_later_teacher(void) {
   int64_t c[2]; /* A, the batch's */
   convs(c, 2);
   const int64_t fact = stored_in(c[0], CELLO);
   script(NULL);
   const int64_t batch = run(ONE_FACT(CELLO), 0);
   const int64_t op = op_of(batch, "reinforced");
   int64_t later = 0;
   conv_db_create(s_user, "Later", &later);
   memory_db_fact_provenance_extend(fact, s_user, later, 7, 8);
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_conversations_forget(s_user, &c[0], 1, NULL));
   TEST_ASSERT_EQUAL_INT(1, q("SELECT COUNT(*) FROM memory_consolidation_ops WHERE id = ?1", op,
                              NULL));
   assert_stale(batch, op);
}

/* Learned outside any conversation since (an import of the same text): the
 * undo would take back a confirmation that isn't the batch's. */
void test_stale_reinforced_learned_unsourced_since(void) {
   const int64_t fact = stored(CELLO, "inferred");
   script(NULL);
   const int64_t batch = run(ONE_FACT(CELLO), 0);
   exec("UPDATE memory_facts SET origin_unsourced = 1");
   assert_stale(batch, op_of(batch, "reinforced"));
   TEST_ASSERT_EQUAL_INT(1,
                         q("SELECT origin_unsourced FROM memory_facts WHERE id = ?1", fact, NULL));
}

/* Two batches of one conversation say the same preference: the second is
 * recorded, so undoing the first can't remove what the second confirmed. */
void test_a_preference_a_later_batch_restated_waits(void) {
   script(NULL);
   const int64_t first = run(PREF_REPLY("oat latte"), 0);
   const int64_t second = run(PREF_REPLY("oat latte"), 0);
   TEST_ASSERT_TRUE(op_of(second, "pref_set") > 0);
   assert_blocked(first, op_of(first, "pref_set"), MEMORY_CONSOLIDATION_BLOCKED_LATER);
   memory_preference_t p;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_pref_get(s_user, "coffee", &p));
}

/* Restored, then replaced again outside the record: the batch's replace is
 * undone already, and the newer replace stands. */
void test_a_replace_restored_and_replaced_again_stays(void) {
   const int64_t old = stored("Jonathan Smith lives in Portland", "explicit");
   script("{\"ops\": [{\"op\": \"replace\", \"old\": \"S1\", \"by\": \"C1\"}], \"finish\": true}");
   const int64_t batch = run(ONE_FACT("Jonathan Smith lives in Springfield"), 0);
   memory_db_fact_restore(s_user, old, NULL);
   const int64_t third = stored("Jonathan Smith lives in Shelbyville", "explicit");
   memory_db_fact_replace(old, third, s_user);
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, undo(batch, op_of(batch, "replaced")));
   TEST_ASSERT_EQUAL_STRING("undone", status_of(op_of(batch, "replaced")));
   TEST_ASSERT_EQUAL_INT64(third, superseded_by(old));
}

void test_stale_closed_reopened_since(void) {
   const int64_t blue = blue_relation();
   script(CLOSE_PLAN);
   const int64_t batch = run(GREEN_REPLY, 0);
   /* Reopened outside the record (the API refuses beside an open value). */
   q("UPDATE memory_relations SET valid_to = NULL, closed_by_fact_id = NULL WHERE id = ?1", blue,
     NULL);
   assert_stale(batch, op_of(batch, "closed"));
}

void test_stale_linked_unlinked_since(void) {
   int64_t link = 0;
   int64_t source = 0;
   int64_t target = 0;
   const int64_t batch = linked_batch(&link, &source, &target);
   memory_db_entity_alias_unlink(s_user, link, "test");
   assert_stale(batch, op_of(batch, "linked"));
}

void test_stale_pref_set_changed_since(void) {
   script(NULL);
   const int64_t batch = run(PREF_REPLY("oat latte"), 0);
   memory_db_pref_upsert(s_user, "coffee", "cortado", 0.9f, "explicit", NULL);
   assert_stale(batch, op_of(batch, "pref_set"));
   memory_preference_t p;
   memory_db_pref_get(s_user, "coffee", &p);
   TEST_ASSERT_EQUAL_STRING("cortado", p.value);
}

/* A whole-batch undo with one op changed since: the rest undone, partial. */
void test_whole_batch_undo_partial_lists_the_stale_ops(void) {
   const int64_t old = stored("Jonathan Smith lives in Portland", "explicit");
   script("{\"ops\": [{\"op\": \"replace\", \"old\": \"S1\", \"by\": \"C1\"}, {\"op\": \"add\", "
          "\"c\": \"C2\"}], \"finish\": true}");
   const int64_t batch = run(TWO_FACTS("Jonathan Smith lives in Springfield", CELLO), 0);
   int64_t conv2 = 0;
   conv_db_create(s_user, "Later", &conv2);
   memory_db_fact_provenance_extend(current(CELLO), s_user, conv2, 7, 9);
   memory_consolidation_outcome_t io;
   outcome(&io, MEMORY_CONSOLIDATION_UNDO_BATCH, s_user, batch, 0);
   TEST_ASSERT_EQUAL_INT(MEMORY_CONSOLIDATION_PARTIAL, io.status);
   TEST_ASSERT_EQUAL_STRING("partial", memory_consolidation_status_name(io.status));
   TEST_ASSERT_EQUAL_INT(2, io.n_undone); /* the replace, and Springfield's add */
   TEST_ASSERT_EQUAL_INT(1, io.n_stale);
   TEST_ASSERT_EQUAL_INT64(q("SELECT id FROM memory_consolidation_ops WHERE fact_id = ?1 AND op = "
                             "'added'",
                             current(CELLO), NULL),
                           io.stale[0]);
   TEST_ASSERT_EQUAL_INT(0, superseded_by(old));
   TEST_ASSERT_TRUE(current(CELLO) > 0);
   /* Again: checked again, still changed, nothing undone. */
   outcome(&io, MEMORY_CONSOLIDATION_UNDO_BATCH, s_user, batch, 0);
   TEST_ASSERT_EQUAL_INT(MEMORY_CONSOLIDATION_NONE_UNDONE, io.status);
   TEST_ASSERT_EQUAL_INT(0, io.n_undone);
   /* That conversation gone, the add is as the batch left it: undone now. */
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_delete(conv2, s_user));
   outcome(&io, MEMORY_CONSOLIDATION_UNDO_BATCH, s_user, batch, 0);
   TEST_ASSERT_EQUAL_INT(MEMORY_CONSOLIDATION_OK, io.status);
   TEST_ASSERT_EQUAL_INT(1, io.n_undone);
   TEST_ASSERT_EQUAL_INT(0, current(CELLO));
}

void test_an_undo_with_everything_changed_since_is_stale(void) {
   script(NULL);
   const int64_t batch = run(ONE_FACT(CELLO), 0);
   int64_t conv2 = 0;
   conv_db_create(s_user, "Later", &conv2);
   memory_db_fact_provenance_extend(current(CELLO), s_user, conv2, 7, 9);
   memory_consolidation_outcome_t io;
   outcome(&io, MEMORY_CONSOLIDATION_UNDO_OP, s_user, batch, op_of(batch, "added"));
   TEST_ASSERT_EQUAL_INT(MEMORY_CONSOLIDATION_NONE_UNDONE, io.status);
   TEST_ASSERT_EQUAL_STRING("This memory changed since; nothing was undone.", io.error);
}

/* ---- a user can only act on their own batches ---- */

void test_a_user_can_only_act_on_their_own_batches(void) {
   script(NULL);
   const int64_t batch = run(ONE_FACT(CELLO), 0);
   const int64_t added = op_of(batch, "added");
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_NOT_FOUND,
                         memory_db_consolidation_undo_op(s_other_user, batch, added, NULL, NULL));
   memory_consolidation_outcome_t io;
   outcome(&io, MEMORY_CONSOLIDATION_UNDO_BATCH, s_other_user, batch, 0);
   TEST_ASSERT_EQUAL_INT(MEMORY_CONSOLIDATION_ERROR, io.status);
   TEST_ASSERT_EQUAL_STRING("Not found", io.error);
   outcome(&io, MEMORY_CONSOLIDATION_UNDO_BATCH, s_user, batch + 1000, 0);
   TEST_ASSERT_EQUAL_STRING("Not found", io.error); /* missing and foreign alike */
   outcome(&io, MEMORY_CONSOLIDATION_KEEP_OP, s_other_user, batch, added);
   TEST_ASSERT_EQUAL_STRING("Not found", io.error);
   TEST_ASSERT_TRUE(current(CELLO) > 0);
}

void test_an_op_named_with_another_batch_is_refused(void) {
   script(NULL);
   const int64_t first = run(ONE_FACT(CELLO), 0);
   const int64_t second = run(ONE_FACT("Jonathan Smith collects stamps"), 0);
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_NOT_FOUND, undo(second, op_of(first, "added")));
   TEST_ASSERT_TRUE(current(CELLO) > 0);
}

/* ---- Keep: outside text never acts as the user's own word ---- */

static int64_t dropped_batch(int outside) {
   script("{\"ops\": [{\"op\": \"add\", \"c\": \"C1\"}, {\"op\": \"drop\", \"c\": \"C2\"}], "
          "\"finish\": true}");
   return run(TWO_FACTS(CELLO, "Jonathan Smith is visiting Lisbon"), outside);
}

void test_keep_stores_a_dropped_candidate_with_the_batch_taint(void) {
   const int64_t batch = dropped_batch(OUTSIDE_EMAIL);
   const int64_t dropped = op_of(batch, "dropped");
   memory_consolidation_outcome_t io;
   outcome(&io, MEMORY_CONSOLIDATION_KEEP_OP, s_user, batch, dropped);
   TEST_ASSERT_EQUAL_INT(MEMORY_CONSOLIDATION_OK, io.status);
   const int64_t kept = current("Jonathan Smith is visiting Lisbon");
   TEST_ASSERT_TRUE(kept > 0);
   TEST_ASSERT_EQUAL_INT64(kept, io.fact_id);
   TEST_ASSERT_EQUAL_INT(OUTSIDE_EMAIL,
                         q("SELECT outside FROM memory_facts WHERE id = ?1", kept, NULL));
   TEST_ASSERT_EQUAL_STRING("kept", status_of(dropped));
   /* The new op joins the batch, and can be undone. */
   const int64_t added = q("SELECT id FROM memory_consolidation_ops WHERE fact_id = ?1 AND op = "
                           "'added'",
                           kept, NULL);
   TEST_ASSERT_TRUE(added > 0);
   TEST_ASSERT_EQUAL_INT(OUTSIDE_EMAIL, q("SELECT outside FROM memory_consolidation_ops WHERE "
                                          "id = ?1",
                                          added, NULL));
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, undo(batch, added));
   TEST_ASSERT_EQUAL_INT(0, current("Jonathan Smith is visiting Lisbon"));
   /* Kept once: not again. */
   outcome(&io, MEMORY_CONSOLIDATION_KEEP_OP, s_user, batch, dropped);
   TEST_ASSERT_EQUAL_STRING("This one can't be kept.", io.error);
}

void test_keep_refuses_what_the_user_forgot(void) {
   const int64_t batch = dropped_batch(0);
   const int64_t dropped = op_of(batch, "dropped");
   const int64_t gone = stored("Jonathan Smith is visiting Lisbon", "explicit");
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_fact_forget(gone, s_user, NULL));
   /* The forget scrubs the record's rows with its words: record the drop again. */
   const memory_consolidation_op_t op = {
      .batch_id = batch,
      .user_id = s_user,
      .seq = 9,
      .op = "dropped",
      .text = "Jonathan Smith is visiting Lisbon",
      .pre_image = "{\"text\": \"Jonathan Smith is visiting Lisbon\", \"subject\": \"Jonathan "
                   "Smith\"}"
   };
   int64_t again = 0;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_consolidation_op_add(&op, &again));
   (void)dropped;
   memory_consolidation_outcome_t io;
   outcome(&io, MEMORY_CONSOLIDATION_KEEP_OP, s_user, batch, again);
   TEST_ASSERT_EQUAL_INT(MEMORY_CONSOLIDATION_ERROR, io.status);
   TEST_ASSERT_EQUAL_STRING("You asked me to forget this; it stays forgotten.", io.error);
   TEST_ASSERT_EQUAL_INT(0, current("Jonathan Smith is visiting Lisbon"));
   TEST_ASSERT_EQUAL_STRING("applied", status_of(again));
}

void test_keep_takes_an_expired_deferred_candidate(void) {
   script("{\"ops\": [{\"op\": \"add\", \"c\": \"C1\"}, {\"op\": \"defer\", \"c\": \"C2\"}], "
          "\"finish\": true}");
   const int64_t batch = run(TWO_FACTS(CELLO, "Jonathan Smith may move to Lisbon"), 0);
   const int64_t deferred = op_of(batch, "deferred");
   exec("UPDATE memory_consolidation_ops SET created_at = created_at - 40 * 86400 WHERE op = "
        "'deferred'");
   int expired = 0;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_consolidation_expire_deferred(
                                                time(NULL) - 30 * 86400, &expired));
   TEST_ASSERT_EQUAL_INT(1, expired);
   TEST_ASSERT_EQUAL_STRING("expired", status_of(deferred));
   int64_t fact = 0;
   TEST_ASSERT_EQUAL_INT(SUCCESS, memory_consolidate_keep(s_user, batch, deferred, &fact));
   TEST_ASSERT_EQUAL_INT64(current("Jonathan Smith may move to Lisbon"), fact);
   TEST_ASSERT_EQUAL_STRING("kept", status_of(deferred));
}

/* A candidate another conversation set aside, kept from this batch: the op
 * the Keep records names where it was learned, so it can be undone. */
void test_keep_of_another_conversations_candidate_can_be_undone(void) {
   int64_t conv_a = 0;
   conv_db_create(s_user, "A", &conv_a);
   script(NULL);
   const int64_t batch = run(ONE_FACT(CELLO), 0);
   const memory_consolidation_op_t op = {
      .batch_id = batch,
      .user_id = s_user,
      .seq = 9,
      .op = "dropped",
      .source_conversation_id = conv_a,
      .text = "Jonathan Smith is visiting Lisbon",
      .pre_image = "{\"text\": \"Jonathan Smith is visiting Lisbon\", \"subject\": \"Jonathan "
                   "Smith\"}"
   };
   int64_t dropped = 0;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_consolidation_op_add(&op, &dropped));
   int64_t fact = 0;
   TEST_ASSERT_EQUAL_INT(SUCCESS, memory_consolidate_keep(s_user, batch, dropped, &fact));
   TEST_ASSERT_EQUAL_INT64(conv_a, q("SELECT source_conversation_id FROM memory_facts WHERE id = "
                                     "?1",
                                     fact, NULL));
   const int64_t added = q("SELECT id FROM memory_consolidation_ops WHERE fact_id = ?1 AND op = "
                           "'added'",
                           fact, NULL);
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, undo(batch, added));
   TEST_ASSERT_EQUAL_INT(0, current("Jonathan Smith is visiting Lisbon"));
}

/* ---- a forget tells the tabs of every batch its scrub changed ---- */

#define NOTIFIED_MAX 16
static int64_t s_notified[NOTIFIED_MAX];
static memory_consolidation_change_t s_changes[NOTIFIED_MAX];
static int s_n_notified;
static int s_graph_pushes; /* memory_graph_changed_notify calls */

void memory_consolidation_batch_notify(int user_id,
                                       int64_t conversation_id,
                                       int64_t batch_id,
                                       memory_consolidation_change_t change) {
   (void)user_id;
   (void)conversation_id;
   if (s_n_notified < NOTIFIED_MAX) {
      s_changes[s_n_notified] = change;
      s_notified[s_n_notified++] = batch_id;
   }
}

void memory_graph_changed_notify(int user_id) {
   (void)user_id;
   s_graph_pushes++;
}

/* Every notify since the last reset said @p change. */
static bool all_changes(memory_consolidation_change_t change) {
   for (int i = 0; i < s_n_notified; i++) {
      if (s_changes[i] != change) {
         return false;
      }
   }
   return true;
}

static bool notified(int64_t batch_id) {
   for (int i = 0; i < s_n_notified; i++) {
      if (s_notified[i] == batch_id) {
         return true;
      }
   }
   return false;
}

static int64_t batch_with(int64_t conv, const char *op, int64_t fact_id, const char *text) {
   const memory_consolidation_batch_t b = { .user_id = s_user,
                                            .conversation_id = conv,
                                            .path = "agent",
                                            .stop = "finished" };
   int64_t batch = 0;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_consolidation_batch_add(&b, &batch));
   const memory_consolidation_op_t o = { .batch_id = batch,
                                         .user_id = s_user,
                                         .seq = 1,
                                         .op = op,
                                         .fact_id = fact_id,
                                         .text = text };
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_consolidation_op_add(&o, NULL));
   return batch;
}

/* The batches naming the fact, holding a candidate with its words, or set
 * aside by a conversation that taught it: each told once; another, not. */
void test_forget_notifies_every_batch_its_scrub_changed(void) {
   int64_t taught = 0;
   int64_t other = 0;
   conv_db_create(s_user, "Taught", &taught);
   conv_db_create(s_user, "Other", &other);
   const int64_t fact = stored(CELLO, "explicit");
   memory_db_fact_provenance_extend(fact, s_user, taught, 4, 5);
   const int64_t naming = batch_with(s_conv, "added", fact, CELLO);
   const int64_t teaching = batch_with(taught, "dropped", 0, "Jonathan Smith hums");
   const int64_t words = batch_with(other, "deferred", 0, "jonathan smith plays the cello.");
   const int64_t unrelated = batch_with(other, "dropped", 0, "Jonathan Smith hums");
   s_n_notified = 0;
   s_graph_pushes = 0;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_fact_forget(fact, s_user, NULL));
   TEST_ASSERT_TRUE(notified(naming));
   TEST_ASSERT_TRUE(notified(teaching));
   TEST_ASSERT_TRUE(notified(words));
   TEST_ASSERT_FALSE(notified(unrelated));
   TEST_ASSERT_EQUAL_INT(3, s_n_notified);
   TEST_ASSERT_TRUE(all_changes(MEMORY_CONSOLIDATION_FORGOTTEN));
   /* The graph push is the operation's caller's, once (not the store's per batch). */
   TEST_ASSERT_EQUAL_INT(0, s_graph_pushes);
}

/* A conversation forget that trims another batch's preference record tells
 * that batch's tabs (its undo changed). */
void test_conversation_forget_notifies_a_batch_whose_pref_record_it_trims(void) {
   int64_t conv_a = 0;
   int64_t conv_b = 0;
   conv_db_create(s_user, "A", &conv_a);
   conv_db_create(s_user, "B", &conv_b);
   const memory_provenance_t prov_a = { .conv_id = conv_a, .msg_id_start = 2, .msg_id_end = 4 };
   const memory_provenance_t prov_b = { .conv_id = conv_b, .msg_id_start = 5, .msg_id_end = 6 };
   memory_db_pref_upsert(s_user, "coffee", "oat latte", 0.5f, "inferred", &prov_b);
   memory_db_pref_upsert(s_user, "coffee", "oat latte", 0.6f, "inferred", &prov_a);
   script(NULL);
   const int64_t batch = run(PREF_REPLY("oat latte"), 0);
   TEST_ASSERT_TRUE(op_of(batch, "pref_set") > 0);
   s_n_notified = 0;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_conversations_forget(s_user, &conv_a, 1, NULL));
   TEST_ASSERT_TRUE(op_of(batch, "pref_set") > 0); /* trimmed, not removed */
   TEST_ASSERT_TRUE(notified(batch));
}

/* A conversation forget that clears another batch's restatement record (and
 * one that removes it) tells that batch's tabs. */
void test_conversation_forget_notifies_a_batch_whose_reinforce_record_it_changes(void) {
   int64_t c[3]; /* C, A, the batch's */
   convs(c, 3);
   const int64_t fact = stored_in(c[1], CELLO);
   memory_db_fact_provenance_extend(fact, s_user, c[0], 5, 6);
   script(NULL);
   const int64_t batch = run(ONE_FACT(CELLO), 0);
   s_n_notified = 0;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_conversations_forget(s_user, &c[1], 1, NULL));
   TEST_ASSERT_TRUE(notified(batch)); /* cleared */
   s_n_notified = 0;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_conversations_forget(s_user, &c[0], 1, NULL));
   TEST_ASSERT_TRUE(notified(batch)); /* removed */
}

/* A conversation forget removes the conversation's own batches and tells
 * their tabs, so a shown batch and its marker go. */
void test_conversation_forget_notifies_the_batches_it_removes(void) {
   int64_t gone = 0;
   int64_t kept = 0;
   conv_db_create(s_user, "Gone", &gone);
   conv_db_create(s_user, "Kept", &kept);
   const int64_t removed = batch_with(gone, "dropped", 0, "Jonathan Smith hums");
   const int64_t other = batch_with(kept, "dropped", 0, "Jonathan Smith hums");
   s_n_notified = 0;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_conversations_forget(s_user, &gone, 1, NULL));
   TEST_ASSERT_TRUE(notified(removed));
   TEST_ASSERT_FALSE(notified(other));
   memory_consolidation_batch_row_t b;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_NOT_FOUND,
                         memory_db_consolidation_batch_get(s_user, removed, &b));
}

/* A fact forget that sweeps an entity a batch's link names tells that batch. */
void test_forget_notifies_a_batch_whose_link_names_a_swept_entity(void) {
   bool created = false;
   int64_t jon = 0;
   int64_t lisbon = 0;
   memory_db_entity_upsert(s_user, "Jonathan Smith", "person", "jonathan smith", &created, &jon);
   memory_db_entity_upsert(s_user, "Lisbon", "place", "lisbon", &created, &lisbon);
   const int64_t fact = stored("Jonathan Smith visits Lisbon", "explicit");
   memory_db_relation_create(s_user, jon, "visits", lisbon, NULL, fact, 0.9f, 0, 0, NULL);
   int64_t conv_x = 0;
   conv_db_create(s_user, "X", &conv_x);
   const memory_consolidation_batch_t b = { .user_id = s_user,
                                            .conversation_id = conv_x,
                                            .path = "agent",
                                            .stop = "finished" };
   int64_t batch = 0;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_consolidation_batch_add(&b, &batch));
   const memory_consolidation_op_t op = { .batch_id = batch,
                                          .user_id = s_user,
                                          .seq = 1,
                                          .op = "linked",
                                          .entity_id = lisbon,
                                          .other_entity_id = jon };
   int64_t linked = 0;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_consolidation_op_add(&op, &linked));
   s_n_notified = 0;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_fact_forget(fact, s_user, NULL));
   TEST_ASSERT_EQUAL_INT(0, q("SELECT COUNT(*) FROM memory_entities WHERE id = ?1", lisbon, NULL));
   TEST_ASSERT_EQUAL_INT(0, q("SELECT COUNT(*) FROM memory_consolidation_ops WHERE id = ?1", linked,
                              NULL));
   TEST_ASSERT_TRUE(notified(batch));
}

/* An entity deleted (the Graph tab) tells the batch whose link named it. */
void test_entity_delete_notifies_a_batch_whose_link_names_it(void) {
   bool created = false;
   int64_t jon = 0;
   int64_t js = 0;
   memory_db_entity_upsert(s_user, "Jonathan Smith", "person", "jonathan smith", &created, &jon);
   memory_db_entity_upsert(s_user, "J. Smith", "person", "j. smith", &created, &js);
   int64_t batch = 0;
   const memory_consolidation_batch_t b = { .user_id = s_user,
                                            .conversation_id = s_conv,
                                            .path = "agent",
                                            .stop = "finished" };
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_consolidation_batch_add(&b, &batch));
   const memory_consolidation_op_t op = { .batch_id = batch,
                                          .user_id = s_user,
                                          .seq = 1,
                                          .op = "linked",
                                          .entity_id = js,
                                          .other_entity_id = jon };
   int64_t linked = 0;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_consolidation_op_add(&op, &linked));
   s_n_notified = 0;
   s_graph_pushes = 0;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_entity_delete(js, s_user));
   TEST_ASSERT_EQUAL_INT(0, q("SELECT COUNT(*) FROM memory_consolidation_ops WHERE id = ?1", linked,
                              NULL));
   TEST_ASSERT_TRUE(notified(batch));
   TEST_ASSERT_EQUAL_INT(1, s_n_notified);
   TEST_ASSERT_TRUE(all_changes(MEMORY_CONSOLIDATION_DELETED));
   TEST_ASSERT_EQUAL_INT(0, s_graph_pushes); /* the handler's to push */
}

/* A recorded batch is told as recorded, and the graph that memory changed. */
void test_a_recorded_batch_is_told_as_recorded(void) {
   script(NULL);
   s_n_notified = 0;
   s_graph_pushes = 0;
   const int64_t batch = run(ONE_FACT(CELLO), 0);
   TEST_ASSERT_TRUE(notified(batch));
   TEST_ASSERT_TRUE(all_changes(MEMORY_CONSOLIDATION_RECORDED));
   TEST_ASSERT_TRUE(s_graph_pushes >= 1);
}

/* ---- the record: claim, list, caps, prune ---- */

/* A deferred candidate claimed and its row written in one step: a claim that
 * fails writes nothing. */
void test_a_row_taking_up_a_deferred_candidate_is_written_with_its_claim(void) {
   const memory_consolidation_batch_t b = { .user_id = s_user,
                                            .conversation_id = s_conv,
                                            .path = "agent",
                                            .stop = "finished" };
   int64_t batch = 0;
   memory_db_consolidation_batch_add(&b, &batch);
   const memory_consolidation_op_t d = { .batch_id = batch,
                                         .user_id = s_user,
                                         .seq = 1,
                                         .op = "deferred",
                                         .text = "x",
                                         .pre_image = "{}" };
   int64_t d_id = 0;
   memory_db_consolidation_op_add(&d, &d_id);
   memory_consolidation_op_t row = { .batch_id = batch,
                                     .user_id = s_user,
                                     .seq = 2,
                                     .op = "dropped",
                                     .claim_op_id = d_id };
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_consolidation_op_add(&row, NULL));
   TEST_ASSERT_EQUAL_STRING("consumed", status_of(d_id));
   row.seq = 3;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_NOT_FOUND, memory_db_consolidation_op_add(&row, NULL));
   TEST_ASSERT_EQUAL_INT(2, q("SELECT COUNT(*) FROM memory_consolidation_ops WHERE batch_id = ?1",
                              batch, NULL));
}

void test_a_row_quoting_a_private_conversation_is_not_written(void) {
   int64_t conv2 = 0;
   conv_db_create(s_user, "B", &conv2);
   script(NULL);
   const int64_t batch = run(ONE_FACT(CELLO), 0);
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_set_private(conv2, s_user, true, NULL));
   const memory_consolidation_op_t row = { .batch_id = batch,
                                           .user_id = s_user,
                                           .seq = 9,
                                           .op = "dropped",
                                           .text = "quoted",
                                           .source_conversation_id = conv2 };
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_NOT_FOUND, memory_db_consolidation_op_add(&row, NULL));
}

/* A deleted conversation's batches go by cascade, and so do other batches'
 * rows quoting it: the delete reports both, the newest first. */
void test_a_conversation_delete_reports_the_batches_it_took(void) {
   int64_t quoted = 0;
   conv_db_create(s_user, "B", &quoted);
   memory_consolidation_batch_t b = { .user_id = s_user,
                                      .conversation_id = quoted,
                                      .path = "agent",
                                      .stop = "finished" };
   int64_t own = 0, other = 0, untouched = 0;
   memory_db_consolidation_batch_add(&b, &own);
   b.conversation_id = s_conv;
   memory_db_consolidation_batch_add(&b, &other);
   memory_db_consolidation_batch_add(&b, &untouched);
   const memory_consolidation_op_t row = { .batch_id = other,
                                           .user_id = s_user,
                                           .seq = 1,
                                           .op = "dropped",
                                           .text = "quoted",
                                           .source_conversation_id = quoted };
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_consolidation_op_add(&row, NULL));
   conv_db_batches_t gone = { .n = 0 };
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS,
                         conv_db_delete_ex(quoted, s_user, false, CONV_IMAGES_KEEP, NULL, &gone));
   TEST_ASSERT_EQUAL_INT(2, gone.n); /* not the untouched one */
   TEST_ASSERT_EQUAL_INT64(other, gone.ids[0]);
   TEST_ASSERT_EQUAL_INT64(own, gone.ids[1]);
   TEST_ASSERT_EQUAL_INT(s_user, gone.user_id);
   TEST_ASSERT_EQUAL_INT(0, q("SELECT COUNT(*) FROM memory_consolidation_batches WHERE id = ?1",
                              own, NULL));
   TEST_ASSERT_EQUAL_INT(1, q("SELECT COUNT(*) FROM memory_consolidation_batches WHERE id = ?1",
                              untouched, NULL));
}

void test_list_pages_by_batch_id_and_conversation(void) {
   int64_t conv2 = 0;
   conv_db_create(s_user, "B", &conv2);
   int64_t ids[5];
   for (int i = 0; i < 5; i++) {
      const memory_consolidation_batch_t b = { .user_id = s_user,
                                               .conversation_id = i == 2 ? conv2 : s_conv,
                                               .path = "agent",
                                               .stop = "finished" };
      memory_db_consolidation_batch_add(&b, &ids[i]);
   }
   memory_consolidation_batch_row_t rows[3];
   int n = 0;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_consolidation_batches_list(s_user, 0, 0, rows, 3, &n));
   TEST_ASSERT_EQUAL_INT(3, n);
   TEST_ASSERT_EQUAL_INT64(ids[4], rows[0].id);
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_consolidation_batches_list(s_user, 0, rows[2].id, rows, 3, &n));
   TEST_ASSERT_EQUAL_INT(2, n);
   TEST_ASSERT_EQUAL_INT64(ids[1], rows[0].id);
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_consolidation_batches_list(s_user, s_conv, 0, rows, 3, &n));
   TEST_ASSERT_EQUAL_INT(3, n);
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_consolidation_batches_list(s_other_user, 0, 0, rows, 3, &n));
   TEST_ASSERT_EQUAL_INT(0, n);
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_NOT_FOUND,
                         memory_db_consolidation_batch_get(s_other_user, ids[0], &rows[0]));
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_consolidation_conversation_owned(s_user, conv2));
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_NOT_FOUND,
                         memory_db_consolidation_conversation_owned(s_other_user, conv2));
}

static const char *target_status(int64_t batch, const char *op) {
   static char out[12];
   memory_consolidation_op_row_t r[16];
   int n = 0;
   memory_db_consolidation_ops_list(s_user, batch, r, 16, &n);
   out[0] = '\0';
   for (int i = 0; i < n; i++) {
      if (strcmp(r[i].op, op) == 0) {
         safe_strscpy(out, r[i].target_status);
         break;
      }
   }
   memory_db_consolidation_ops_free(r, n);
   return out;
}

void test_target_status_follows_the_counterpart(void) {
   stored("Jonathan Smith lives in Portland", "explicit");
   script("{\"ops\": [{\"op\": \"replace\", \"old\": \"S1\", \"by\": \"C1\"}], \"finish\": true}");
   const int64_t batch = run(ONE_FACT("Jonathan Smith lives in Springfield"), 0);
   TEST_ASSERT_EQUAL_STRING("current", target_status(batch, "replaced"));
   TEST_ASSERT_EQUAL_STRING("", target_status(batch, "added"));
   const int64_t newer = current("Jonathan Smith lives in Springfield");
   const int64_t newest = stored("Jonathan Smith lives in Shelbyville", "explicit");
   memory_db_fact_replace(newer, newest, s_user);
   TEST_ASSERT_EQUAL_STRING("superseded", target_status(batch, "replaced"));
   memory_db_fact_restore(s_user, newer, NULL);
   memory_db_fact_delete(newer, s_user);
   TEST_ASSERT_EQUAL_STRING("gone", target_status(batch, "replaced"));
}

void test_the_record_caps_text_on_a_character_boundary(void) {
   const memory_consolidation_batch_t b = { .user_id = s_user,
                                            .conversation_id = s_conv,
                                            .path = "agent",
                                            .stop = "finished" };
   int64_t batch = 0;
   memory_db_consolidation_batch_add(&b, &batch);
   char text[1201];
   char reason[401];
   text[0] = '\0';
   reason[0] = '\0';
   for (int i = 0; i < 600; i++) {
      strcat(text, "\xc3\xa9"); /* é: two bytes */
   }
   for (int i = 0; i < 200; i++) {
      strcat(reason, "\xc3\xa9");
   }
   const memory_consolidation_op_t op = { .batch_id = batch,
                                          .user_id = s_user,
                                          .seq = 1,
                                          .op = "dropped",
                                          .text = text,
                                          .reason = reason };
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_consolidation_op_add(&op, NULL));
   const int64_t tlen = q("SELECT length(CAST(text AS BLOB)) FROM memory_consolidation_ops WHERE "
                          "batch_id = ?1",
                          batch, NULL);
   const int64_t rlen = q("SELECT length(CAST(reason AS BLOB)) FROM memory_consolidation_ops "
                          "WHERE batch_id = ?1",
                          batch, NULL);
   TEST_ASSERT_TRUE(tlen <= MEMORY_FACT_TEXT_MAX - 1 && tlen % 2 == 0 && tlen > 400);
   TEST_ASSERT_TRUE(rlen <= MEMORY_CONSOLIDATE_REASON_MAX && rlen % 2 == 0 && rlen > 100);
}

void test_prune_removes_old_batches_with_their_ops(void) {
   script(NULL);
   const int64_t batch = run(ONE_FACT(CELLO), 0);
   exec("UPDATE memory_consolidation_batches SET created_at = created_at - 40 * 86400");
   int n = 0;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_consolidation_prune(time(NULL) - 30 * 86400, &n));
   TEST_ASSERT_EQUAL_INT(1, n);
   TEST_ASSERT_EQUAL_INT(0, q("SELECT COUNT(*) FROM memory_consolidation_ops WHERE batch_id = ?1",
                              batch, NULL));
   TEST_ASSERT_TRUE(current(CELLO) > 0); /* the memory stays; only its record goes */
}

/* The ops table's columns and foreign keys, as text. */
static void ops_shape(char *out, size_t size) {
   sqlite3_stmt *st = NULL;
   TEST_ASSERT_EQUAL_INT(
       SQLITE_OK, sqlite3_prepare_v2(
                      s_db.db,
                      "SELECT (SELECT group_concat(name || ':' || type || ':' || \"notnull\" || "
                      "':' || COALESCE(dflt_value, ''), ',') FROM pragma_table_info("
                      "'memory_consolidation_ops')) || '|' || (SELECT group_concat(\"from\" || "
                      "'>' || \"table\" || ':' || on_delete, ',') FROM pragma_foreign_key_list("
                      "'memory_consolidation_ops'))",
                      -1, &st, NULL));
   out[0] = '\0';
   if (sqlite3_step(st) == SQLITE_ROW) {
      snprintf(out, size, "%s", (const char *)sqlite3_column_text(st, 0));
   }
   sqlite3_finalize(st);
}

/* A database that reached v113 before the ops table had its source column
 * gets it by ALTER: the reference still removes a row with its conversation. */
void test_the_altered_source_column_removes_rows_with_their_conversation(void) {
   char path[] = "/tmp/dawn_mco_XXXXXX";
   const int fd = mkstemp(path);
   TEST_ASSERT_TRUE(fd >= 0);
   close(fd);
   auth_db_shutdown();
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_init(path));
   char fresh[2048];
   ops_shape(fresh, sizeof(fresh));
   /* The table as v113 made it: today's DDL without the two later columns. */
   sqlite3_stmt *st = NULL;
   TEST_ASSERT_EQUAL_INT(SQLITE_OK, sqlite3_prepare_v2(s_db.db,
                                                       "SELECT sql FROM sqlite_master WHERE name = "
                                                       "'memory_consolidation_ops'",
                                                       -1, &st, NULL));
   TEST_ASSERT_EQUAL_INT(SQLITE_ROW, sqlite3_step(st));
   char ddl[4096];
   snprintf(ddl, sizeof(ddl), "%s", (const char *)sqlite3_column_text(st, 0));
   sqlite3_finalize(st);
   char *cut = strstr(ddl, ",   " MEMORY_CONSOLIDATION_OPS_SOURCE_COL);
   TEST_ASSERT_NOT_NULL(cut);
   snprintf(cut, sizeof(ddl) - (size_t)(cut - ddl), ")");
   exec("PRAGMA foreign_keys = OFF;"
        "DROP INDEX IF EXISTS idx_mco_source;"
        "ALTER TABLE memory_consolidation_ops RENAME TO mco_new;");
   exec(ddl);
   exec("INSERT INTO memory_consolidation_ops SELECT id, batch_id, user_id, seq, op, fact_id, "
        "other_fact_id, relation_id, entity_id, other_entity_id, link_id, outside, text, "
        "target_text, reason, pre_image, post_image, status, created_at, undone_at FROM mco_new;"
        "DROP TABLE mco_new;"
        "PRAGMA foreign_keys = ON;");
   TEST_ASSERT_EQUAL_INT(0, q("SELECT COUNT(*) FROM pragma_table_info('memory_consolidation_ops') "
                              "WHERE name = 'source_conversation_id'",
                              0, NULL));
   auth_db_shutdown();
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_init(path)); /* the step adds them */
   char migrated[2048];
   ops_shape(migrated, sizeof(migrated));
   TEST_ASSERT_EQUAL_STRING(fresh, migrated); /* as a fresh database has them */
   auth_db_shutdown();
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_init(path)); /* again: nothing changes */
   ops_shape(migrated, sizeof(migrated));
   TEST_ASSERT_EQUAL_STRING(fresh, migrated);
   TEST_ASSERT_EQUAL_INT(1, q("SELECT COUNT(*) FROM pragma_table_info('memory_consolidation_ops') "
                              "WHERE name = 'reason_by'",
                              0, NULL));
   TEST_ASSERT_EQUAL_INT(1, q("SELECT COUNT(*) FROM pragma_foreign_key_list("
                              "'memory_consolidation_ops') WHERE \"from\" = "
                              "'source_conversation_id' AND \"table\" = 'conversations' AND "
                              "on_delete = 'CASCADE'",
                              0, NULL));
   s_user = user_named("jonathan");
   int64_t conv = 0;
   int64_t quoted = 0;
   conv_db_create(s_user, "A", &conv);
   conv_db_create(s_user, "B", &quoted);
   const memory_consolidation_batch_t b = { .user_id = s_user,
                                            .conversation_id = conv,
                                            .path = "agent",
                                            .stop = "finished" };
   int64_t batch = 0;
   memory_db_consolidation_batch_add(&b, &batch);
   const memory_consolidation_op_t op = { .batch_id = batch,
                                          .user_id = s_user,
                                          .seq = 1,
                                          .op = "dropped",
                                          .text = "quoted",
                                          .source_conversation_id = quoted };
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_consolidation_op_add(&op, NULL));
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_delete(quoted, s_user));
   TEST_ASSERT_EQUAL_INT(0, q("SELECT COUNT(*) FROM memory_consolidation_ops WHERE batch_id = ?1",
                              batch, NULL));
   auth_db_shutdown();
   unlink(path);
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_init(":memory:")); /* for tearDown */
}

/* ---- review cases: a later change found, whatever made it ---- */

/* An add a later batch of the same conversation said again: that batch's
 * reinforce would go with it, so the add waits; refused, it is not marked,
 * and once the later batch is undone the same undo goes through. */
void test_an_add_a_later_batch_restated_waits_for_it(void) {
   script(NULL);
   const int64_t b1 = run(ONE_FACT(CELLO), 0);
   const int64_t fact = current(CELLO);
   script(NULL);
   const int64_t b2 = run(ONE_FACT(CELLO), 0);
   TEST_ASSERT_TRUE(op_of(b2, "reinforced") > 0);
   assert_blocked(b1, op_of(b1, "added"), MEMORY_CONSOLIDATION_BLOCKED_LATER);
   memory_consolidation_outcome_t io;
   outcome(&io, MEMORY_CONSOLIDATION_UNDO_OP, s_user, b1, op_of(b1, "added"));
   TEST_ASSERT_EQUAL_INT(MEMORY_CONSOLIDATION_NONE_UNDONE, io.status);
   TEST_ASSERT_EQUAL_INT(1, io.n_blocked);
   TEST_ASSERT_EQUAL_INT(0, io.n_stale);
   TEST_ASSERT_EQUAL_STRING("A later conversation built on this. Undo that one first.", io.error);
   TEST_ASSERT_EQUAL_INT(1, io.n_blocked_by); /* where to go first */
   TEST_ASSERT_EQUAL_INT64(b2, io.blocked_by[0].batch_id);
   TEST_ASSERT_EQUAL_INT64(s_conv, io.blocked_by[0].conversation_id);
   TEST_ASSERT_EQUAL_INT64(fact, current(CELLO));
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, undo(b2, op_of(b2, "reinforced")));
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, undo(b1, op_of(b1, "added")));
   TEST_ASSERT_EQUAL_INT(0, current(CELLO));
}

/* One closed op undone while the value that closed it is current: it waits
 * for that value, so a one-at-a-time relation never gets two open values. */
void test_a_close_undone_beside_the_newer_value_waits(void) {
   blue_relation();
   script(CLOSE_PLAN);
   const int64_t batch = run(GREEN_REPLY, 0);
   assert_blocked(batch, op_of(batch, "closed"), MEMORY_CONSOLIDATION_BLOCKED);
   TEST_ASSERT_EQUAL_INT(1, q("SELECT COUNT(*) FROM memory_relations WHERE relation = ?2 AND "
                              "valid_to IS NULL AND user_id = ?1",
                              s_user, "favorite_color"));
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, undo(batch, op_of(batch, "added")));
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, undo(batch, op_of(batch, "closed")));
}

/* A preference set back to what this batch set: a later batch's value. */
void test_a_preference_a_later_batch_set_again_waits(void) {
   script(NULL);
   const int64_t b1 = run(PREF_REPLY("oat latte"), 0);
   script(NULL);
   run(PREF_REPLY("cortado"), 0);
   script(NULL);
   run(PREF_REPLY("oat latte"), 0);
   assert_blocked(b1, op_of(b1, "pref_set"), MEMORY_CONSOLIDATION_BLOCKED_LATER);
   memory_preference_t p;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_pref_get(s_user, "coffee", &p));
   TEST_ASSERT_EQUAL_STRING("oat latte", p.value);
}

/* Restored and merged into the same fact again outside the record: the
 * batch's merge is undone already; the newer one stands. */
void test_a_merge_restored_and_merged_again_stays(void) {
   const int64_t short_one = stored("Jonathan Smith works at Acme", "explicit");
   script("{\"ops\": [{\"op\": \"merge\", \"from\": \"S1\", \"into\": \"C1\"}], \"finish\": true}");
   const int64_t batch = run(ONE_FACT("Jonathan Smith works at Acme as a senior engineer"), 0);
   const int64_t keeper = superseded_by(short_one);
   TEST_ASSERT_TRUE(keeper > 0);
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_fact_restore(s_user, short_one, NULL));
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_fact_merge(short_one, keeper, s_user));
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, undo(batch, op_of(batch, "merged")));
   TEST_ASSERT_EQUAL_INT64(keeper, superseded_by(short_one));
}

/* Every op changed since: the batch is not undone. */
void test_a_batch_with_every_op_stale_is_not_undone(void) {
   script(NULL);
   const int64_t batch = run(ONE_FACT(CELLO), 0);
   int64_t conv2 = 0;
   conv_db_create(s_user, "Later", &conv2);
   memory_db_fact_provenance_extend(current(CELLO), s_user, conv2, 7, 9);
   memory_consolidation_outcome_t io;
   outcome(&io, MEMORY_CONSOLIDATION_UNDO_BATCH, s_user, batch, 0);
   TEST_ASSERT_EQUAL_INT(MEMORY_CONSOLIDATION_NONE_UNDONE, io.status);
   TEST_ASSERT_EQUAL_INT(0, q("SELECT undone_at IS NOT NULL FROM memory_consolidation_batches "
                              "WHERE id = ?1",
                              batch, NULL));
}

/* A stored fact from another conversation merged into a new candidate, the
 * whole batch undone: the merge takes back the sources it copied, so the
 * add goes too. */
void test_undoing_a_merge_takes_back_the_sources_it_copied(void) {
   int64_t old_conv = 0;
   conv_db_create(s_user, "Older", &old_conv);
   memory_provenance_t prov = { .conv_id = old_conv, .msg_id_start = 1, .msg_id_end = 1 };
   int64_t short_one = 0;
   memory_db_fact_create(s_user, "Jonathan Smith works at Acme", 0.7f, "explicit", &prov,
                         &short_one);
   script("{\"ops\": [{\"op\": \"merge\", \"from\": \"S1\", \"into\": \"C1\"}], \"finish\": true}");
   const int64_t batch = run(ONE_FACT("Jonathan Smith works at Acme as a senior engineer"), 0);
   TEST_ASSERT_TRUE(superseded_by(short_one) > 0);
   memory_consolidation_outcome_t io;
   outcome(&io, MEMORY_CONSOLIDATION_UNDO_BATCH, s_user, batch, 0);
   TEST_ASSERT_EQUAL_INT(MEMORY_CONSOLIDATION_OK, io.status);
   TEST_ASSERT_EQUAL_INT(0, current("Jonathan Smith works at Acme as a senior engineer"));
   TEST_ASSERT_EQUAL_INT(0, superseded_by(short_one));
}

/* ---- the cap ---- */

/* A batch recorded to the cap: the next op isn't written, and the whole
 * batch undoes. */
void test_a_batch_at_the_cap_undoes_fully(void) {
   const memory_consolidation_batch_t b = { .user_id = s_user,
                                            .conversation_id = s_conv,
                                            .path = "agent",
                                            .stop = "finished" };
   int64_t batch = 0;
   memory_db_consolidation_batch_add(&b, &batch);
   for (int i = 0; i < MEMORY_CONSOLIDATION_OPS_MAX; i++) {
      char text[64];
      snprintf(text, sizeof(text), "Jonathan Smith owns book %d", i);
      const int64_t fact = stored(text, "inferred");
      char post[160];
      snprintf(post, sizeof(post), "{\"text\": \"%s\", \"superseded_by\": null}", text);
      const memory_consolidation_op_t op = { .batch_id = batch,
                                             .user_id = s_user,
                                             .seq = i + 1,
                                             .op = "added",
                                             .fact_id = fact,
                                             .text = text,
                                             .post_image = post };
      TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_consolidation_op_add(&op, NULL));
   }
   const memory_consolidation_op_t over = { .batch_id = batch,
                                            .user_id = s_user,
                                            .seq = 999,
                                            .op = "dropped",
                                            .text = "over" };
   TEST_ASSERT_EQUAL_INT(MEMORY_CONSOLIDATION_FULL, memory_db_consolidation_op_add(&over, NULL));
   memory_consolidation_outcome_t io;
   outcome(&io, MEMORY_CONSOLIDATION_UNDO_BATCH, s_user, batch, 0);
   TEST_ASSERT_EQUAL_INT(MEMORY_CONSOLIDATION_OK, io.status);
   TEST_ASSERT_EQUAL_INT(MEMORY_CONSOLIDATION_OPS_MAX, io.n_undone);
   TEST_ASSERT_EQUAL_INT(0,
                         q("SELECT COUNT(*) FROM memory_facts WHERE user_id = ?1", s_user, NULL));
}

/* A Keep whose record is refused (the batch full) leaves no fact behind. */
void test_a_keep_its_record_refused_stores_nothing(void) {
   const int64_t batch = dropped_batch(0);
   const int64_t dropped = op_of(batch, "dropped");
   const int have = (int)q("SELECT COUNT(*) FROM memory_consolidation_ops WHERE batch_id = ?1",
                           batch, NULL);
   for (int i = have; i < MEMORY_CONSOLIDATION_OPS_MAX; i++) {
      const memory_consolidation_op_t pad = { .batch_id = batch,
                                              .user_id = s_user,
                                              .seq = 100 + i,
                                              .op = "dropped",
                                              .text = "pad" };
      memory_db_consolidation_op_add(&pad, NULL);
   }
   memory_consolidation_outcome_t io;
   outcome(&io, MEMORY_CONSOLIDATION_KEEP_OP, s_user, batch, dropped);
   TEST_ASSERT_EQUAL_INT(MEMORY_CONSOLIDATION_ERROR, io.status);
   TEST_ASSERT_EQUAL_STRING("This batch is full; nothing more can be kept from it.", io.error);
   TEST_ASSERT_EQUAL_INT(0, current("Jonathan Smith is visiting Lisbon"));
   TEST_ASSERT_EQUAL_STRING("applied", status_of(dropped));
}

/* ---- who wrote the reason; what a delete or privacy removes ---- */

void test_the_record_says_who_wrote_each_reason(void) {
   const int64_t old = stored("Jonathan Smith lives in Portland", "explicit");
   (void)old;
   script("{\"ops\": [{\"op\": \"replace\", \"old\": \"S1\", \"by\": \"C1\", \"reason\": \"he "
          "moved\"}], \"finish\": true}");
   const int64_t batch = run(ONE_FACT("Jonathan Smith lives in Springfield"), 0);
   TEST_ASSERT_EQUAL_INT(1, q("SELECT COUNT(*) FROM memory_consolidation_ops WHERE batch_id = ?1 "
                              "AND op = 'replaced' AND reason_by = 'model'",
                              batch, NULL));
   script(NULL);
   const int64_t triaged = run(ONE_FACT(CELLO), 0);
   TEST_ASSERT_EQUAL_INT(1, q("SELECT COUNT(*) FROM memory_consolidation_ops WHERE batch_id = ?1 "
                              "AND op = 'added' AND reason_by = 'dawn'",
                              triaged, NULL));
}

void test_deleting_a_preference_removes_its_record_rows(void) {
   script(NULL);
   const int64_t batch = run(PREF_REPLY("oat latte"), 0);
   TEST_ASSERT_TRUE(op_of(batch, "pref_set") > 0);
   s_n_notified = 0;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_pref_delete(s_user, "coffee"));
   TEST_ASSERT_EQUAL_INT(0, op_of(batch, "pref_set"));
   TEST_ASSERT_TRUE(notified(batch)); /* its tabs no longer show the value */
   TEST_ASSERT_TRUE(all_changes(MEMORY_CONSOLIDATION_DELETED));
}

void test_a_private_conversations_batch_is_not_listed(void) {
   script(NULL);
   const int64_t batch = run(ONE_FACT(CELLO), 0);
   exec("UPDATE conversations SET is_private = 1");
   memory_consolidation_batch_row_t row;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_NOT_FOUND,
                         memory_db_consolidation_batch_get(s_user, batch, &row));
   int n = 0;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_consolidation_batches_list(s_user, 0, 0, &row, 1, &n));
   TEST_ASSERT_EQUAL_INT(0, n);
}

/* ---- second review cases ---- */

/* A later batch's restatement refused while a still later one stood: it
 * still counts for the add, and once the last is undone it goes, then the
 * add.  A refusal never ends what can be undone. */
void test_a_refused_restatement_is_undone_once_its_blocker_is(void) {
   script(NULL);
   const int64_t b1 = run(ONE_FACT(CELLO), 0);
   script(NULL);
   const int64_t b2 = run(ONE_FACT(CELLO), 0);
   script(NULL);
   const int64_t b3 = run(ONE_FACT(CELLO), 0);
   assert_blocked(b2, op_of(b2, "reinforced"), MEMORY_CONSOLIDATION_BLOCKED_LATER);
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, undo(b3, op_of(b3, "reinforced")));
   assert_blocked(b1, op_of(b1, "added"), MEMORY_CONSOLIDATION_BLOCKED_LATER);
   TEST_ASSERT_TRUE(current(CELLO) > 0);
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, undo(b2, op_of(b2, "reinforced")));
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, undo(b1, op_of(b1, "added")));
   TEST_ASSERT_EQUAL_INT(0, current(CELLO));
}

/* A merge outside any batch made the keeper tainted: undoing the batch's
 * earlier merge leaves the keeper's kind as it is. */
void test_undoing_a_merge_leaves_the_keepers_taint(void) {
   const int64_t s1 = stored("Jonathan Smith works at Acme", "explicit");
   script("{\"ops\": [{\"op\": \"merge\", \"from\": \"S1\", \"into\": \"C1\"}], \"finish\": true}");
   const int64_t b1 = run(ONE_FACT("Jonathan Smith works at Acme as a senior engineer"), 0);
   const int64_t keeper = superseded_by(s1);
   TEST_ASSERT_TRUE(keeper > 0);
   const int64_t s2 = stored("Jonathan Smith is employed at Acme", "explicit");
   exec("UPDATE memory_facts SET outside = 3 WHERE fact_text = 'Jonathan Smith is employed at "
        "Acme'");
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_fact_merge(s2, keeper, s_user));
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, undo(b1, op_of(b1, "merged")));
   TEST_ASSERT_EQUAL_INT(3, q("SELECT outside FROM memory_facts WHERE id = ?1", keeper, NULL));
}

/* A later batch restated the fact a merge kept: the merge waits for it (its
 * undo would take that batch's source with it). */
void test_a_merge_whose_keeper_a_later_batch_restated_waits(void) {
   int64_t old_conv = 0;
   conv_db_create(s_user, "Older", &old_conv);
   memory_provenance_t prov = { .conv_id = old_conv, .msg_id_start = 1, .msg_id_end = 1 };
   int64_t s1 = 0;
   memory_db_fact_create(s_user, "Jonathan Smith works at Acme", 0.7f, "explicit", &prov, &s1);
   script("{\"ops\": [{\"op\": \"merge\", \"from\": \"S1\", \"into\": \"C1\"}], \"finish\": true}");
   const int64_t b1 = run(ONE_FACT("Jonathan Smith works at Acme as a senior engineer"), 0);
   const int64_t keeper = superseded_by(s1);
   TEST_ASSERT_TRUE(keeper > 0);
   const int64_t main_conv = s_conv;
   s_conv = old_conv;
   script(NULL);
   const int64_t b2 = run(ONE_FACT("Jonathan Smith works at Acme as a senior engineer"), 0);
   s_conv = main_conv;
   TEST_ASSERT_TRUE(op_of(b2, "reinforced") > 0);
   assert_blocked(b1, op_of(b1, "merged"), MEMORY_CONSOLIDATION_BLOCKED_LATER);
   TEST_ASSERT_EQUAL_INT(1, (int)q("SELECT COUNT(*) FROM memory_fact_sources WHERE fact_id = ?1 "
                                   "AND conversation_id = (SELECT id FROM conversations WHERE "
                                   "title = 'Older')",
                                   keeper, NULL));
}

/* A batch whose record fills up: nothing past the cap is applied without its
 * row, and it stops as full. */
void test_a_batch_that_fills_its_record_stops_cleanly(void) {
   strbuf_t reply;
   strbuf_init(&reply, 64 * 1024);
   strbuf_append(&reply, "{\"facts\": [");
   for (int i = 0; i < 300; i++) {
      strbuf_appendf(&reply,
                     "%s{\"text\": \"Jonathan Smith owns rare item number %d\", "
                     "\"subject\": \"Jonathan Smith\"}",
                     i ? ", " : "", i);
   }
   strbuf_append(&reply, "]}");
   TEST_ASSERT_FALSE(strbuf_oom(&reply));
   script(NULL);
   const int64_t batch = run(strbuf_str(&reply), 0);
   strbuf_free(&reply);
   TEST_ASSERT_EQUAL_INT(MEMORY_CONSOLIDATION_OPS_MAX,
                         (int)q("SELECT COUNT(*) FROM memory_consolidation_ops WHERE batch_id = ?1",
                                batch, NULL));
   TEST_ASSERT_EQUAL_INT(1, q("SELECT stop = 'full' AND path = 'agent_partial' FROM "
                              "memory_consolidation_batches WHERE id = ?1",
                              batch, NULL));
   /* Every fact stored has its row. */
   TEST_ASSERT_EQUAL_INT(q("SELECT COUNT(*) FROM memory_consolidation_ops WHERE batch_id = ?1 AND "
                           "op = 'added' AND status = 'applied'",
                           batch, NULL),
                         q("SELECT COUNT(*) FROM memory_facts WHERE user_id = ?1", s_user, NULL));
}

/* Keep of a text a current fact already says: the op kept, that fact named,
 * nothing reinforced. */
void test_keeping_what_is_already_stored_only_marks_it_kept(void) {
   const int64_t batch = dropped_batch(0);
   const int64_t dropped = op_of(batch, "dropped");
   const int64_t same = stored("Jonathan Smith is visiting Lisbon", "inferred");
   const int64_t rows_before = q("SELECT COUNT(*) FROM memory_consolidation_ops WHERE batch_id = "
                                 "?1",
                                 batch, NULL);
   memory_consolidation_outcome_t io;
   outcome(&io, MEMORY_CONSOLIDATION_KEEP_OP, s_user, batch, dropped);
   TEST_ASSERT_EQUAL_INT(MEMORY_CONSOLIDATION_OK, io.status);
   TEST_ASSERT_EQUAL_INT64(same, io.fact_id);
   TEST_ASSERT_EQUAL_STRING("kept", status_of(dropped));
   TEST_ASSERT_EQUAL_INT64(rows_before, q("SELECT COUNT(*) FROM memory_consolidation_ops WHERE "
                                          "batch_id = ?1",
                                          batch, NULL));
   TEST_ASSERT_EQUAL_INT(1, q("SELECT ABS(confidence - 0.7) < 0.001 FROM memory_facts WHERE id = "
                              "?1",
                              same, NULL));
}

/* Undoing an add keeps an entity a later batch linked as another's alias. */
void test_an_add_undo_keeps_an_entity_linked_as_an_alias(void) {
   script(NULL);
   const int64_t batch = run(ONE_FACT(CELLO), 0);
   const int64_t jon = q("SELECT subject_entity_id FROM memory_facts WHERE id = ?1", current(CELLO),
                         NULL);
   TEST_ASSERT_TRUE(jon > 0);
   bool created = false;
   int64_t other = 0;
   memory_db_entity_upsert(s_user, "J. Smith", "person", "j. smith", &created, &other);
   int64_t link = 0;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_entity_alias_link(s_user, jon, other, "soft",
                                                                        "test", 0.9f, NULL, &link));
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, undo(batch, op_of(batch, "added")));
   TEST_ASSERT_EQUAL_INT(1, q("SELECT COUNT(*) FROM memory_entities WHERE id = ?1", jon, NULL));
}

/* Two candidates of one batch restating one fact, one making it told: the
 * first undone alone waits for the second (whose work stays); the whole
 * batch, the last first, undoes both. */
#define TOLD_THEN_SAID                                                                    \
   "{\"facts\": [{\"text\": \"" CELLO "\", \"subject\": \"Jonathan Smith\", \"source\": " \
   "\"explicit\"}, {\"text\": \"Jonathan Smith plays cello\", \"subject\": \"Jonathan "   \
   "Smith\"}]}"

static int64_t told_then_said(int64_t *first, int64_t *second) {
   const int64_t fact = stored(CELLO, "inferred");
   script("{\"ops\": [{\"op\": \"merge\", \"from\": \"C1\", \"into\": \"S1\"}], \"finish\": "
          "true}");
   const int64_t batch = run(TOLD_THEN_SAID, 0);
   *first = op_of(batch, "reinforced");
   *second = q("SELECT id FROM memory_consolidation_ops WHERE batch_id = ?1 AND op = "
               "'reinforced' AND id != (SELECT MIN(id) FROM memory_consolidation_ops WHERE "
               "batch_id = ?1 AND op = 'reinforced')",
               batch, NULL);
   TEST_ASSERT_TRUE(*first > 0 && *second > 0);
   TEST_ASSERT_EQUAL_INT(1, q("SELECT source = 'explicit' FROM memory_facts WHERE id = ?1", fact,
                              NULL));
   return batch;
}

void test_an_op_undone_alone_sees_its_batchs_later_restatement(void) {
   int64_t first = 0;
   int64_t second = 0;
   const int64_t batch = told_then_said(&first, &second);
   assert_blocked(batch, first, MEMORY_CONSOLIDATION_BLOCKED);
   TEST_ASSERT_EQUAL_STRING("applied", status_of(second));
   TEST_ASSERT_EQUAL_INT(1, q("SELECT source = 'explicit' FROM memory_facts WHERE id = ?1",
                              current(CELLO), NULL));
}

void test_a_whole_batch_undo_takes_back_two_restatements_of_one_fact(void) {
   int64_t first = 0;
   int64_t second = 0;
   const int64_t batch = told_then_said(&first, &second);
   memory_consolidation_outcome_t io;
   outcome(&io, MEMORY_CONSOLIDATION_UNDO_BATCH, s_user, batch, 0);
   TEST_ASSERT_EQUAL_INT(MEMORY_CONSOLIDATION_OK, io.status);
   TEST_ASSERT_EQUAL_INT(2, io.n_undone);
   TEST_ASSERT_EQUAL_STRING("undone", status_of(first));
   TEST_ASSERT_EQUAL_STRING("undone", status_of(second));
   TEST_ASSERT_EQUAL_INT(1, q("SELECT source = 'inferred' AND ABS(confidence - 0.7) < 0.001 FROM "
                              "memory_facts WHERE id = ?1",
                              current(CELLO), NULL));
}

/* A Keep after the whole batch was undone: the batch reads as undone no more,
 * the kept fact's undo takes it out, and then the batch is undone again. */
void test_a_keep_after_undo_all_is_undone_alone(void) {
   const int64_t batch = dropped_batch(0);
   const int64_t dropped = op_of(batch, "dropped");
   memory_consolidation_outcome_t io;
   outcome(&io, MEMORY_CONSOLIDATION_UNDO_BATCH, s_user, batch, 0);
   TEST_ASSERT_EQUAL_INT(MEMORY_CONSOLIDATION_OK, io.status);
   TEST_ASSERT_EQUAL_INT(1, q("SELECT undone_at IS NOT NULL FROM memory_consolidation_batches "
                              "WHERE id = ?1",
                              batch, NULL));
   outcome(&io, MEMORY_CONSOLIDATION_KEEP_OP, s_user, batch, dropped);
   TEST_ASSERT_EQUAL_INT(MEMORY_CONSOLIDATION_OK, io.status);
   TEST_ASSERT_EQUAL_INT(1, q("SELECT undone_at IS NULL FROM memory_consolidation_batches "
                              "WHERE id = ?1",
                              batch, NULL));
   const int64_t added = q("SELECT id FROM memory_consolidation_ops WHERE fact_id = ?1 AND op = "
                           "'added'",
                           io.fact_id, NULL);
   TEST_ASSERT_TRUE(added > 0);
   outcome(&io, MEMORY_CONSOLIDATION_UNDO_BATCH, s_user, batch, 0);
   TEST_ASSERT_EQUAL_INT(MEMORY_CONSOLIDATION_OK, io.status);
   TEST_ASSERT_EQUAL_INT(1, io.n_undone);
   TEST_ASSERT_EQUAL_INT64(added, io.undone[0]);
   TEST_ASSERT_EQUAL_INT(0, current("Jonathan Smith is visiting Lisbon"));
   TEST_ASSERT_EQUAL_INT(1, q("SELECT undone_at IS NOT NULL FROM memory_consolidation_batches "
                              "WHERE id = ?1",
                              batch, NULL));
   /* The decision stays as made: kept once, not again. */
   TEST_ASSERT_EQUAL_STRING("kept", status_of(dropped));
   outcome(&io, MEMORY_CONSOLIDATION_KEEP_OP, s_user, batch, dropped);
   TEST_ASSERT_EQUAL_STRING("This one can't be kept.", io.error);
}

/* A Keep that adds an unrelated fact doesn't make the batch's earlier add
 * stale. */
void test_a_keep_of_an_unrelated_fact_leaves_the_earlier_add_undoable(void) {
   const int64_t batch = dropped_batch(0);
   const int64_t added = op_of(batch, "added");
   memory_consolidation_outcome_t io;
   outcome(&io, MEMORY_CONSOLIDATION_KEEP_OP, s_user, batch, op_of(batch, "dropped"));
   TEST_ASSERT_EQUAL_INT(MEMORY_CONSOLIDATION_OK, io.status);
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, undo(batch, added));
   TEST_ASSERT_EQUAL_INT(0, current(CELLO));
   TEST_ASSERT_TRUE(current("Jonathan Smith is visiting Lisbon") > 0);
}

/* An add and the close it made: the add undone alone, then the close. */
void test_an_add_undone_alone_then_the_close_it_made(void) {
   const int64_t blue = blue_relation();
   script(CLOSE_PLAN);
   const int64_t batch = run(GREEN_REPLY, 0);
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, undo(batch, op_of(batch, "added")));
   TEST_ASSERT_EQUAL_INT(0, current("Jonathan Smith's favorite color is green"));
   TEST_ASSERT_EQUAL_INT(1, q("SELECT valid_to IS NOT NULL FROM memory_relations WHERE id = ?1",
                              blue, NULL));
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, undo(batch, op_of(batch, "closed")));
   TEST_ASSERT_EQUAL_INT(1, q("SELECT valid_to IS NULL FROM memory_relations WHERE id = ?1", blue,
                              NULL));
   TEST_ASSERT_EQUAL_INT(1, q("SELECT undone_at IS NOT NULL FROM memory_consolidation_batches "
                              "WHERE id = ?1",
                              batch, NULL));
}


#define CELLO_REL(text)                                                                     \
   "{\"facts\": [{\"text\": \"" text "\", \"subject\": \"Jonathan Smith\", \"relations\": " \
   "[{\"subject\": \"Jonathan Smith\", \"predicate\": \"plays\", \"object\": \"cello\"}]}]}"

static int64_t plays_relations(void) {
   return q("SELECT COUNT(*) FROM memory_relations WHERE user_id = ?1 AND relation = 'plays'",
            s_user, NULL);
}

/* A restatement's batch, then another conversation's batch teaching @p later. */
static int64_t restated_then_taught(const char *later, int64_t *batch) {
   stored(CELLO, "inferred");
   script(NULL);
   *batch = run(CELLO_REL(CELLO), 0);
   const int64_t rein = op_of(*batch, "reinforced");
   TEST_ASSERT_TRUE(rein > 0);
   const int64_t first = s_conv;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_create(s_user, "C", &s_conv));
   script(NULL);
   run(later, 0);
   s_conv = first;
   TEST_ASSERT_EQUAL_INT(1, plays_relations());
   return rein;
}

/* Another conversation mentioning the relation through another fact makes the
 * earlier restatement's undo stale. */
void test_cross_batch_undo_keeps_a_relation_taught_later(void) {
   int64_t batch = 0;
   const int64_t rein = restated_then_taught(
       CELLO_REL("Jonathan Smith practices cello every evening"), &batch);
   assert_stale(batch, rein);
   TEST_ASSERT_EQUAL_INT(1, plays_relations());
}

/* Another conversation restating the fact and its relation: the earlier
 * restatement's undo waits for that one. */
void test_cross_batch_undo_keeps_a_relation_restated_later(void) {
   int64_t batch = 0;
   const int64_t rein = restated_then_taught(CELLO_REL(CELLO), &batch);
   assert_blocked(batch, rein, MEMORY_CONSOLIDATION_BLOCKED_LATER);
   TEST_ASSERT_EQUAL_INT(1, plays_relations());
}

/* Restored from the Merged list: the merge reads as undone (its effect is
 * gone), and undoing it again changes nothing. */
void test_a_merge_restored_since_reads_undone(void) {
   const int64_t short_one = stored("Jonathan Smith works at Acme", "explicit");
   script("{\"ops\": [{\"op\": \"merge\", \"from\": \"S1\", \"into\": \"C1\"}], \"finish\": true}");
   const int64_t batch = run(ONE_FACT("Jonathan Smith works at Acme as a senior engineer"), 0);
   const int64_t merged = op_of(batch, "merged");
   s_n_notified = 0;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_fact_restore(s_user, short_one, NULL));
   TEST_ASSERT_EQUAL_STRING("undone", status_of(merged));
   TEST_ASSERT_TRUE(notified(batch)); /* its tabs redraw the row */
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, undo(batch, merged));
   TEST_ASSERT_EQUAL_INT(0, superseded_by(short_one));
}

#define MERGE_INTO_NEW \
   "{\"ops\": [{\"op\": \"merge\", \"from\": \"S1\", \"into\": \"C1\"}], \"finish\": true}"
#define ACME "Jonathan Smith works at Acme"
#define ACME_SENIOR "Jonathan Smith works at Acme as a senior engineer"

/* A fact of another conversation merged into a fact this batch adds: the
 * panel's one row for the add.  *merged: the merge's op. */
static int64_t added_with_merge(int64_t *short_one, int64_t *merged) {
   int64_t older = 0;
   conv_db_create(s_user, "Older", &older);
   *short_one = stored_in(older, ACME);
   script(MERGE_INTO_NEW);
   const int64_t batch = run(ONE_FACT(ACME_SENIOR), 0);
   *merged = op_of(batch, "merged");
   TEST_ASSERT_TRUE(*merged > 0);
   TEST_ASSERT_EQUAL_INT64(current(ACME_SENIOR), superseded_by(*short_one));
   return batch;
}

/* Undo on the add takes back the merge into it first, in one step. */
void test_undoing_an_add_takes_back_the_merge_into_it(void) {
   int64_t short_one = 0;
   int64_t merged = 0;
   const int64_t batch = added_with_merge(&short_one, &merged);
   const int64_t added = op_of(batch, "added");
   memory_consolidation_outcome_t io;
   outcome(&io, MEMORY_CONSOLIDATION_UNDO_OP, s_user, batch, added);
   TEST_ASSERT_EQUAL_INT(MEMORY_CONSOLIDATION_OK, io.status);
   TEST_ASSERT_EQUAL_INT(2, io.n_undone);
   TEST_ASSERT_EQUAL_INT64(merged, io.undone[0]);
   TEST_ASSERT_EQUAL_INT64(added, io.undone[1]);
   TEST_ASSERT_EQUAL_INT(0, current(ACME_SENIOR));
   TEST_ASSERT_EQUAL_INT64(short_one, current(ACME));
   TEST_ASSERT_EQUAL_STRING("undone", status_of(merged));
   TEST_ASSERT_EQUAL_STRING("undone", status_of(added));
}

/* The same for a replace by the added value. */
void test_undoing_an_add_takes_back_the_replace_by_it(void) {
   const int64_t old = stored("Jonathan Smith lives in Portland", "explicit");
   script("{\"ops\": [{\"op\": \"replace\", \"old\": \"S1\", \"by\": \"C1\"}], \"finish\": true}");
   const int64_t batch = run(ONE_FACT("Jonathan Smith lives in Springfield"), 0);
   TEST_ASSERT_TRUE(superseded_by(old) > 0);
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, undo(batch, op_of(batch, "added")));
   TEST_ASSERT_EQUAL_INT(0, current("Jonathan Smith lives in Springfield"));
   TEST_ASSERT_EQUAL_INT(0, superseded_by(old));
   TEST_ASSERT_EQUAL_STRING("undone", status_of(op_of(batch, "replaced")));
}

#define REPLACE_BLUE \
   "{\"ops\": [{\"op\": \"replace\", \"old\": \"S1\", \"by\": \"C1\"}], \"finish\": true}"

/* A value with a one-at-a-time relation replaced by an added value with its
 * own: the old relation closed by the new fact.  *blue: the old relation. */
static int64_t green_replaces_blue(int64_t *blue) {
   *blue = blue_relation();
   script(REPLACE_BLUE);
   const int64_t batch = run(GREEN_REPLY, 0);
   TEST_ASSERT_EQUAL_INT(1, q("SELECT valid_to IS NOT NULL FROM memory_relations WHERE id = ?1",
                              *blue, NULL));
   return batch;
}

/* Blue current again with its relation open; green and its relation gone. */
static void assert_blue_back(int64_t blue) {
   TEST_ASSERT_TRUE(current("Jonathan Smith's favorite color is blue") > 0);
   TEST_ASSERT_EQUAL_INT(1, q("SELECT valid_to IS NULL AND closed_by_fact_id IS NULL FROM "
                              "memory_relations WHERE id = ?1",
                              blue, NULL));
   TEST_ASSERT_EQUAL_INT(0, current("Jonathan Smith's favorite color is green"));
   TEST_ASSERT_EQUAL_INT(0, q("SELECT COUNT(*) FROM memory_relations WHERE object_value = "
                              "'green'",
                              0, NULL));
}

/* Undo on the add takes the replace with it: the old value's relation, kept
 * closed while the new one was open, opens once that is gone. */
void test_undoing_an_add_reopens_the_relation_its_replace_closed(void) {
   int64_t blue = 0;
   const int64_t batch = green_replaces_blue(&blue);
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, undo(batch, op_of(batch, "added")));
   TEST_ASSERT_EQUAL_STRING("undone", status_of(op_of(batch, "replaced")));
   assert_blue_back(blue);
}

void test_undo_all_reopens_the_relation_a_replace_closed(void) {
   int64_t blue = 0;
   const int64_t batch = green_replaces_blue(&blue);
   memory_consolidation_outcome_t io;
   outcome(&io, MEMORY_CONSOLIDATION_UNDO_BATCH, s_user, batch, 0);
   TEST_ASSERT_EQUAL_INT(MEMORY_CONSOLIDATION_OK, io.status);
   assert_blue_back(blue);
}

/* An add and the close it made, all undone at once: the add leaves the close
 * to its own op, which reopens the relation and reads undone. */
void test_undo_all_of_an_add_and_its_close_reopens_through_the_close(void) {
   const int64_t blue = blue_relation();
   script(CLOSE_PLAN);
   const int64_t batch = run(GREEN_REPLY, 0);
   const int64_t closed = op_of(batch, "closed");
   memory_consolidation_outcome_t io;
   outcome(&io, MEMORY_CONSOLIDATION_UNDO_BATCH, s_user, batch, 0);
   TEST_ASSERT_EQUAL_INT(MEMORY_CONSOLIDATION_OK, io.status);
   TEST_ASSERT_EQUAL_INT(0, current("Jonathan Smith's favorite color is green"));
   TEST_ASSERT_EQUAL_INT(1, q("SELECT valid_to IS NULL FROM memory_relations WHERE id = ?1", blue,
                              NULL));
   TEST_ASSERT_EQUAL_STRING("undone", status_of(closed));
}

/* The replace undone alone first: the relation stays closed beside the new
 * value's, and opens when the add is undone later. */
void test_undoing_the_replace_then_the_add_reopens_the_relation(void) {
   int64_t blue = 0;
   const int64_t batch = green_replaces_blue(&blue);
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, undo(batch, op_of(batch, "replaced")));
   TEST_ASSERT_EQUAL_INT(1, q("SELECT valid_to IS NOT NULL FROM memory_relations WHERE id = ?1",
                              blue, NULL));
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, undo(batch, op_of(batch, "added")));
   assert_blue_back(blue);
}

/* The same for a restatement with a stored duplicate merged into it. */
void test_undoing_a_reinforce_takes_back_the_merge_into_it(void) {
   const int64_t fact = stored(ACME, "inferred");
   const int64_t dup = stored("Jonathan Smith is employed at Acme", "inferred");
   script("{\"ops\": [{\"op\": \"merge\", \"from\": \"C1\", \"into\": \"S1\"}, {\"op\": "
          "\"merge\", \"from\": \"S2\", \"into\": \"S1\"}], \"finish\": true}");
   const int64_t batch = run(ONE_FACT("Jonathan Smith works at Acme, he said"), 0);
   const int64_t rein = op_of(batch, "reinforced");
   TEST_ASSERT_TRUE(rein > 0);
   TEST_ASSERT_EQUAL_INT64(fact, superseded_by(dup));
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, undo(batch, rein));
   TEST_ASSERT_EQUAL_INT(0, superseded_by(dup));
   TEST_ASSERT_EQUAL_STRING("undone", status_of(op_of(batch, "merged")));
   TEST_ASSERT_EQUAL_INT64(fact, current(ACME));
}

/* The merge into the add restored from the Merged list: what it gave the
 * add goes with it, so Undo on the add works. */
void test_restoring_the_merged_fact_frees_the_add(void) {
   int64_t short_one = 0;
   int64_t merged = 0;
   const int64_t batch = added_with_merge(&short_one, &merged);
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_fact_restore(s_user, short_one, NULL));
   TEST_ASSERT_EQUAL_STRING("undone", status_of(merged));
   TEST_ASSERT_EQUAL_INT(0, q("SELECT COUNT(*) FROM memory_fact_sources WHERE fact_id = ?1 AND "
                              "conversation_id = (SELECT id FROM conversations WHERE title = "
                              "'Older')",
                              current(ACME_SENIOR), NULL)); /* the source it gave goes back */
   const int64_t added = op_of(batch, "added");
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, undo(batch, added));
   TEST_ASSERT_EQUAL_INT(0, current(ACME_SENIOR));
   TEST_ASSERT_EQUAL_INT64(short_one, current(ACME));
   TEST_ASSERT_EQUAL_INT(1, q("SELECT undone_at IS NOT NULL FROM memory_consolidation_batches "
                              "WHERE id = ?1",
                              batch, NULL));
}

/* A merge restored from the Merged list after a later batch restated the
 * fact kept from the merged fact's conversation: the merge reads undone, the
 * fact kept keeps its sources while that batch stands, and once its
 * restatement is undone the add is undone too (its own merge explains the
 * source left). */
void test_restoring_a_merge_a_later_batch_built_on_keeps_the_source(void) {
   int64_t short_one = 0;
   int64_t merged = 0;
   const int64_t b1 = added_with_merge(&short_one, &merged);
   const int64_t keeper = current(ACME_SENIOR);
   const int64_t main_conv = s_conv;
   s_conv = q("SELECT id FROM conversations WHERE title = 'Older'", 0, NULL);
   script(NULL);
   const int64_t b2 = run(ONE_FACT(ACME_SENIOR), 0);
   s_conv = main_conv;
   TEST_ASSERT_TRUE(op_of(b2, "reinforced") > 0);
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_fact_restore(s_user, short_one, NULL));
   TEST_ASSERT_EQUAL_STRING("undone", status_of(merged));
   TEST_ASSERT_EQUAL_INT(1, q("SELECT COUNT(*) FROM memory_fact_sources WHERE fact_id = ?1 AND "
                              "conversation_id = (SELECT id FROM conversations WHERE title = "
                              "'Older')",
                              keeper, NULL));
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, undo(b2, op_of(b2, "reinforced")));
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, undo(b1, op_of(b1, "added")));
   TEST_ASSERT_EQUAL_INT(0, current(ACME_SENIOR));
}

/* The same, a conversation no merge of the batch recorded teaching the fact
 * kept since: the add's undo still finds it changed. */
void test_restoring_a_merge_then_an_unrecorded_source_keeps_the_add(void) {
   int64_t short_one = 0;
   int64_t merged = 0;
   const int64_t b1 = added_with_merge(&short_one, &merged);
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_fact_restore(s_user, short_one, NULL));
   int64_t stray = 0;
   conv_db_create(s_user, "Stray", &stray);
   memory_db_fact_provenance_extend(current(ACME_SENIOR), s_user, stray, 7, 9);
   assert_stale(b1, op_of(b1, "added"));
   TEST_ASSERT_TRUE(current(ACME_SENIOR) > 0);
}

/* Five later batches of five conversations restated the fact kept, the
 * merged fact's conversation the last: a restore takes none of its sources. */
void test_restoring_a_merge_five_later_batches_built_on_keeps_every_source(void) {
   int64_t short_one = 0;
   int64_t merged = 0;
   added_with_merge(&short_one, &merged);
   const int64_t keeper = current(ACME_SENIOR);
   const int64_t main_conv = s_conv;
   static const char *const TITLES[] = { "Later 1", "Later 2", "Later 3", "Later 4" };
   for (int i = 0; i < 5; i++) {
      if (i < 4) {
         conv_db_create(s_user, TITLES[i], &s_conv);
      } else {
         s_conv = q("SELECT id FROM conversations WHERE title = 'Older'", 0, NULL);
      }
      script(NULL);
      TEST_ASSERT_TRUE(op_of(run(ONE_FACT(ACME_SENIOR), 0), "reinforced") > 0);
   }
   s_conv = main_conv;
   static const char *const SOURCES = "SELECT COUNT(*) FROM memory_fact_sources WHERE fact_id = ?1";
   const int before = (int)q(SOURCES, keeper, NULL);
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_fact_restore(s_user, short_one, NULL));
   TEST_ASSERT_EQUAL_STRING("undone", status_of(merged));
   TEST_ASSERT_EQUAL_INT(before, q(SOURCES, keeper, NULL));
   TEST_ASSERT_EQUAL_INT(1, q("SELECT COUNT(*) FROM memory_fact_sources WHERE fact_id = ?1 AND "
                              "conversation_id = (SELECT id FROM conversations WHERE title = "
                              "'Older')",
                              keeper, NULL));
}

/* A restatement whose batch also merged a fact of another conversation into
 * it, that merge restored while a later batch stands on the fact: once the
 * later batch is undone, the restatement's undo goes through (its own merge
 * explains the source left). */
void test_restoring_a_merge_into_a_restatement_leaves_it_undoable(void) {
   int64_t older = 0;
   conv_db_create(s_user, "Older", &older);
   const int64_t fact = stored(ACME, "inferred");
   const int64_t dup = stored_in(older, "Jonathan Smith is employed at Acme");
   script("{\"ops\": [{\"op\": \"merge\", \"from\": \"C1\", \"into\": \"S1\"}, {\"op\": "
          "\"merge\", \"from\": \"S2\", \"into\": \"S1\"}], \"finish\": true}");
   const int64_t b1 = run(ONE_FACT("Jonathan Smith works at Acme, he said"), 0);
   TEST_ASSERT_EQUAL_INT64(fact, superseded_by(dup));
   const int64_t main_conv = s_conv;
   conv_db_create(s_user, "Third", &s_conv);
   script(NULL);
   const int64_t b2 = run(ONE_FACT(ACME), 0);
   s_conv = main_conv;
   TEST_ASSERT_TRUE(op_of(b2, "reinforced") > 0);
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_fact_restore(s_user, dup, NULL));
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, undo(b2, op_of(b2, "reinforced")));
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, undo(b1, op_of(b1, "reinforced")));
}

/* Fact @p id left with no live source: no source rows, no own conversation. */
static void unsource(int64_t id) {
   char sql[160];
   snprintf(sql, sizeof(sql),
            "DELETE FROM memory_fact_sources WHERE fact_id = %lld; UPDATE memory_facts SET "
            "source_conversation_id = NULL WHERE id = %lld",
            (long long)id, (long long)id);
   exec(sql);
}

/* A fact with no live source merged into an add marks the fact kept learned
 * outside any conversation; that merge restored while a later batch stands
 * leaves the mark, and the add's undo still goes through once the later
 * batch is undone (its own merge explains the mark). */
void test_restoring_a_sourceless_merge_a_later_batch_built_on_frees_the_add(void) {
   int64_t older = 0;
   conv_db_create(s_user, "Older", &older);
   const int64_t short_one = stored_in(older, ACME);
   unsource(short_one);
   script(MERGE_INTO_NEW);
   const int64_t b1 = run(ONE_FACT(ACME_SENIOR), 0);
   const int64_t keeper = current(ACME_SENIOR);
   TEST_ASSERT_EQUAL_INT64(keeper, superseded_by(short_one));
   TEST_ASSERT_EQUAL_INT(1, q("SELECT origin_unsourced FROM memory_facts WHERE id = ?1", keeper,
                              NULL));
   const int64_t main_conv = s_conv;
   conv_db_create(s_user, "Third", &s_conv);
   script(NULL);
   const int64_t b2 = run(ONE_FACT(ACME_SENIOR), 0);
   s_conv = main_conv;
   TEST_ASSERT_TRUE(op_of(b2, "reinforced") > 0);
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_fact_restore(s_user, short_one, NULL));
   TEST_ASSERT_EQUAL_INT(1, q("SELECT origin_unsourced FROM memory_facts WHERE id = ?1", keeper,
                              NULL));
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, undo(b2, op_of(b2, "reinforced")));
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, undo(b1, op_of(b1, "added")));
   TEST_ASSERT_EQUAL_INT(0, current(ACME_SENIOR));
}

/* The same for a restatement its batch recorded before merging a fact with
 * no live source into it. */
void test_restoring_a_sourceless_merge_into_a_restatement_leaves_it_undoable(void) {
   const int64_t fact = stored(ACME, "inferred");
   const int64_t dup = stored("Jonathan Smith is employed at Acme", "inferred");
   unsource(dup);
   script("{\"ops\": [{\"op\": \"merge\", \"from\": \"C1\", \"into\": \"S1\"}, {\"op\": "
          "\"merge\", \"from\": \"S2\", \"into\": \"S1\"}], \"finish\": true}");
   const int64_t b1 = run(ONE_FACT("Jonathan Smith works at Acme, he said"), 0);
   TEST_ASSERT_EQUAL_INT64(fact, superseded_by(dup));
   TEST_ASSERT_EQUAL_INT(1,
                         q("SELECT origin_unsourced FROM memory_facts WHERE id = ?1", fact, NULL));
   const int64_t main_conv = s_conv;
   conv_db_create(s_user, "Third", &s_conv);
   script(NULL);
   const int64_t b2 = run(ONE_FACT(ACME), 0);
   s_conv = main_conv;
   TEST_ASSERT_TRUE(op_of(b2, "reinforced") > 0);
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_fact_restore(s_user, dup, NULL));
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, undo(b2, op_of(b2, "reinforced")));
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, undo(b1, op_of(b1, "reinforced")));
}

/* Learned outside any conversation since, no merge of the batch behind it:
 * the add's undo finds it changed. */
void test_stale_added_learned_unsourced_since(void) {
   script(NULL);
   const int64_t batch = run(ONE_FACT(CELLO), 0);
   exec("UPDATE memory_facts SET origin_unsourced = 1");
   assert_stale(batch, op_of(batch, "added"));
   TEST_ASSERT_TRUE(current(CELLO) > 0);
}

/* Undo all of an add and the close it made, the add held by a later batch's
 * restatement: the close stays too (else two values would be current), and
 * both are reported as waiting. */
void test_undo_all_keeps_a_close_while_its_value_stays(void) {
   const int64_t blue = blue_relation();
   script(CLOSE_PLAN);
   const int64_t batch = run(GREEN_REPLY, 0);
   script(NULL);
   const int64_t b2 = run(GREEN_REPLY, 0);
   TEST_ASSERT_TRUE(op_of(b2, "reinforced") > 0);
   memory_consolidation_outcome_t io;
   outcome(&io, MEMORY_CONSOLIDATION_UNDO_BATCH, s_user, batch, 0);
   TEST_ASSERT_EQUAL_INT(MEMORY_CONSOLIDATION_NONE_UNDONE, io.status);
   TEST_ASSERT_EQUAL_INT(0, io.n_undone);
   TEST_ASSERT_EQUAL_INT(2, io.n_blocked);
   TEST_ASSERT_EQUAL_INT64(op_of(batch, "closed"), io.blocked[1]);
   TEST_ASSERT_EQUAL_STRING("applied", status_of(op_of(batch, "closed")));
   TEST_ASSERT_EQUAL_INT(1, q("SELECT valid_to IS NOT NULL FROM memory_relations WHERE id = ?1",
                              blue, NULL));
   TEST_ASSERT_TRUE(current("Jonathan Smith's favorite color is green") > 0);
}

#define GREEN_AGAIN                                                                        \
   "{\"facts\": [{\"text\": \"Jonathan Smith likes green best now\", \"subject\": "        \
   "\"Jonathan Smith\", \"relations\": [{\"subject\": \"Jonathan Smith\", \"predicate\": " \
   "\"favorite_color\", \"object\": \"green\"}]}]}"

/* A relation closed by a fact stored before the batch: that fact stays
 * current for good, so it never holds the close's undo back. */
static int64_t closed_by_stored(int64_t *blue) {
   *blue = blue_relation();
   const int64_t green = stored("Jonathan Smith's favorite color is green", "explicit");
   script("{\"ops\": [{\"op\": \"drop\", \"c\": \"C1\"}, {\"op\": \"close_relation\", "
          "\"r\": \"R1\", \"valid_to\": \"2026-10-01\", \"by\": \"S1\"}], \"finish\": true}");
   const int64_t batch = run(GREEN_AGAIN, 0);
   const int64_t closed = op_of(batch, "closed");
   TEST_ASSERT_TRUE(closed > 0);
   TEST_ASSERT_EQUAL_INT64(green, q("SELECT other_fact_id FROM memory_consolidation_ops WHERE id "
                                    "= ?1",
                                    closed, NULL));
   return batch;
}

void test_a_close_by_a_fact_stored_before_is_undone(void) {
   int64_t blue = 0;
   const int64_t batch = closed_by_stored(&blue);
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, undo(batch, op_of(batch, "closed")));
   TEST_ASSERT_EQUAL_INT(1, q("SELECT valid_to IS NULL FROM memory_relations WHERE id = ?1", blue,
                              NULL));
}

void test_undo_all_reopens_a_close_by_a_fact_stored_before(void) {
   int64_t blue = 0;
   const int64_t batch = closed_by_stored(&blue);
   memory_consolidation_outcome_t io;
   outcome(&io, MEMORY_CONSOLIDATION_UNDO_BATCH, s_user, batch, 0);
   TEST_ASSERT_EQUAL_INT(MEMORY_CONSOLIDATION_OK, io.status);
   TEST_ASSERT_EQUAL_INT(0, io.n_blocked);
   TEST_ASSERT_EQUAL_INT(1, q("SELECT valid_to IS NULL FROM memory_relations WHERE id = ?1", blue,
                              NULL));
}

/* A merge restored from the Merged list after a batch of a third
 * conversation restated the fact kept: its sources are left while that batch
 * stands, and once the restatement is undone the add is undone too. */
void test_restoring_a_merge_a_third_conversation_built_on_frees_the_add(void) {
   int64_t short_one = 0;
   int64_t merged = 0;
   const int64_t b1 = added_with_merge(&short_one, &merged);
   const int64_t keeper = current(ACME_SENIOR);
   const int64_t main_conv = s_conv;
   int64_t third = 0;
   conv_db_create(s_user, "Third", &third);
   s_conv = third;
   script(NULL);
   const int64_t b2 = run(ONE_FACT(ACME_SENIOR), 0);
   s_conv = main_conv;
   TEST_ASSERT_TRUE(op_of(b2, "reinforced") > 0);
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_fact_restore(s_user, short_one, NULL));
   TEST_ASSERT_EQUAL_STRING("undone", status_of(merged));
   TEST_ASSERT_EQUAL_INT(1, q("SELECT COUNT(*) FROM memory_fact_sources WHERE fact_id = ?1 AND "
                              "conversation_id = (SELECT id FROM conversations WHERE title = "
                              "'Older')",
                              keeper, NULL));
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, undo(b2, op_of(b2, "reinforced")));
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, undo(b1, op_of(b1, "added")));
   TEST_ASSERT_EQUAL_INT(0, current(ACME_SENIOR));
}

/* Two stored facts of two conversations merged into one add: the first
 * merge restored while the later one stands leaves the fact kept as it is,
 * and Undo on the add then takes back the later merge and the add. */
void test_restoring_a_merge_its_own_batch_built_on_leaves_the_add_undoable(void) {
   int64_t older = 0;
   int64_t other = 0;
   conv_db_create(s_user, "Older", &older);
   conv_db_create(s_user, "Other", &other);
   stored_in(older, ACME);
   stored_in(other, "Jonathan Smith is employed at Acme");
   script("{\"ops\": [{\"op\": \"merge\", \"from\": \"S1\", \"into\": \"C1\"}, {\"op\": "
          "\"merge\", \"from\": \"S2\", \"into\": \"C1\"}], \"finish\": true}");
   const int64_t batch = run(ONE_FACT(ACME_SENIOR), 0);
   TEST_ASSERT_EQUAL_INT(2, q("SELECT COUNT(*) FROM memory_consolidation_ops WHERE batch_id = ?1 "
                              "AND op = 'merged' AND status = 'applied'",
                              batch, NULL));
   const int64_t first = op_of(batch, "merged");
   const int64_t fact = q("SELECT fact_id FROM memory_consolidation_ops WHERE id = ?1", first,
                          NULL);
   /* The fact kept holds the first merged fact's conversation as a source. */
   static const char *const COPIED =
       "SELECT COUNT(*) FROM memory_fact_sources s JOIN memory_consolidation_ops o ON o.id = ?1 "
       "JOIN memory_facts f ON f.id = o.fact_id WHERE s.fact_id = o.other_fact_id AND "
       "s.conversation_id = f.source_conversation_id";
   TEST_ASSERT_EQUAL_INT(1, q(COPIED, first, NULL));
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_fact_restore(s_user, fact, NULL));
   TEST_ASSERT_EQUAL_STRING("undone", status_of(first));
   TEST_ASSERT_EQUAL_INT(1, q(COPIED, first, NULL));
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, undo(batch, op_of(batch, "added")));
   TEST_ASSERT_EQUAL_INT(0, current(ACME_SENIOR));
}

/* Undo all with one op really changed since: the rest goes, the add the
 * changed merge sits on stays unmarked, and each is counted as what it is. */
void test_undo_all_marks_only_what_changed(void) {
   int64_t older = 0;
   conv_db_create(s_user, "Older", &older);
   const int64_t short_one = stored_in(older, ACME);
   script("{\"ops\": [{\"op\": \"merge\", \"from\": \"S1\", \"into\": \"C1\"}, {\"op\": "
          "\"add\", \"c\": \"C2\"}], \"finish\": true}");
   const int64_t batch = run(TWO_FACTS(ACME_SENIOR, CELLO), 0);
   const int64_t merged = op_of(batch, "merged");
   const int64_t added = q("SELECT id FROM memory_consolidation_ops WHERE fact_id = ?1 AND op = "
                           "'added'",
                           current(ACME_SENIOR), NULL);
   TEST_ASSERT_EQUAL_INT64(current(ACME_SENIOR), superseded_by(short_one));
   TEST_ASSERT_TRUE(merged > 0 && added > 0);
   /* Restored and retired again since (its own time): really changed. */
   exec("UPDATE memory_facts SET superseded_at = superseded_at + 1 WHERE superseded_by IS NOT "
        "NULL");
   memory_consolidation_outcome_t io;
   outcome(&io, MEMORY_CONSOLIDATION_UNDO_BATCH, s_user, batch, 0);
   TEST_ASSERT_EQUAL_INT(MEMORY_CONSOLIDATION_PARTIAL, io.status);
   TEST_ASSERT_EQUAL_INT(1, io.n_undone); /* the cello */
   TEST_ASSERT_EQUAL_INT(1, io.n_stale);
   TEST_ASSERT_EQUAL_INT64(merged, io.stale[0]);
   TEST_ASSERT_EQUAL_INT(1, io.n_blocked);
   TEST_ASSERT_EQUAL_INT64(added, io.blocked[0]);
   TEST_ASSERT_EQUAL_STRING("stale", status_of(merged));
   TEST_ASSERT_EQUAL_STRING("applied", status_of(added));
   TEST_ASSERT_EQUAL_INT(0, current(CELLO));
   TEST_ASSERT_TRUE(current(ACME_SENIOR) > 0);
}

/* The plans: one conversation's batches through idx_mcb_conv; a later change
 * on a fact through the fact indexes. */
static void plan_uses(const char *sql, const char *index) {
   char buf[2048];
   snprintf(buf, sizeof(buf), "EXPLAIN QUERY PLAN %s", sql);
   sqlite3_stmt *st = NULL;
   TEST_ASSERT_EQUAL_INT(SQLITE_OK, sqlite3_prepare_v2(s_db.db, buf, -1, &st, NULL));
   bool found = false;
   while (sqlite3_step(st) == SQLITE_ROW) {
      found = found || strstr((const char *)sqlite3_column_text(st, 3), index) != NULL;
   }
   sqlite3_finalize(st);
   TEST_ASSERT_TRUE_MESSAGE(found, index);
}

void test_the_record_queries_use_their_indexes(void) {
   /* 400 batches over 40 conversations. */
   int64_t first = 0;
   for (int i = 0; i < 40; i++) {
      int64_t c = 0;
      conv_db_create(s_user, "C", &c);
      first = first ? first : c;
   }
   char sql[512];
   snprintf(sql, sizeof(sql),
            "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 400) INSERT "
            "INTO memory_consolidation_batches (user_id, conversation_id, path, stop, created_at) "
            "SELECT %d, %lld + i %% 40, 'agent', 'finished', i FROM n; ANALYZE;",
            s_user, (long long)first);
   exec(sql);
   plan_uses("SELECT id FROM memory_consolidation_batches WHERE conversation_id = ?2 AND "
             "+user_id = ?1 AND (?3 = 0 OR id < ?3) ORDER BY id DESC LIMIT ?4",
             "idx_mcb_conv");
   plan_uses("SELECT 1 FROM memory_consolidation_ops l WHERE l.user_id = ?1 AND l.fact_id IN (?4, "
             "?8) AND l.id > ?2",
             "idx_mco_fact");
   plan_uses("SELECT 1 FROM memory_consolidation_ops l WHERE l.user_id = ?1 AND l.other_fact_id IN "
             "(?4, ?8) AND l.id > ?2",
             "idx_mco_other");
   plan_uses("SELECT 1 FROM memory_consolidation_ops l WHERE l.user_id = ?1 AND l.relation_id = ?5 "
             "AND l.id > ?2",
             "idx_mco_rel");
}

/* ---- a relation stated twice in one batch is one mention ---- */

#define PLAYS_CELLO                                                                           \
   "\"relations\": [{\"subject\": \"Jonathan Smith\", \"predicate\": \"plays\", \"object\": " \
   "\"cello\"}]"
#define TWO_CELLO_FACTS(a, b)                                                             \
   "{\"facts\": [{\"text\": \"" a "\", \"subject\": \"Jonathan Smith\", \"expires_at\": " \
   "\"2099-01-01\", " PLAYS_CELLO "}, {\"text\": \"" b                                    \
   "\", \"subject\": \"Jonathan Smith\", " PLAYS_CELLO "}]}"
#define CELLO_EVENINGS "Jonathan Smith plays the cello every evening"
#define CELLO_WEEKENDS "Jonathan Smith practices cello on weekends"

static int64_t plays_mentions(void) {
   return q("SELECT mention_count FROM memory_relations WHERE user_id = ?1 AND relation = 'plays'",
            s_user, NULL);
}

/* A stored fact restated by one candidate, a new fact added by another, both
 * stating the same relation: one mention, and both ops undo. */
static int64_t reinforced_and_added(int64_t *fact) {
   g_config.memory.expire_enabled = true;
   int64_t ids[2];
   convs(ids, 2);
   *fact = stored_in(ids[0], CELLO);
   script("{\"ops\": [{\"op\": \"merge\", \"c\": \"C1\", \"into\": \"S1\"}, {\"op\": \"add\", "
          "\"c\": \"C2\"}], \"finish\": true}");
   const int64_t batch = run(TWO_CELLO_FACTS(CELLO_EVENINGS, CELLO_WEEKENDS), 0);
   TEST_ASSERT_TRUE(op_of(batch, "reinforced") > 0 && op_of(batch, "added") > 0);
   TEST_ASSERT_EQUAL_INT(1, plays_relations());
   TEST_ASSERT_EQUAL_INT(1, plays_mentions());
   TEST_ASSERT_EQUAL_INT(1, q("SELECT COUNT(*) FROM memory_relations WHERE fact_id = ?1", *fact,
                              NULL));
   return batch;
}

void test_undo_all_of_a_reinforce_and_an_add_stating_one_relation(void) {
   int64_t fact = 0;
   const int64_t batch = reinforced_and_added(&fact);
   memory_consolidation_outcome_t io;
   outcome(&io, MEMORY_CONSOLIDATION_UNDO_BATCH, s_user, batch, 0);
   TEST_ASSERT_EQUAL_INT(MEMORY_CONSOLIDATION_OK, io.status);
   TEST_ASSERT_EQUAL_INT(0, io.n_stale);
   TEST_ASSERT_EQUAL_INT(0, plays_relations());
   TEST_ASSERT_EQUAL_INT(0, current(CELLO_WEEKENDS));
   TEST_ASSERT_EQUAL_INT64(fact, current(CELLO));
   TEST_ASSERT_EQUAL_INT(1, q("SELECT expires_at IS NULL AND subject_entity_id IS NULL AND "
                              "source = 'inferred' AND ABS(confidence - 0.7) < 0.001 FROM "
                              "memory_facts WHERE id = ?1",
                              fact, NULL));
   char conv[24];
   snprintf(conv, sizeof(conv), "%lld", (long long)s_conv);
   TEST_ASSERT_EQUAL_INT(1, q("SELECT source_msg_id_end = 3 AND source_conversation_id != "
                              "CAST(?2 AS INTEGER) FROM memory_facts WHERE id = ?1",
                              fact, conv));
   TEST_ASSERT_EQUAL_INT(1, q("SELECT COUNT(*) FROM memory_fact_sources WHERE fact_id = ?1", fact,
                              NULL));
}

void test_undo_of_a_reinforce_whose_relation_a_later_add_stated(void) {
   int64_t fact = 0;
   const int64_t batch = reinforced_and_added(&fact);
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, undo(batch, op_of(batch, "reinforced")));
   TEST_ASSERT_EQUAL_INT(0,
                         q("SELECT COUNT(*) FROM memory_relations WHERE fact_id = ?1", fact, NULL));
   TEST_ASSERT_TRUE(current(CELLO_WEEKENDS) > 0);
   /* The relation was the reinforce's: it goes with it, as it does with the
    * first of two adds that state one. */
   TEST_ASSERT_EQUAL_INT(0, plays_relations());
}

/* Two adds stating one relation: one mention, owned by the first; undoing the
 * second leaves it. */
void test_two_adds_stating_one_relation_are_one_mention(void) {
   script("{\"ops\": [{\"op\": \"add\", \"c\": \"C1\"}, {\"op\": \"add\", \"c\": \"C2\"}], "
          "\"finish\": true}");
   const int64_t batch = run(TWO_CELLO_FACTS(CELLO_EVENINGS, CELLO_WEEKENDS), 0);
   TEST_ASSERT_EQUAL_INT(1, plays_relations());
   TEST_ASSERT_EQUAL_INT(1, plays_mentions());
   const int64_t first_fact = current(CELLO_EVENINGS);
   const int64_t second_fact = current(CELLO_WEEKENDS);
   TEST_ASSERT_TRUE(first_fact > 0 && second_fact > 0);
   TEST_ASSERT_EQUAL_INT(1, q("SELECT COUNT(*) FROM memory_relations WHERE fact_id = ?1",
                              first_fact, NULL));
   const int64_t second_op = q("SELECT id FROM memory_consolidation_ops WHERE op = 'added' AND "
                               "fact_id = ?1",
                               second_fact, NULL);
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, undo(batch, second_op));
   TEST_ASSERT_EQUAL_INT(0, current(CELLO_WEEKENDS));
   TEST_ASSERT_EQUAL_INT(1, plays_relations());
   TEST_ASSERT_EQUAL_INT(1, plays_mentions());
}

int main(void) {
   UNITY_BEGIN();
   RUN_TEST(test_undo_added_deletes_the_fact_and_is_idempotent);
   RUN_TEST(test_undo_reinforced_puts_back_what_the_restatement_set);
   RUN_TEST(test_undo_planned_reinforce_puts_back_what_the_restatement_set);
   RUN_TEST(test_undo_merged_restores_the_duplicate);
   RUN_TEST(test_undo_replaced_restores_the_old_value);
   RUN_TEST(test_undo_whole_batch_reopens_a_closed_relation);
   RUN_TEST(test_undo_linked_splits_the_entities);
   RUN_TEST(test_undo_pref_set_removes_a_new_preference);
   RUN_TEST(test_undo_pref_set_puts_the_old_value_back);
   RUN_TEST(test_undo_pref_set_puts_the_old_source_back);
   RUN_TEST(test_undo_pref_after_forgetting_the_old_values_conversation);
   RUN_TEST(test_undo_created_pref_drops_its_sources);
   RUN_TEST(test_undo_pref_old_pre_image);
   RUN_TEST(test_undo_pref_reinforcement);
   RUN_TEST(test_undo_pref_reinforcement_after_forgetting_one_source);
   RUN_TEST(test_undo_pref_restores_count_and_updated_at);
   RUN_TEST(test_undo_pref_after_deleting_the_old_values_conversation);
   RUN_TEST(test_stale_pref_another_conversation_taught_it);
   RUN_TEST(test_stale_pref_learned_unsourced_since);
   RUN_TEST(test_undo_pref_after_forget_then_delete_last_source);
   RUN_TEST(test_stale_pref_old_source_reteaches_new_value);
   RUN_TEST(test_stale_added_another_conversation_taught_it);
   RUN_TEST(test_stale_added_something_since_merged_into_it);
   RUN_TEST(test_stale_reinforced_made_told_since);
   RUN_TEST(test_stale_reinforced_confirmed_outside_the_record_since);
   RUN_TEST(test_undo_reinforced_takes_back_a_relation_created_closed);
   RUN_TEST(test_undo_reinforced_after_forgetting_the_old_source);
   RUN_TEST(test_undo_reinforced_after_deleting_the_old_source);
   RUN_TEST(test_undo_reinforced_after_forgetting_both_teachers);
   RUN_TEST(test_undo_reinforced_after_forgetting_one_teacher_and_deleting_the_other);
   RUN_TEST(test_stale_reinforced_after_forgetting_the_old_source_with_a_later_teacher);
   RUN_TEST(test_stale_reinforced_learned_unsourced_since);
   RUN_TEST(test_a_preference_a_later_batch_restated_waits);
   RUN_TEST(test_a_merge_restored_since_reads_undone);
   RUN_TEST(test_a_replace_restored_and_replaced_again_stays);
   RUN_TEST(test_stale_closed_reopened_since);
   RUN_TEST(test_stale_linked_unlinked_since);
   RUN_TEST(test_stale_pref_set_changed_since);
   RUN_TEST(test_whole_batch_undo_partial_lists_the_stale_ops);
   RUN_TEST(test_an_undo_with_everything_changed_since_is_stale);
   RUN_TEST(test_a_user_can_only_act_on_their_own_batches);
   RUN_TEST(test_an_op_named_with_another_batch_is_refused);
   RUN_TEST(test_keep_stores_a_dropped_candidate_with_the_batch_taint);
   RUN_TEST(test_keep_refuses_what_the_user_forgot);
   RUN_TEST(test_keep_takes_an_expired_deferred_candidate);
   RUN_TEST(test_keep_of_another_conversations_candidate_can_be_undone);
   RUN_TEST(test_forget_notifies_every_batch_its_scrub_changed);
   RUN_TEST(test_conversation_forget_notifies_a_batch_whose_pref_record_it_trims);
   RUN_TEST(test_conversation_forget_notifies_a_batch_whose_reinforce_record_it_changes);
   RUN_TEST(test_conversation_forget_notifies_the_batches_it_removes);
   RUN_TEST(test_forget_notifies_a_batch_whose_link_names_a_swept_entity);
   RUN_TEST(test_entity_delete_notifies_a_batch_whose_link_names_it);
   RUN_TEST(test_a_recorded_batch_is_told_as_recorded);
   RUN_TEST(test_a_row_taking_up_a_deferred_candidate_is_written_with_its_claim);
   RUN_TEST(test_a_row_quoting_a_private_conversation_is_not_written);
   RUN_TEST(test_a_conversation_delete_reports_the_batches_it_took);
   RUN_TEST(test_list_pages_by_batch_id_and_conversation);
   RUN_TEST(test_target_status_follows_the_counterpart);
   RUN_TEST(test_the_record_caps_text_on_a_character_boundary);
   RUN_TEST(test_prune_removes_old_batches_with_their_ops);
   RUN_TEST(test_the_altered_source_column_removes_rows_with_their_conversation);
   RUN_TEST(test_an_add_a_later_batch_restated_waits_for_it);
   RUN_TEST(test_a_close_undone_beside_the_newer_value_waits);
   RUN_TEST(test_a_preference_a_later_batch_set_again_waits);
   RUN_TEST(test_a_merge_restored_and_merged_again_stays);
   RUN_TEST(test_a_batch_with_every_op_stale_is_not_undone);
   RUN_TEST(test_undoing_a_merge_takes_back_the_sources_it_copied);
   RUN_TEST(test_a_batch_at_the_cap_undoes_fully);
   RUN_TEST(test_a_keep_its_record_refused_stores_nothing);
   RUN_TEST(test_the_record_says_who_wrote_each_reason);
   RUN_TEST(test_deleting_a_preference_removes_its_record_rows);
   RUN_TEST(test_a_private_conversations_batch_is_not_listed);
   RUN_TEST(test_a_refused_restatement_is_undone_once_its_blocker_is);
   RUN_TEST(test_undoing_a_merge_leaves_the_keepers_taint);
   RUN_TEST(test_a_merge_whose_keeper_a_later_batch_restated_waits);
   RUN_TEST(test_a_batch_that_fills_its_record_stops_cleanly);
   RUN_TEST(test_keeping_what_is_already_stored_only_marks_it_kept);
   RUN_TEST(test_an_add_undo_keeps_an_entity_linked_as_an_alias);
   RUN_TEST(test_an_op_undone_alone_sees_its_batchs_later_restatement);
   RUN_TEST(test_a_whole_batch_undo_takes_back_two_restatements_of_one_fact);
   RUN_TEST(test_a_keep_of_an_unrelated_fact_leaves_the_earlier_add_undoable);
   RUN_TEST(test_a_keep_after_undo_all_is_undone_alone);
   RUN_TEST(test_an_add_undone_alone_then_the_close_it_made);
   RUN_TEST(test_cross_batch_undo_keeps_a_relation_taught_later);
   RUN_TEST(test_cross_batch_undo_keeps_a_relation_restated_later);
   RUN_TEST(test_the_record_queries_use_their_indexes);
   RUN_TEST(test_forget_keeps_the_subject_a_pre_image_holds);
   RUN_TEST(test_undoing_an_add_takes_back_the_merge_into_it);
   RUN_TEST(test_undoing_an_add_takes_back_the_replace_by_it);
   RUN_TEST(test_undoing_an_add_reopens_the_relation_its_replace_closed);
   RUN_TEST(test_undo_all_reopens_the_relation_a_replace_closed);
   RUN_TEST(test_undo_all_of_an_add_and_its_close_reopens_through_the_close);
   RUN_TEST(test_undoing_the_replace_then_the_add_reopens_the_relation);
   RUN_TEST(test_undoing_a_reinforce_takes_back_the_merge_into_it);
   RUN_TEST(test_restoring_the_merged_fact_frees_the_add);
   RUN_TEST(test_restoring_a_merge_a_later_batch_built_on_keeps_the_source);
   RUN_TEST(test_restoring_a_merge_then_an_unrecorded_source_keeps_the_add);
   RUN_TEST(test_restoring_a_merge_five_later_batches_built_on_keeps_every_source);
   RUN_TEST(test_restoring_a_merge_into_a_restatement_leaves_it_undoable);
   RUN_TEST(test_restoring_a_sourceless_merge_a_later_batch_built_on_frees_the_add);
   RUN_TEST(test_restoring_a_sourceless_merge_into_a_restatement_leaves_it_undoable);
   RUN_TEST(test_stale_added_learned_unsourced_since);
   RUN_TEST(test_undo_all_keeps_a_close_while_its_value_stays);
   RUN_TEST(test_a_close_by_a_fact_stored_before_is_undone);
   RUN_TEST(test_undo_all_reopens_a_close_by_a_fact_stored_before);
   RUN_TEST(test_restoring_a_merge_a_third_conversation_built_on_frees_the_add);
   RUN_TEST(test_restoring_a_merge_its_own_batch_built_on_leaves_the_add_undoable);
   RUN_TEST(test_undo_all_marks_only_what_changed);
   RUN_TEST(test_undo_all_of_a_reinforce_and_an_add_stating_one_relation);
   RUN_TEST(test_undo_of_a_reinforce_whose_relation_a_later_add_stated);
   RUN_TEST(test_two_adds_stating_one_relation_are_one_mention);
   return UNITY_END();
}
