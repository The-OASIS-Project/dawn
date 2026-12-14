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
 * Unit tests for the memory store's insert helpers on a real schema: each
 * writes every column it is given, an insert-if-missing that meets an existing
 * row changes nothing, the public create beside each still writes what it
 * did, and the alias-link core inside a caller's transaction writes what the
 * public link writes.
 */

#define AUTH_DB_INTERNAL_ALLOWED

#include <pthread.h>
#include <sqlite3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "auth/auth_db.h"
#include "auth/auth_db_internal.h"
#include "config/dawn_config.h"
#include "core/outside_kind.h"
#include "memory/contacts_db.h"
#include "memory/memory_db.h"
#include "memory/memory_db_aliases.h"
#include "memory/memory_db_entities.h"
#include "memory/memory_db_internal.h"
#include "unity.h"

static int s_user;
static int s_other;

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
   s_user = user_named("example");
   s_other = user_named("someone");
}

void tearDown(void) {
   auth_db_shutdown();
}

/* One integer from @p sql (?1 @p a, ?2 @p b); -1 when no row, -2 for NULL. */
static int64_t q2(const char *sql, int64_t a, int64_t b) {
   sqlite3_stmt *st = NULL;
   TEST_ASSERT_EQUAL_INT(SQLITE_OK, sqlite3_prepare_v2(s_db.db, sql, -1, &st, NULL));
   sqlite3_bind_int64(st, 1, a);
   sqlite3_bind_int64(st, 2, b);
   int64_t v = -1;
   if (sqlite3_step(st) == SQLITE_ROW) {
      v = sqlite3_column_type(st, 0) == SQLITE_NULL ? -2 : sqlite3_column_int64(st, 0);
   }
   sqlite3_finalize(st);
   return v;
}

static int64_t q1(const char *sql, int64_t a) {
   return q2(sql, a, 0);
}

/* One text from @p sql (?1 @p a) into @p out. */
static void qs(const char *sql, int64_t a, char *out, size_t size) {
   sqlite3_stmt *st = NULL;
   TEST_ASSERT_EQUAL_INT(SQLITE_OK, sqlite3_prepare_v2(s_db.db, sql, -1, &st, NULL));
   sqlite3_bind_int64(st, 1, a);
   out[0] = '\0';
   if (sqlite3_step(st) == SQLITE_ROW && sqlite3_column_text(st, 0)) {
      snprintf(out, size, "%s", (const char *)sqlite3_column_text(st, 0));
   }
   sqlite3_finalize(st);
}

/* The database lock, as the helpers expect it held; a test fails without it. */
static void lock_db(void) {
   pthread_mutex_lock(&s_db.mutex);
   if (!s_db.initialized) {
      pthread_mutex_unlock(&s_db.mutex);
      TEST_FAIL_MESSAGE("database not initialized");
   }
}

static void exec(const char *sql) {
   char *err = NULL;
   TEST_ASSERT_EQUAL_INT_MESSAGE(SQLITE_OK, sqlite3_exec(s_db.db, sql, NULL, NULL, &err), err);
}

static int64_t entity(int user, const char *name) {
   char canonical[MEMORY_ENTITY_NAME_MAX];
   memory_make_canonical_name(name, canonical, sizeof(canonical));
   int64_t id = 0;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_entity_upsert(user, name, "person", canonical, NULL, &id));
   return id;
}

static int64_t fact(const char *text) {
   int64_t id = 0;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_fact_create(s_user, text, 0.9f, "explicit", NULL, &id));
   return id;
}

/* =============================================================================
 * Facts
 * ============================================================================= */

static void test_fact_insert_writes_history_columns(void) {
   const int64_t subject = entity(s_user, "Alice Example");
   const int64_t keeper = fact("Alice works at Example Corp");
   const memory_provenance_t prov = { .origin = MEMORY_ORIGIN_IMPORT, .outside = OUTSIDE_EMAIL };
   const memory_db_fact_insert_t row = {
      .text = "Alice works at Acme",
      .confidence = 0.95f,
      .source = "explicit",
      .created_at = 1780000000,
      .expires_at = 1990000000,
      .prov = &prov,
      .stems = "alic work acm",
      .subject_entity_id = subject,
      .superseded_by = keeper,
      .superseded_kind = MEMORY_SUPERSEDED_REPLACED,
      .superseded_at = 1790000000,
   };
   int64_t id = 0;
   lock_db();
   const int rc = memory_db_internal_fact_insert_locked(s_user, &row, &id);
   AUTH_DB_UNLOCK();
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, rc);
   TEST_ASSERT_TRUE(id > 0);

   TEST_ASSERT_EQUAL_INT64(subject,
                           q1("SELECT subject_entity_id FROM memory_facts WHERE id=?1", id));
   TEST_ASSERT_EQUAL_INT64(keeper, q1("SELECT superseded_by FROM memory_facts WHERE id=?1", id));
   TEST_ASSERT_EQUAL_INT64(MEMORY_SUPERSEDED_REPLACED,
                           q1("SELECT superseded_kind FROM memory_facts WHERE id=?1", id));
   TEST_ASSERT_EQUAL_INT64(1790000000,
                           q1("SELECT superseded_at FROM memory_facts WHERE id=?1", id));
   TEST_ASSERT_EQUAL_INT64(1780000000, q1("SELECT created_at FROM memory_facts WHERE id=?1", id));
   TEST_ASSERT_EQUAL_INT64(1990000000, q1("SELECT expires_at FROM memory_facts WHERE id=?1", id));
   TEST_ASSERT_EQUAL_INT64(MEMORY_ORIGIN_IMPORT,
                           q1("SELECT origin FROM memory_facts WHERE id=?1", id));
   TEST_ASSERT_EQUAL_INT64(OUTSIDE_EMAIL, q1("SELECT outside FROM memory_facts WHERE id=?1", id));
   TEST_ASSERT_EQUAL_INT64(1, q1("SELECT origin_unsourced FROM memory_facts WHERE id=?1", id));
   TEST_ASSERT_EQUAL_INT64(1, q1("SELECT COUNT(*) FROM memory_facts_fts WHERE rowid=?1", id));

   /* The next fact through the public create, on the same cached statement:
    * nothing of the restored row's carries over. */
   const int64_t plain = fact("Alice likes tea");
   TEST_ASSERT_EQUAL_INT64(-2, q1("SELECT subject_entity_id FROM memory_facts WHERE id=?1", plain));
   TEST_ASSERT_EQUAL_INT64(-2, q1("SELECT superseded_by FROM memory_facts WHERE id=?1", plain));
   TEST_ASSERT_EQUAL_INT64(0, q1("SELECT superseded_kind FROM memory_facts WHERE id=?1", plain));
   TEST_ASSERT_EQUAL_INT64(-2, q1("SELECT superseded_at FROM memory_facts WHERE id=?1", plain));
}

static void test_fact_create_leaves_history_columns_empty(void) {
   const int64_t id = fact("Alice likes tea");
   TEST_ASSERT_EQUAL_INT64(-2, q1("SELECT subject_entity_id FROM memory_facts WHERE id=?1", id));
   TEST_ASSERT_EQUAL_INT64(-2, q1("SELECT superseded_by FROM memory_facts WHERE id=?1", id));
   TEST_ASSERT_EQUAL_INT64(0, q1("SELECT superseded_kind FROM memory_facts WHERE id=?1", id));
   TEST_ASSERT_EQUAL_INT64(-2, q1("SELECT superseded_at FROM memory_facts WHERE id=?1", id));
   TEST_ASSERT_EQUAL_INT64(-2, q1("SELECT expires_at FROM memory_facts WHERE id=?1", id));
   TEST_ASSERT_EQUAL_INT64(MEMORY_ORIGIN_CONVERSATION,
                           q1("SELECT origin FROM memory_facts WHERE id=?1", id));
}

/* =============================================================================
 * Preferences
 * ============================================================================= */

static void test_pref_insert_writes_times_and_count(void) {
   const memory_db_pref_insert_t row = {
      .category = "seat",
      .value = "window",
      .confidence = 0.6f,
      .source = "inferred",
      .created_at = 1785000000,
      .updated_at = 1795000000,
      .reinforcement_count = 3,
      .outside = OUTSIDE_UNKNOWN,
   };
   bool conflict = true;
   lock_db();
   int rc = memory_db_internal_pref_insert_locked(s_user, &row, &conflict);
   AUTH_DB_UNLOCK();
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, rc);
   TEST_ASSERT_FALSE(conflict);
   const char *sql = "SELECT %s FROM memory_preferences WHERE user_id=?1";
   char buf[160];
   snprintf(buf, sizeof(buf), sql, "created_at");
   TEST_ASSERT_EQUAL_INT64(1785000000, q1(buf, s_user));
   snprintf(buf, sizeof(buf), sql, "updated_at");
   TEST_ASSERT_EQUAL_INT64(1795000000, q1(buf, s_user));
   snprintf(buf, sizeof(buf), sql, "reinforcement_count");
   TEST_ASSERT_EQUAL_INT64(3, q1(buf, s_user));
   snprintf(buf, sizeof(buf), sql, "outside");
   TEST_ASSERT_EQUAL_INT64(OUTSIDE_UNKNOWN, q1(buf, s_user));
   snprintf(buf, sizeof(buf), sql, "origin_unsourced");
   TEST_ASSERT_EQUAL_INT64(1, q1(buf, s_user));

   /* Its category again: nothing written, nothing changed. */
   const memory_db_pref_insert_t again = { .category = "seat",
                                           .value = "aisle",
                                           .confidence = 0.9f,
                                           .source = "explicit",
                                           .created_at = 1,
                                           .updated_at = 1,
                                           .reinforcement_count = 9 };
   lock_db();
   rc = memory_db_internal_pref_insert_locked(s_user, &again, &conflict);
   AUTH_DB_UNLOCK();
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, rc);
   TEST_ASSERT_TRUE(conflict);
   char value[32];
   qs("SELECT value FROM memory_preferences WHERE user_id=?1", s_user, value, sizeof(value));
   TEST_ASSERT_EQUAL_STRING("window", value);
   snprintf(buf, sizeof(buf), sql, "reinforcement_count");
   TEST_ASSERT_EQUAL_INT64(3, q1(buf, s_user));
}

/* =============================================================================
 * Summaries
 * ============================================================================= */

static void test_summary_insert_writes_every_column(void) {
   const memory_provenance_t prov = { .outside = OUTSIDE_WEB };
   const memory_db_summary_insert_t row = {
      .session_id = "import",
      .summary = "Planned a trip to Lisbon.",
      .topics = "travel",
      .sentiment = "positive",
      .created_at = 1796000000,
      .message_count = 14,
      .duration_seconds = 600,
      .consolidated = true,
      .prov = &prov,
   };
   int64_t id = 0;
   lock_db();
   const int rc = memory_db_internal_summary_insert_locked(s_user, &row, &id);
   AUTH_DB_UNLOCK();
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, rc);
   TEST_ASSERT_TRUE(id > 0);
   TEST_ASSERT_EQUAL_INT64(1, q1("SELECT consolidated FROM memory_summaries WHERE id=?1", id));
   TEST_ASSERT_EQUAL_INT64(1796000000,
                           q1("SELECT created_at FROM memory_summaries WHERE id=?1", id));
   TEST_ASSERT_EQUAL_INT64(14, q1("SELECT message_count FROM memory_summaries WHERE id=?1", id));
   TEST_ASSERT_EQUAL_INT64(600,
                           q1("SELECT duration_seconds FROM memory_summaries WHERE id=?1", id));
   TEST_ASSERT_EQUAL_INT64(OUTSIDE_WEB, q1("SELECT outside FROM memory_summaries WHERE id=?1", id));
   TEST_ASSERT_EQUAL_INT64(-2, q1("SELECT source_conversation_id FROM memory_summaries WHERE id=?1",
                                  id));
   char text[64];
   qs("SELECT session_id || '|' || topics || '|' || sentiment FROM memory_summaries WHERE id=?1",
      id, text, sizeof(text));
   TEST_ASSERT_EQUAL_STRING("import|travel|positive", text);
}

static void test_summary_create_unchanged(void) {
   int64_t id = 0;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_summary_create(s_user, "s1", "Talked about tea.", NULL, NULL, 4,
                                                  60, NULL, &id));
   TEST_ASSERT_TRUE(id > 0);
   TEST_ASSERT_EQUAL_INT64(0, q1("SELECT consolidated FROM memory_summaries WHERE id=?1", id));
   TEST_ASSERT_EQUAL_INT64(OUTSIDE_NONE,
                           q1("SELECT outside FROM memory_summaries WHERE id=?1", id));
   const int64_t created = q1("SELECT created_at FROM memory_summaries WHERE id=?1", id);
   TEST_ASSERT_INT64_WITHIN(5, (int64_t)time(NULL), created);
   char text[64];
   qs("SELECT topics || '|' || sentiment FROM memory_summaries WHERE id=?1", id, text,
      sizeof(text));
   TEST_ASSERT_EQUAL_STRING("|neutral", text);
}

/* =============================================================================
 * Entities
 * ============================================================================= */

static void test_entity_insert_writes_its_own_counts(void) {
   const memory_db_entity_insert_t row = {
      .name = "Example Corp",
      .entity_type = "org",
      .canonical_name = "example corp",
      .first_seen = 1781000000,
      .last_seen = 1795000000,
      .mention_count = 5,
      .is_user_self = true,
   };
   int64_t id = 0;
   bool conflict = true;
   lock_db();
   int rc = memory_db_internal_entity_insert_locked(s_user, &row, &id, &conflict);
   AUTH_DB_UNLOCK();
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, rc);
   TEST_ASSERT_FALSE(conflict);
   TEST_ASSERT_TRUE(id > 0);
   TEST_ASSERT_EQUAL_INT64(1781000000,
                           q1("SELECT first_seen FROM memory_entities WHERE id=?1", id));
   TEST_ASSERT_EQUAL_INT64(1795000000, q1("SELECT last_seen FROM memory_entities WHERE id=?1", id));
   TEST_ASSERT_EQUAL_INT64(5, q1("SELECT mention_count FROM memory_entities WHERE id=?1", id));
   TEST_ASSERT_EQUAL_INT64(1, q1("SELECT is_user_self FROM memory_entities WHERE id=?1", id));
   TEST_ASSERT_EQUAL_INT64(-2, q1("SELECT canonical_id FROM memory_entities WHERE id=?1", id));

   /* Its canonical name again: nothing written, no bump, no rename. */
   const memory_db_entity_insert_t again = { .name = "EXAMPLE CORP INC",
                                             .entity_type = "thing",
                                             .canonical_name = "example corp",
                                             .first_seen = 1,
                                             .last_seen = 1,
                                             .mention_count = 40 };
   int64_t id2 = 7;
   lock_db();
   rc = memory_db_internal_entity_insert_locked(s_user, &again, &id2, &conflict);
   AUTH_DB_UNLOCK();
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, rc);
   TEST_ASSERT_TRUE(conflict);
   TEST_ASSERT_EQUAL_INT64(0, id2);
   TEST_ASSERT_EQUAL_INT64(5, q1("SELECT mention_count FROM memory_entities WHERE id=?1", id));
   char name[64];
   qs("SELECT name || '|' || entity_type FROM memory_entities WHERE id=?1", id, name, sizeof(name));
   TEST_ASSERT_EQUAL_STRING("Example Corp|org", name);
   TEST_ASSERT_EQUAL_INT64(1, q1("SELECT COUNT(*) FROM memory_entities WHERE user_id=?1", s_user));
}

static void test_entity_upsert_still_bumps(void) {
   const memory_db_entity_insert_t row = { .name = "Bob",
                                           .entity_type = "person",
                                           .canonical_name = "bob",
                                           .first_seen = 100,
                                           .last_seen = 100,
                                           .mention_count = 3 };
   int64_t id = 0;
   bool conflict = false;
   lock_db();
   (void)memory_db_internal_entity_insert_locked(s_user, &row, &id, &conflict);
   AUTH_DB_UNLOCK();
   int64_t again = 0;
   bool created = true;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_entity_upsert(s_user, "Bob", "person", "bob", &created, &again));
   TEST_ASSERT_EQUAL_INT64(id, again);
   TEST_ASSERT_FALSE(created);
   TEST_ASSERT_EQUAL_INT64(4, q1("SELECT mention_count FROM memory_entities WHERE id=?1", id));
}

static void test_entity_insert_refuses_a_second_self(void) {
   const memory_db_entity_insert_t me = { .name = "Me",
                                          .entity_type = "person",
                                          .canonical_name = "me",
                                          .is_user_self = true };
   const memory_db_entity_insert_t other = { .name = "Also Me",
                                             .entity_type = "person",
                                             .canonical_name = "also me",
                                             .is_user_self = true };
   bool conflict = false;
   lock_db();
   const int first = memory_db_internal_entity_insert_locked(s_user, &me, NULL, &conflict);
   const int second = memory_db_internal_entity_insert_locked(s_user, &other, NULL, &conflict);
   AUTH_DB_UNLOCK();
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, first);
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_FAILURE, second);
   TEST_ASSERT_EQUAL_INT64(1, q1("SELECT COUNT(*) FROM memory_entities WHERE user_id=?1", s_user));
}

/* =============================================================================
 * Relations
 * ============================================================================= */

static void test_relation_insert_writes_every_column(void) {
   const int64_t alice = entity(s_user, "Alice");
   const int64_t corp = entity(s_user, "Example Corp");
   const int64_t f1 = fact("Alice works at Example Corp");
   const int64_t f2 = fact("Alice works at Acme");
   const int64_t f3 = fact("Alice worked at Acme");
   const memory_db_relation_insert_t row = {
      .subject_entity_id = alice,
      .relation = "works_at",
      .object_value = "Acme",
      .fact_id = f2,
      .confidence = 0.9f,
      .created_at = 1780000000,
      .valid_from = 1770000000,
      .valid_to = 1790000000,
      .mention_count = 4,
      .closed_by_fact_id = f1,
      .merged_from_fact_id = f3,
      .outside = OUTSIDE_UNKNOWN,
   };
   int64_t id = 0;
   bool conflict = true;
   lock_db();
   const int rc = memory_db_internal_relation_insert_locked(s_user, &row, &id, &conflict);
   AUTH_DB_UNLOCK();
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, rc);
   TEST_ASSERT_FALSE(conflict);
   TEST_ASSERT_TRUE(id > 0);
   TEST_ASSERT_EQUAL_INT64(alice,
                           q1("SELECT subject_entity_id FROM memory_relations WHERE id=?1", id));
   TEST_ASSERT_EQUAL_INT64(-2, q1("SELECT object_entity_id FROM memory_relations WHERE id=?1", id));
   TEST_ASSERT_EQUAL_INT64(f2, q1("SELECT fact_id FROM memory_relations WHERE id=?1", id));
   TEST_ASSERT_EQUAL_INT64(1780000000,
                           q1("SELECT created_at FROM memory_relations WHERE id=?1", id));
   TEST_ASSERT_EQUAL_INT64(1770000000,
                           q1("SELECT valid_from FROM memory_relations WHERE id=?1", id));
   TEST_ASSERT_EQUAL_INT64(1790000000, q1("SELECT valid_to FROM memory_relations WHERE id=?1", id));
   TEST_ASSERT_EQUAL_INT64(4, q1("SELECT mention_count FROM memory_relations WHERE id=?1", id));
   TEST_ASSERT_EQUAL_INT64(f1,
                           q1("SELECT closed_by_fact_id FROM memory_relations WHERE id=?1", id));
   TEST_ASSERT_EQUAL_INT64(f3,
                           q1("SELECT merged_from_fact_id FROM memory_relations WHERE id=?1", id));
   TEST_ASSERT_EQUAL_INT64(OUTSIDE_UNKNOWN,
                           q1("SELECT outside FROM memory_relations WHERE id=?1", id));
   TEST_ASSERT_EQUAL_INT64(1, q1("SELECT origin_unsourced FROM memory_relations WHERE id=?1", id));
   TEST_ASSERT_EQUAL_INT64(-2, q1("SELECT source_conversation_id FROM memory_relations WHERE id=?1",
                                  id));
   char value[32];
   qs("SELECT object_value FROM memory_relations WHERE id=?1", id, value, sizeof(value));
   TEST_ASSERT_EQUAL_STRING("Acme", value);

   /* An entity object, open, no times: NULL where none is given. */
   const memory_db_relation_insert_t open = { .subject_entity_id = alice,
                                              .relation = "works_at",
                                              .object_entity_id = corp,
                                              .confidence = 0.95f,
                                              .created_at = 1790000000,
                                              .mention_count = 1 };
   int64_t id2 = 0;
   lock_db();
   (void)memory_db_internal_relation_insert_locked(s_user, &open, &id2, &conflict);
   AUTH_DB_UNLOCK();
   TEST_ASSERT_FALSE(conflict);
   TEST_ASSERT_EQUAL_INT64(corp,
                           q1("SELECT object_entity_id FROM memory_relations WHERE id=?1", id2));
   TEST_ASSERT_EQUAL_INT64(-2, q1("SELECT object_value FROM memory_relations WHERE id=?1", id2));
   TEST_ASSERT_EQUAL_INT64(-2, q1("SELECT fact_id FROM memory_relations WHERE id=?1", id2));
   TEST_ASSERT_EQUAL_INT64(-2, q1("SELECT valid_from FROM memory_relations WHERE id=?1", id2));
   TEST_ASSERT_EQUAL_INT64(-2, q1("SELECT valid_to FROM memory_relations WHERE id=?1", id2));
   TEST_ASSERT_EQUAL_INT64(-2,
                           q1("SELECT closed_by_fact_id FROM memory_relations WHERE id=?1", id2));
}

static void test_relation_insert_open_conflict_changes_nothing(void) {
   const int64_t alice = entity(s_user, "Alice");
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_relation_create(s_user, alice, "lives_in", 0, "Boston", 0, 0.7f,
                                                   0, 0, NULL));
   const int64_t rel = q1("SELECT id FROM memory_relations WHERE user_id=?1", s_user);
   const memory_db_relation_insert_t row = { .subject_entity_id = alice,
                                             .relation = "lives_in",
                                             .object_value = "Boston",
                                             .confidence = 0.99f,
                                             .created_at = 1,
                                             .mention_count = 9 };
   int64_t id = 5;
   bool conflict = false;
   lock_db();
   const int rc = memory_db_internal_relation_insert_locked(s_user, &row, &id, &conflict);
   AUTH_DB_UNLOCK();
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, rc);
   TEST_ASSERT_TRUE(conflict);
   TEST_ASSERT_EQUAL_INT64(0, id);
   TEST_ASSERT_EQUAL_INT64(1, q1("SELECT COUNT(*) FROM memory_relations WHERE user_id=?1", s_user));
   TEST_ASSERT_EQUAL_INT64(1, q1("SELECT mention_count FROM memory_relations WHERE id=?1", rel));
   TEST_ASSERT_EQUAL_INT64(1, q1("SELECT confidence < 0.8 FROM memory_relations WHERE id=?1", rel));

   /* The public create still counts a mention of the open row. */
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_relation_create(s_user, alice, "lives_in", 0, "Boston", 0, 0.7f,
                                                   0, 0, NULL));
   TEST_ASSERT_EQUAL_INT64(2, q1("SELECT mention_count FROM memory_relations WHERE id=?1", rel));
}

static void test_relation_insert_closed_rows_never_conflict(void) {
   const int64_t alice = entity(s_user, "Alice");
   const memory_db_relation_insert_t row = { .subject_entity_id = alice,
                                             .relation = "lives_in",
                                             .object_value = "Denver",
                                             .confidence = 0.8f,
                                             .created_at = 1700000000,
                                             .valid_from = 1700000000,
                                             .valid_to = 1710000000,
                                             .mention_count = 1 };
   bool conflict = true;
   lock_db();
   const int a = memory_db_internal_relation_insert_locked(s_user, &row, NULL, &conflict);
   const bool first_conflict = conflict;
   const int b = memory_db_internal_relation_insert_locked(s_user, &row, NULL, &conflict);
   AUTH_DB_UNLOCK();
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, a);
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, b);
   TEST_ASSERT_FALSE(first_conflict);
   TEST_ASSERT_FALSE(conflict);
   TEST_ASSERT_EQUAL_INT64(2, q1("SELECT COUNT(*) FROM memory_relations WHERE user_id=?1", s_user));
}

static void test_relation_insert_refuses_a_missing_subject(void) {
   const memory_db_relation_insert_t row = { .subject_entity_id = 999999,
                                             .relation = "lives_in",
                                             .object_value = "Denver",
                                             .mention_count = 1 };
   bool conflict = true;
   lock_db();
   const int rc = memory_db_internal_relation_insert_locked(s_user, &row, NULL, &conflict);
   AUTH_DB_UNLOCK();
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_FAILURE, rc);
   TEST_ASSERT_EQUAL_INT64(0, q1("SELECT COUNT(*) FROM memory_relations WHERE user_id=?1", s_user));
}

/* =============================================================================
 * Contacts
 * ============================================================================= */

static void test_contacts_add_locked_keeps_created_at(void) {
   const int64_t alice = entity(s_user, "Alice");
   lock_db();
   const int rc = contacts_add_locked(s_user, alice, "email", "alice@example.com", "work",
                                      1785000000);
   AUTH_DB_UNLOCK();
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, rc);
   TEST_ASSERT_EQUAL_INT64(1785000000,
                           q1("SELECT created_at FROM contacts WHERE user_id=?1", s_user));
   char row[64];
   qs("SELECT field_type || '|' || value || '|' || label FROM contacts WHERE user_id=?1", s_user,
      row, sizeof(row));
   TEST_ASSERT_EQUAL_STRING("email|alice@example.com|work", row);
}

static void test_contacts_add_locked_refuses_another_users_entity(void) {
   const int64_t theirs = entity(s_other, "Bob");
   lock_db();
   const int rc = contacts_add_locked(s_user, theirs, "phone", "+15550000000", NULL, 1);
   AUTH_DB_UNLOCK();
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_NOT_FOUND, rc);
   TEST_ASSERT_EQUAL_INT64(0, q1("SELECT COUNT(*) FROM contacts", 0));
   /* The public add answers as it did: 1, nothing written. */
   TEST_ASSERT_EQUAL_INT(1, contacts_add(s_user, theirs, "phone", "+15550000000", NULL));
   TEST_ASSERT_EQUAL_INT64(0, q1("SELECT COUNT(*) FROM contacts", 0));
}

static void test_contacts_add_unchanged(void) {
   const int64_t alice = entity(s_user, "Alice");
   TEST_ASSERT_EQUAL_INT(0, contacts_add(s_user, alice, "email", "alice@example.com", NULL));
   const int64_t created = q1("SELECT created_at FROM contacts WHERE user_id=?1", s_user);
   TEST_ASSERT_INT64_WITHIN(5, (int64_t)time(NULL), created);
   char label[16];
   qs("SELECT 'x' || label FROM contacts WHERE user_id=?1", s_user, label, sizeof(label));
   TEST_ASSERT_EQUAL_STRING("x", label);
   TEST_ASSERT_EQUAL_INT(1, contacts_add(s_user, alice, "email", "", NULL));
}

/* =============================================================================
 * Alias link and self
 * ============================================================================= */

/* The link row of @p source as one string (what the panel and the history read). */
static void link_row(int64_t source, char *out, size_t size) {
   qs("SELECT source_canonical_name || '|' || target_canonical_name || '|' || link_kind || '|' || "
      "reason || '|' || COALESCE(composite_score, 'null') || '|' || "
      "COALESCE(evidence_json, 'null') || '|' || (unlinked_at IS NULL) "
      "FROM memory_entity_aliases WHERE source_entity_id=?1",
      source, out, size);
}

static void test_alias_core_in_transaction_matches_public_link(void) {
   const int64_t a_src = entity(s_user, "Bobby");
   const int64_t a_tgt = entity(s_user, "Robert Example");
   const int64_t b_src = entity(s_user, "Rob");
   int64_t pub_link = 0;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_entity_alias_link(s_user, a_src, a_tgt, "soft", "import", 0.5f,
                                                     "{\"k\":1}", &pub_link));

   int64_t core_link = 0;
   lock_db();
   exec("BEGIN IMMEDIATE");
   const int rc = memory_db_internal_alias_link_locked(s_user, b_src, a_tgt, "import", 0.5f,
                                                       "{\"k\":1}", &core_link);
   exec("COMMIT");
   AUTH_DB_UNLOCK();
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, rc);
   TEST_ASSERT_TRUE(pub_link > 0 && core_link > 0);
   TEST_ASSERT_EQUAL_INT64(a_tgt,
                           q1("SELECT canonical_id FROM memory_entities WHERE id=?1", a_src));
   TEST_ASSERT_EQUAL_INT64(a_tgt,
                           q1("SELECT canonical_id FROM memory_entities WHERE id=?1", b_src));
   char pub[256];
   char core[256];
   link_row(a_src, pub, sizeof(pub));
   link_row(b_src, core, sizeof(core));
   TEST_ASSERT_EQUAL_STRING("bobby|robert example|soft|import|0.5|{\"k\":1}|1", pub);
   TEST_ASSERT_EQUAL_STRING("rob|robert example|soft|import|0.5|{\"k\":1}|1", core);
   TEST_ASSERT_EQUAL_INT64(
       core_link, q1("SELECT id FROM memory_entity_aliases WHERE source_entity_id=?1", b_src));
}

static void test_alias_core_follows_the_callers_transaction(void) {
   const int64_t src = entity(s_user, "Bobby");
   const int64_t tgt = entity(s_user, "Robert Example");
   lock_db();
   exec("BEGIN IMMEDIATE");
   const int rc = memory_db_internal_alias_link_locked(s_user, src, tgt, "import", -1.0f, NULL,
                                                       NULL);
   exec("ROLLBACK");
   AUTH_DB_UNLOCK();
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, rc);
   TEST_ASSERT_EQUAL_INT64(-2, q1("SELECT canonical_id FROM memory_entities WHERE id=?1", src));
   TEST_ASSERT_EQUAL_INT64(0, q1("SELECT COUNT(*) FROM memory_entity_aliases WHERE user_id=?1",
                                 s_user));
}

static void test_alias_core_redirects_an_alias_target(void) {
   const int64_t root = entity(s_user, "Robert Example");
   const int64_t alias = entity(s_user, "Bobby");
   const int64_t src = entity(s_user, "Rob");
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_entity_alias_link(s_user, alias, root, "soft",
                                                                        "test", -1.0f, NULL, NULL));
   int64_t link = 0;
   lock_db();
   exec("BEGIN IMMEDIATE");
   const int rc = memory_db_internal_alias_link_locked(s_user, src, alias, "import", -1.0f, NULL,
                                                       &link);
   exec("COMMIT");
   AUTH_DB_UNLOCK();
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, rc);
   TEST_ASSERT_EQUAL_INT64(root, q1("SELECT canonical_id FROM memory_entities WHERE id=?1", src));
   char row[256];
   link_row(src, row, sizeof(row));
   TEST_ASSERT_EQUAL_STRING("rob|robert example|soft|import|null|null|1", row);

   /* The audit row is a link the panel can split. */
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_entity_alias_unlink(s_user, link, NULL));
   TEST_ASSERT_EQUAL_INT64(-2, q1("SELECT canonical_id FROM memory_entities WHERE id=?1", src));
   link_row(src, row, sizeof(row));
   TEST_ASSERT_EQUAL_STRING("rob|robert example|soft|import|null|null|0", row);
}

static void test_alias_core_refuses_a_source_with_dependents(void) {
   const int64_t root = entity(s_user, "Robert Example");
   const int64_t alias = entity(s_user, "Bobby");
   const int64_t other = entity(s_user, "Bob Builder");
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_entity_alias_link(s_user, alias, root, "soft",
                                                                        "test", -1.0f, NULL, NULL));
   lock_db();
   exec("BEGIN IMMEDIATE");
   const int rc = memory_db_internal_alias_link_locked(s_user, root, other, "import", -1.0f, NULL,
                                                       NULL);
   exec("COMMIT");
   AUTH_DB_UNLOCK();
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_FAILURE, rc);
   TEST_ASSERT_EQUAL_INT64(-2, q1("SELECT canonical_id FROM memory_entities WHERE id=?1", root));
   TEST_ASSERT_EQUAL_INT64(1, q1("SELECT COUNT(*) FROM memory_entity_aliases WHERE user_id=?1",
                                 s_user));
   /* The public link refuses alike. */
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_FAILURE, memory_db_entity_alias_link(s_user, root, other, "soft",
                                                                        "test", -1.0f, NULL, NULL));
}

static void test_alias_core_refuses_another_users_entity(void) {
   const int64_t mine = entity(s_user, "Bobby");
   const int64_t theirs = entity(s_other, "Robert Example");
   lock_db();
   const int rc = memory_db_internal_alias_link_locked(s_user, mine, theirs, "import", -1.0f, NULL,
                                                       NULL);
   AUTH_DB_UNLOCK();
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_NOT_FOUND, rc);
   TEST_ASSERT_EQUAL_INT64(-2, q1("SELECT canonical_id FROM memory_entities WHERE id=?1", mine));
}

static void test_promote_self_core(void) {
   const int64_t me = entity(s_user, "Alice Example");
   const int64_t nick = entity(s_user, "Ali");
   const int64_t other = entity(s_user, "Bob");
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_entity_alias_link(s_user, nick, me, "soft",
                                                                        "test", -1.0f, NULL, NULL));
   lock_db();
   const int alias_rc = memory_db_internal_entity_promote_self_locked(s_user, nick);
   const int rc = memory_db_internal_entity_promote_self_locked(s_user, me);
   const int again_rc = memory_db_internal_entity_promote_self_locked(s_user, me);
   const int second_rc = memory_db_internal_entity_promote_self_locked(s_user, other);
   AUTH_DB_UNLOCK();
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_NOT_FOUND, alias_rc);
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, rc);
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_NOT_FOUND, again_rc);
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_FAILURE, second_rc);
   TEST_ASSERT_EQUAL_INT64(1, q1("SELECT is_user_self FROM memory_entities WHERE id=?1", me));
   TEST_ASSERT_EQUAL_INT64(1, q2("SELECT COUNT(*) FROM memory_entities WHERE user_id=?1 AND "
                                 "is_user_self=?2",
                                 s_user, 1));
}

int main(void) {
   UNITY_BEGIN();
   RUN_TEST(test_fact_insert_writes_history_columns);
   RUN_TEST(test_fact_create_leaves_history_columns_empty);
   RUN_TEST(test_pref_insert_writes_times_and_count);
   RUN_TEST(test_summary_insert_writes_every_column);
   RUN_TEST(test_summary_create_unchanged);
   RUN_TEST(test_entity_insert_writes_its_own_counts);
   RUN_TEST(test_entity_upsert_still_bumps);
   RUN_TEST(test_entity_insert_refuses_a_second_self);
   RUN_TEST(test_relation_insert_writes_every_column);
   RUN_TEST(test_relation_insert_open_conflict_changes_nothing);
   RUN_TEST(test_relation_insert_closed_rows_never_conflict);
   RUN_TEST(test_relation_insert_refuses_a_missing_subject);
   RUN_TEST(test_contacts_add_locked_keeps_created_at);
   RUN_TEST(test_contacts_add_locked_refuses_another_users_entity);
   RUN_TEST(test_contacts_add_unchanged);
   RUN_TEST(test_alias_core_in_transaction_matches_public_link);
   RUN_TEST(test_alias_core_follows_the_callers_transaction);
   RUN_TEST(test_alias_core_redirects_an_alias_target);
   RUN_TEST(test_alias_core_refuses_a_source_with_dependents);
   RUN_TEST(test_alias_core_refuses_another_users_entity);
   RUN_TEST(test_promote_self_core);
   return UNITY_END();
}
