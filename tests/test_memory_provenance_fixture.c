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
 * The memory store on an in-memory database, shared by test_memory_provenance
 * and test_memory_forget: the schema, the statements the store keeps, a fresh
 * database for each test (setUp/tearDown), and two query helpers.
 */

#define AUTH_DB_INTERNAL_ALLOWED

#include "test_memory_provenance_fixture.h"

#include <sqlite3.h>
#include <stdio.h>
#include <stdlib.h>

#include "auth/auth_db_internal.h"
#include "dawn_error.h"
#include "memory/memory_db.h"
#include "memory/memory_db_internal.h"
#include "unity.h"

/* Minimal DDL matching the v40 schema (conversations + messages needed for
 * conv_db_is_private + source range queries). */
/* clang-format off */
static const char *DDL =
   "CREATE TABLE IF NOT EXISTS users ("
   "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
   "  username TEXT UNIQUE NOT NULL,"
   "  real_name TEXT DEFAULT NULL,"
   "  preferred_address TEXT DEFAULT NULL,"
   "  identity_aliases TEXT DEFAULT NULL"
   ");"
   "INSERT INTO users (id, username) VALUES (1, 'alice_test');"
   "INSERT INTO users (id, username) VALUES (2, 'bob_test');"

   "CREATE TABLE IF NOT EXISTS conversations ("
   "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
   "  user_id INTEGER NOT NULL,"
   "  title TEXT NOT NULL DEFAULT 'Test',"
   "  created_at INTEGER NOT NULL DEFAULT (strftime('%s','now')),"
   "  updated_at INTEGER NOT NULL DEFAULT (strftime('%s','now')),"
   "  message_count INTEGER DEFAULT 0,"
   "  is_archived INTEGER DEFAULT 0,"
   "  continued_from INTEGER DEFAULT NULL," /* v7: a forget walks it */
   "  last_extracted_msg_count INTEGER DEFAULT 0,"
   "  last_extracted_msg_id    INTEGER NOT NULL DEFAULT 0,"
   "  extraction_attempts INTEGER DEFAULT 0,"
   "  extraction_last_attempt_at INTEGER DEFAULT 0,"
   "  is_private INTEGER DEFAULT 0,"
   "  title_locked INTEGER DEFAULT 0,"
   "  origin TEXT DEFAULT 'webui',"
   "  outside INTEGER NOT NULL DEFAULT 0,"  /* v113 */
   "  FOREIGN KEY (user_id) REFERENCES users(id) ON DELETE CASCADE"
   ");"
   "INSERT INTO conversations (id, user_id, is_private) VALUES (10, 1, 0);"
   "INSERT INTO conversations (id, user_id, is_private) VALUES (20, 1, 1);"  /* private */
   /* Extra conversations seeded for the provenance-extend test cases —
    * memory_facts.source_conversation_id has a FK that's enforced when
    * PRAGMA foreign_keys=ON, so the "newer conv replaces" branch needs a
    * pre-existing target. */
   "INSERT INTO conversations (id, user_id, is_private) VALUES (25, 1, 0);"
   "INSERT INTO conversations (id, user_id, is_private) VALUES (30, 1, 0);"

   "CREATE TABLE IF NOT EXISTS messages ("
   "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
   "  conversation_id INTEGER NOT NULL,"
   "  role TEXT NOT NULL,"
   "  content TEXT NOT NULL,"
   "  created_at INTEGER NOT NULL DEFAULT (strftime('%s','now')),"
   "  kind TEXT DEFAULT NULL,"
   "  FOREIGN KEY (conversation_id) REFERENCES conversations(id) ON DELETE CASCADE"
   ");"
   "CREATE TABLE IF NOT EXISTS message_unprompted ("
   "  message_id INTEGER PRIMARY KEY REFERENCES messages(id) ON DELETE CASCADE);"
   "CREATE TABLE IF NOT EXISTS message_stopped ("
   "  message_id INTEGER PRIMARY KEY REFERENCES messages(id) ON DELETE CASCADE);"
   "CREATE TABLE IF NOT EXISTS message_failed ("
   "  message_id INTEGER PRIMARY KEY REFERENCES messages(id) ON DELETE CASCADE,"
   "  reason TEXT NOT NULL, reasoning TEXT DEFAULT NULL);"
   "INSERT INTO messages (id, conversation_id, role, content) VALUES (100, 10, 'user', 'hello');"
   "INSERT INTO messages (id, conversation_id, role, content) VALUES (101, 10, 'assistant', 'hi');"
   "INSERT INTO messages (id, conversation_id, role, content) VALUES (200, 20, 'user', 'secret');"

   "CREATE TABLE IF NOT EXISTS memory_facts ("
   "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
   "  user_id INTEGER NOT NULL,"
   "  fact_text TEXT NOT NULL,"
   "  confidence REAL DEFAULT 1.0,"
   "  source TEXT DEFAULT 'inferred',"
   "  category TEXT NOT NULL DEFAULT 'general',"
   "  created_at INTEGER NOT NULL DEFAULT (strftime('%s','now')),"
   "  last_accessed INTEGER,"
   "  access_count INTEGER DEFAULT 0,"
   "  superseded_by INTEGER,"
   "  superseded_kind INTEGER NOT NULL DEFAULT 0,"
   "  merged_from_id INTEGER DEFAULT NULL REFERENCES memory_facts(id) ON DELETE SET NULL,"
   "  superseded_at INTEGER DEFAULT NULL,"
   "  normalized_hash INTEGER DEFAULT 0,"
   "  embedding BLOB DEFAULT NULL,"
   "  embedding_norm REAL DEFAULT NULL,"
   "  source_conversation_id INTEGER DEFAULT NULL,"
   "  source_msg_id_start    INTEGER DEFAULT NULL,"
   "  source_msg_id_end      INTEGER DEFAULT NULL,"
   "  expires_at             INTEGER DEFAULT NULL,"  /* v58 */
   "  note_doc_id            INTEGER DEFAULT NULL,"  /* v61 (memory→note bridge) */
   "  subject_entity_id      INTEGER DEFAULT NULL,"
   "  origin_unsourced       INTEGER NOT NULL DEFAULT 0,"
   "  origin                 INTEGER NOT NULL DEFAULT 0,"  /* v113 */
   "  outside                INTEGER NOT NULL DEFAULT 0,"  /* v113 */
   "  FOREIGN KEY (user_id) REFERENCES users(id) ON DELETE CASCADE,"
   "  FOREIGN KEY (superseded_by) REFERENCES memory_facts(id) ON DELETE SET NULL,"
   "  FOREIGN KEY (source_conversation_id) REFERENCES conversations(id) ON DELETE SET NULL"
   ");"

   /* The indexes production has, so the planner faces the same choices. */
   "CREATE INDEX IF NOT EXISTS idx_memory_facts_user ON memory_facts(user_id);"
   "CREATE INDEX IF NOT EXISTS idx_memory_facts_source_conv ON "
   "memory_facts(user_id, source_conversation_id);"
   "CREATE INDEX IF NOT EXISTS idx_memory_facts_superseded_by ON "
   "memory_facts(superseded_by) WHERE superseded_by IS NOT NULL;"

   /* v89: every conversation a fact was learned from */
   "CREATE TABLE IF NOT EXISTS memory_fact_sources ("
   "  fact_id INTEGER NOT NULL,"
   "  conversation_id INTEGER NOT NULL,"
   "  PRIMARY KEY (fact_id, conversation_id),"
   "  FOREIGN KEY (fact_id) REFERENCES memory_facts(id) ON DELETE CASCADE,"
   "  FOREIGN KEY (conversation_id) REFERENCES conversations(id) ON DELETE CASCADE"
   ") WITHOUT ROWID;"

   "CREATE TABLE IF NOT EXISTS memory_relation_sources ("
   "  relation_id INTEGER NOT NULL,"
   "  conversation_id INTEGER NOT NULL,"
   "  PRIMARY KEY (relation_id, conversation_id),"
   "  FOREIGN KEY (relation_id) REFERENCES memory_relations(id) ON DELETE CASCADE,"
   "  FOREIGN KEY (conversation_id) REFERENCES conversations(id) ON DELETE CASCADE"
   ") WITHOUT ROWID;"
   "CREATE TABLE IF NOT EXISTS memory_preference_sources ("
   "  preference_id INTEGER NOT NULL,"
   "  conversation_id INTEGER NOT NULL,"
   "  PRIMARY KEY (preference_id, conversation_id),"
   "  FOREIGN KEY (preference_id) REFERENCES memory_preferences(id) ON DELETE CASCADE,"
   "  FOREIGN KEY (conversation_id) REFERENCES conversations(id) ON DELETE CASCADE"
   ") WITHOUT ROWID;"

   "CREATE TABLE IF NOT EXISTS memory_entities ("
   "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
   "  user_id INTEGER NOT NULL,"
   "  name TEXT NOT NULL,"
   "  canonical_id INTEGER DEFAULT NULL,"
   "  is_user_self INTEGER NOT NULL DEFAULT 0"
   ");"
   "CREATE TABLE IF NOT EXISTS memory_entity_aliases ("
   "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
   "  user_id INTEGER NOT NULL,"
   "  source_entity_id INTEGER,"
   "  target_entity_id INTEGER NOT NULL,"
   "  FOREIGN KEY (source_entity_id) REFERENCES memory_entities(id) ON DELETE SET NULL,"
   "  FOREIGN KEY (target_entity_id) REFERENCES memory_entities(id) ON DELETE SET NULL"
   ");"
   "CREATE TABLE IF NOT EXISTS contacts ("
   "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
   "  user_id INTEGER NOT NULL,"
   "  entity_id INTEGER NOT NULL,"
   "  value TEXT NOT NULL"
   ");"

   "CREATE TABLE IF NOT EXISTS memory_preferences ("
   "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
   "  user_id INTEGER NOT NULL,"
   "  category TEXT NOT NULL,"
   "  value TEXT NOT NULL,"
   "  confidence REAL DEFAULT 0.5,"
   "  source TEXT DEFAULT 'inferred',"
   "  created_at INTEGER NOT NULL DEFAULT (strftime('%s','now')),"
   "  updated_at INTEGER NOT NULL DEFAULT (strftime('%s','now')),"
   "  reinforcement_count INTEGER DEFAULT 1,"
   "  source_conversation_id INTEGER DEFAULT NULL,"
   "  source_msg_id_start    INTEGER DEFAULT NULL,"
   "  source_msg_id_end      INTEGER DEFAULT NULL,"
   "  origin_unsourced       INTEGER NOT NULL DEFAULT 0,"
   "  outside                INTEGER NOT NULL DEFAULT 0,"  /* v113 */
   "  FOREIGN KEY (user_id) REFERENCES users(id) ON DELETE CASCADE,"
   "  FOREIGN KEY (source_conversation_id) REFERENCES conversations(id) ON DELETE SET NULL,"
   "  UNIQUE(user_id, category)"
   ");"

   "CREATE TABLE IF NOT EXISTS memory_summaries ("
   "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
   "  user_id INTEGER NOT NULL,"
   "  session_id TEXT NOT NULL,"
   "  summary TEXT NOT NULL,"
   "  topics TEXT,"
   "  sentiment TEXT,"
   "  created_at INTEGER NOT NULL DEFAULT (strftime('%s','now')),"
   "  message_count INTEGER,"
   "  duration_seconds INTEGER,"
   "  consolidated INTEGER DEFAULT 0,"
   "  source_conversation_id INTEGER DEFAULT NULL,"
   "  source_msg_id_start    INTEGER DEFAULT NULL,"
   "  source_msg_id_end      INTEGER DEFAULT NULL,"
   "  outside                INTEGER NOT NULL DEFAULT 0,"  /* v113 */
   "  FOREIGN KEY (user_id) REFERENCES users(id) ON DELETE CASCADE,"
   "  FOREIGN KEY (source_conversation_id) REFERENCES conversations(id) ON DELETE SET NULL"
   ");"

   /* Phase B: relations table (subset — entities/links not needed for source tests) */
   "CREATE TABLE IF NOT EXISTS memory_relations ("
   "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
   "  user_id INTEGER NOT NULL,"
   "  subject_entity_id INTEGER NOT NULL DEFAULT 0,"
   "  relation TEXT NOT NULL,"
   "  object_entity_id INTEGER DEFAULT 0,"
   "  object_name TEXT,"
   "  object_value TEXT DEFAULT NULL,"
   "  confidence REAL DEFAULT 1.0,"
   "  fact_id INTEGER DEFAULT NULL,"
   "  valid_from INTEGER DEFAULT NULL,"
   "  valid_to INTEGER DEFAULT NULL,"
   "  merged_from_fact_id INTEGER DEFAULT NULL REFERENCES memory_facts(id) ON DELETE SET NULL,"
   "  closed_by_fact_id INTEGER DEFAULT NULL REFERENCES memory_facts(id) ON DELETE SET NULL,"
   "  outside INTEGER NOT NULL DEFAULT 0,"  /* v113 */
   "  created_at INTEGER NOT NULL DEFAULT (strftime('%s','now')),"
   "  source_conversation_id INTEGER DEFAULT NULL,"
   "  source_msg_id_start    INTEGER DEFAULT NULL,"
   "  source_msg_id_end      INTEGER DEFAULT NULL,"
   "  origin_unsourced       INTEGER NOT NULL DEFAULT 0,"
   "  FOREIGN KEY (user_id) REFERENCES users(id) ON DELETE CASCADE,"
   "  FOREIGN KEY (fact_id) REFERENCES memory_facts(id) ON DELETE SET NULL,"
   "  FOREIGN KEY (source_conversation_id) REFERENCES conversations(id) ON DELETE SET NULL"
   ");"
   "CREATE INDEX IF NOT EXISTS idx_memory_relations_user ON memory_relations(user_id);"
   "CREATE INDEX IF NOT EXISTS idx_memory_relations_source_conv ON "
   "memory_relations(user_id, source_conversation_id);"
   "CREATE INDEX IF NOT EXISTS idx_memory_relations_fact ON "
   "memory_relations(fact_id) WHERE fact_id IS NOT NULL;";
/* clang-format on */

static int prepare_statements(void) {
   int rc;

   /* The same SQL as auth_db_statements.c's memory_fact_create. */
   rc = sqlite3_prepare_v2(s_db.db,
                           "INSERT INTO memory_facts (user_id, fact_text, confidence, source, "
                           "created_at, normalized_hash, "
                           "source_conversation_id, source_msg_id_start, source_msg_id_end, "
                           "origin_unsourced, origin, outside, expires_at, "
                           "subject_entity_id, superseded_by, superseded_kind, superseded_at) "
                           "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?7 IS NULL, ?10, ?11, ?12, ?13, "
                           "?14, ?15, ?16)",
                           -1, &s_db.stmt_memory_fact_create, NULL);
   if (rc != SQLITE_OK)
      return FAILURE;

   /* memory_db_fact_get is used by the new provenance-extend + cleanup-meta-
    * facts tests to verify row-level state.  Production DDL keeps these
    * columns; mirror that here.  SQL filters on (id, user_id) to mirror
    * the CWE-639 defense-in-depth in production. */
   rc = sqlite3_prepare_v2(s_db.db,
                           "SELECT " MEMORY_FACT_COLS ", expires_at FROM memory_facts "
                           "WHERE id = ? AND user_id = ?",
                           -1, &s_db.stmt_memory_fact_get, NULL);
   if (rc != SQLITE_OK)
      return FAILURE;

   rc = sqlite3_prepare_v2(
       s_db.db,
       "INSERT INTO memory_preferences (user_id, category, value, confidence, source, created_at, "
       "updated_at, source_conversation_id, source_msg_id_start, source_msg_id_end, "
       "origin_unsourced) "
       "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?8 IS NULL) "
       "ON CONFLICT(user_id, category) DO UPDATE SET "
       "origin_unsourced = CASE WHEN excluded.value != value THEN excluded.origin_unsourced "
       "ELSE MAX(origin_unsourced, excluded.origin_unsourced) END, "
       "value=excluded.value, confidence=excluded.confidence, updated_at=excluded.updated_at, "
       "source_conversation_id=excluded.source_conversation_id, "
       "source_msg_id_start=excluded.source_msg_id_start, "
       "source_msg_id_end=excluded.source_msg_id_end, "
       "reinforcement_count=reinforcement_count+1",
       -1, &s_db.stmt_memory_pref_upsert, NULL);
   if (rc != SQLITE_OK)
      return FAILURE;

   /* The same SQL as auth_db_statements.c's memory_summary_create. */
   rc = sqlite3_prepare_v2(
       s_db.db,
       "INSERT INTO memory_summaries (user_id, session_id, summary, topics, sentiment, "
       "created_at, message_count, duration_seconds, "
       "source_conversation_id, source_msg_id_start, source_msg_id_end, outside, consolidated) "
       "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)",
       -1, &s_db.stmt_memory_summary_create, NULL);
   if (rc != SQLITE_OK)
      return FAILURE;

   /* conv_set_last_extracted — not used in these tests but must be valid */
   rc = sqlite3_prepare_v2(s_db.db, "SELECT 1", -1, &s_db.stmt_conv_set_last_extracted, NULL);
   if (rc != SQLITE_OK)
      return FAILURE;

   /* Mirror of auth_db_statements.c's memory_fact_prune_superseded. */
   rc = sqlite3_prepare_v2(s_db.db,
                           "DELETE FROM memory_facts WHERE user_id = ? AND superseded_by IS NOT "
                           "NULL AND superseded_at IS NOT NULL AND superseded_at < ?",
                           -1, &s_db.stmt_memory_fact_prune_superseded, NULL);
   if (rc != SQLITE_OK)
      return FAILURE;

   /* v58 expiry-guard tests: mirror the production fact_list (with the
    * expires_at retrieval guard, numbered params) + prune_expired statements
    * so memory_db_fact_list / memory_db_fact_prune_expired exercise their real
    * bind logic against this DB.  Keep in sync with auth_db_statements.c. */
   rc = sqlite3_prepare_v2(s_db.db,
                           "SELECT " MEMORY_FACT_COLS " FROM memory_facts "
                           "WHERE user_id = ?1 AND superseded_by IS NULL "
                           "  AND (expires_at IS NULL OR expires_at >= ?4) "
                           "ORDER BY confidence DESC LIMIT ?2 OFFSET ?3",
                           -1, &s_db.stmt_memory_fact_list, NULL);
   if (rc != SQLITE_OK)
      return FAILURE;

   /* WebUI sort variants — mirror auth_db_statements.c so memory_db_fact_list_sorted
    * exercises its real statement selection + bind logic here. */
   rc = sqlite3_prepare_v2(s_db.db,
                           "SELECT " MEMORY_FACT_COLS " FROM memory_facts "
                           "WHERE user_id = ?1 AND superseded_by IS NULL "
                           "  AND (expires_at IS NULL OR expires_at >= ?4) "
                           "ORDER BY created_at DESC, id DESC LIMIT ?2 OFFSET ?3",
                           -1, &s_db.stmt_memory_fact_list_created_desc, NULL);
   if (rc != SQLITE_OK)
      return FAILURE;

   rc = sqlite3_prepare_v2(s_db.db,
                           "SELECT " MEMORY_FACT_COLS " FROM memory_facts "
                           "WHERE user_id = ?1 AND superseded_by IS NULL "
                           "  AND (expires_at IS NULL OR expires_at >= ?4) "
                           "ORDER BY created_at ASC, id ASC LIMIT ?2 OFFSET ?3",
                           -1, &s_db.stmt_memory_fact_list_created_asc, NULL);
   if (rc != SQLITE_OK)
      return FAILURE;

   /* Forget: keep in sync with auth_db_statements.c. */
   rc = sqlite3_prepare_v2(s_db.db, "DELETE FROM memory_facts WHERE id = ? AND user_id = ?", -1,
                           &s_db.stmt_memory_fact_delete, NULL);
   if (rc != SQLITE_OK)
      return FAILURE;
   /* Merge: keep in sync with auth_db_statements.c. */
   rc = sqlite3_prepare_v2(s_db.db,
                           "UPDATE memory_facts SET superseded_by = ?1, superseded_kind = ?6, "
                           "superseded_at = CAST(strftime('%s', 'now') AS INTEGER) "
                           "WHERE id = ?2 AND user_id = ?3 AND superseded_by IS NULL AND ?2 != ?4 "
                           "AND EXISTS (SELECT 1 FROM memory_facts WHERE id = ?4 AND user_id = ?5 "
                           "AND superseded_by IS NULL)",
                           -1, &s_db.stmt_memory_fact_supersede, NULL);
   if (rc != SQLITE_OK)
      return FAILURE;
   rc = sqlite3_prepare_v2(s_db.db,
                           "INSERT OR IGNORE INTO memory_fact_sources (fact_id, conversation_id) "
                           "SELECT ?1, ?2 WHERE EXISTS (SELECT 1 FROM conversations WHERE "
                           "id = ?2)",
                           -1, &s_db.stmt_memory_fact_source_add, NULL);
   if (rc != SQLITE_OK)
      return FAILURE;
   rc = sqlite3_prepare_v2(
       s_db.db,
       "SELECT id, value, outside FROM memory_preferences WHERE user_id = ? AND "
       "category = ?",
       -1, &s_db.stmt_memory_pref_current, NULL);
   if (rc != SQLITE_OK)
      return FAILURE;
   rc = sqlite3_prepare_v2(s_db.db, "DELETE FROM memory_preference_sources WHERE preference_id = ?",
                           -1, &s_db.stmt_memory_pref_sources_clear, NULL);
   if (rc != SQLITE_OK)
      return FAILURE;
   rc = sqlite3_prepare_v2(s_db.db,
                           "INSERT OR IGNORE INTO memory_preference_sources (preference_id, "
                           "conversation_id) SELECT ?1, ?2 WHERE EXISTS (SELECT 1 FROM "
                           "conversations WHERE id = ?2)",
                           -1, &s_db.stmt_memory_pref_source_add, NULL);
   if (rc != SQLITE_OK)
      return FAILURE;

   return SUCCESS;
}

static void open_db(void) {
   if (sqlite3_open(":memory:", &s_db.db) != SQLITE_OK) {
      fprintf(stderr, "open failed\n");
      exit(1);
   }
   sqlite3_exec(s_db.db, "PRAGMA foreign_keys=ON", NULL, NULL, NULL);
   char *err = NULL;
   if (sqlite3_exec(s_db.db, DDL, NULL, NULL, &err) != SQLITE_OK) {
      fprintf(stderr, "DDL failed: %s\n", err ? err : "?");
      sqlite3_free(err);
      exit(1);
   }
   /* The consolidation record (a forget scrubs it). */
   if (sqlite3_exec(s_db.db, MEMORY_CONSOLIDATION_TABLES_SQL, NULL, NULL, &err) != SQLITE_OK) {
      fprintf(stderr, "record tables failed: %s\n", err ? err : "?");
      sqlite3_free(err);
      exit(1);
   }
   /* Forgotten-fact records and the extraction floor (the real migration). */
   if (auth_db_migrations_v110(s_db.db) != AUTH_DB_SUCCESS) {
      fprintf(stderr, "v110 failed\n");
      exit(1);
   }
   if (prepare_statements() != 0) {
      fprintf(stderr, "prepare failed\n");
      exit(1);
   }
   s_db.initialized = true;
}

static void close_db(void) {
   s_db.initialized = false;
   if (s_db.stmt_memory_fact_create)
      sqlite3_finalize(s_db.stmt_memory_fact_create);
   if (s_db.stmt_memory_fact_get)
      sqlite3_finalize(s_db.stmt_memory_fact_get);
   if (s_db.stmt_memory_pref_upsert)
      sqlite3_finalize(s_db.stmt_memory_pref_upsert);
   if (s_db.stmt_memory_summary_create)
      sqlite3_finalize(s_db.stmt_memory_summary_create);
   if (s_db.stmt_conv_set_last_extracted)
      sqlite3_finalize(s_db.stmt_conv_set_last_extracted);
   if (s_db.stmt_memory_fact_list)
      sqlite3_finalize(s_db.stmt_memory_fact_list);
   if (s_db.stmt_memory_fact_list_created_desc)
      sqlite3_finalize(s_db.stmt_memory_fact_list_created_desc);
   if (s_db.stmt_memory_fact_list_created_asc)
      sqlite3_finalize(s_db.stmt_memory_fact_list_created_asc);
   if (s_db.stmt_memory_fact_prune_superseded)
      sqlite3_finalize(s_db.stmt_memory_fact_prune_superseded);
   if (s_db.stmt_memory_fact_delete)
      sqlite3_finalize(s_db.stmt_memory_fact_delete);
   if (s_db.stmt_memory_fact_supersede)
      sqlite3_finalize(s_db.stmt_memory_fact_supersede);
   if (s_db.stmt_memory_fact_source_add)
      sqlite3_finalize(s_db.stmt_memory_fact_source_add);
   if (s_db.stmt_memory_pref_source_add)
      sqlite3_finalize(s_db.stmt_memory_pref_source_add);
   if (s_db.stmt_memory_pref_current)
      sqlite3_finalize(s_db.stmt_memory_pref_current);
   if (s_db.stmt_memory_pref_sources_clear)
      sqlite3_finalize(s_db.stmt_memory_pref_sources_clear);
   s_db.stmt_memory_pref_current = NULL;
   s_db.stmt_memory_pref_sources_clear = NULL;
   s_db.stmt_memory_fact_delete = NULL;
   s_db.stmt_memory_fact_source_add = NULL;
   s_db.stmt_memory_pref_source_add = NULL;
   s_db.stmt_memory_fact_create = NULL;
   s_db.stmt_memory_fact_get = NULL;
   s_db.stmt_memory_pref_upsert = NULL;
   s_db.stmt_memory_summary_create = NULL;
   s_db.stmt_conv_set_last_extracted = NULL;
   s_db.stmt_memory_fact_list = NULL;
   s_db.stmt_memory_fact_list_created_desc = NULL;
   s_db.stmt_memory_fact_list_created_asc = NULL;
   memory_db_release_statements_locked(); /* the store's kept statements */
   sqlite3_close(s_db.db);
   s_db.db = NULL;
}

void setUp(void) {
   open_db();
}
void tearDown(void) {
   close_db();
}

/* Run a single-value query and return the integer (or -1 if no row). */
int64_t q_int(const char *sql) {
   sqlite3_stmt *st = NULL;
   int64_t v = -1;
   if (sqlite3_prepare_v2(s_db.db, sql, -1, &st, NULL) == SQLITE_OK &&
       sqlite3_step(st) == SQLITE_ROW) {
      v = sqlite3_column_type(st, 0) == SQLITE_NULL ? 0 : sqlite3_column_int64(st, 0);
   }
   sqlite3_finalize(st);
   return v;
}

void q_exec(const char *sql) {
   char *err = NULL;
   TEST_ASSERT_EQUAL_INT_MESSAGE(SQLITE_OK, sqlite3_exec(s_db.db, sql, NULL, NULL, &err),
                                 err ? err : sql);
}
