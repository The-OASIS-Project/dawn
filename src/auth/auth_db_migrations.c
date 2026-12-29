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
 * the project author(s). Contributions include any modifications,
 * enhancements, or additions to the project. These contributions become
 * part of the project and are adopted by the project author(s).
 *
 * Authentication Database Migration Ladder
 *
 * Owns the per-version migration steps (v3 .. vN) applied on top of the base
 * SCHEMA_SQL.  Split out from auth_db_schema.c to keep that file under the size
 * limits in CLAUDE.md.  The base schema + orchestrator entry point
 * (auth_db_create_schema) stay in auth_db_schema.c; this file is reached only
 * via auth_db_apply_migrations().
 *
 * FILE SIZE (deliberate): this ladder exceeds the 2,500-line hard limit by
 * design and grows monotonically — it is an append-only historical record (one
 * block per shipped schema version, never edited once shipped), so it reads as a
 * changelog rather than active logic.  When it next needs cutting, group the
 * blocks into era helpers (e.g. apply_v1_v40() / apply_v41_vN()) called from
 * auth_db_apply_migrations(); do NOT reflow or merge the historical blocks.
 *
 * SECURITY: All database operations use prepared statements or constant SQL.
 * NEVER use sqlite3_exec() or sqlite3_mprintf() with user input.
 * See: CWE-89, OWASP SQL Injection Prevention Cheat Sheet
 */

#define AUTH_DB_INTERNAL_ALLOWED
#include "auth/auth_db_migrations.h"

#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "auth/auth_db_internal.h"
#include "logging.h"
#include "memory/memory_stem.h"
#include "utils/string_utils.h"

/* How long a login lasted when v10 gave existing rows an expiry (24 hours);
 * fixed here because the migration must keep doing what it did then */
#define V10_SESSION_LIFETIME_SEC (24 * 60 * 60)

/* Apply the per-version migration ladder on top of SCHEMA_SQL.  Bumps
 * schema_version to AUTH_DB_SCHEMA_VERSION only when every gating step
 * succeeded; otherwise holds the version for retry on next boot.  Called by
 * auth_db_create_schema() after the base schema has been (re)created. */
int auth_db_apply_migrations(int current_version, const char *db_path) {
   char *errmsg = NULL;
   int rc = 0;
   /* v3 migration: add persona_mode column to user_settings if missing
    * This handles upgrades from v1 or v2 where the table may exist without this column */
   if (current_version >= 1 && current_version < 3) {
      rc = sqlite3_exec(s_db.db,
                        "ALTER TABLE user_settings ADD COLUMN persona_mode TEXT DEFAULT 'append'",
                        NULL, NULL, &errmsg);
      if (rc != SQLITE_OK) {
         /* Column might already exist or table might not exist yet - not fatal */
         OLOG_INFO("auth_db: v3 migration note: %s (may be normal)", errmsg ? errmsg : "ok");
         sqlite3_free(errmsg);
         errmsg = NULL;
      } else {
         OLOG_INFO("auth_db: added persona_mode column to user_settings");
      }
   }

   /* v5 migration: add context_tokens and context_max columns to conversations
    * Only runs if conversations table already exists (v4+) without these columns */
   if (current_version >= 1 && current_version < 5) {
      rc = sqlite3_exec(s_db.db,
                        "ALTER TABLE conversations ADD COLUMN context_tokens INTEGER DEFAULT 0",
                        NULL, NULL, &errmsg);
      if (rc != SQLITE_OK) {
         OLOG_INFO("auth_db: v5 migration note (context_tokens): %s", errmsg ? errmsg : "ok");
         sqlite3_free(errmsg);
         errmsg = NULL;
      }
      rc = sqlite3_exec(s_db.db,
                        "ALTER TABLE conversations ADD COLUMN context_max INTEGER DEFAULT 0", NULL,
                        NULL, &errmsg);
      if (rc != SQLITE_OK) {
         OLOG_INFO("auth_db: v5 migration note (context_max): %s", errmsg ? errmsg : "ok");
         sqlite3_free(errmsg);
         errmsg = NULL;
      } else {
         OLOG_INFO("auth_db: added context columns to conversations");
      }
   }

   /* v6 migration: update messages table CHECK constraint to include 'tool' role
    * SQLite doesn't support ALTER TABLE to modify constraints, so we recreate the table */
   if (current_version >= 4 && current_version < 6) {
      OLOG_INFO("auth_db: migrating messages table to support 'tool' role");
      const char *migration_sql =
          "BEGIN TRANSACTION;"
          "CREATE TABLE messages_new ("
          "   id INTEGER PRIMARY KEY AUTOINCREMENT,"
          "   conversation_id INTEGER NOT NULL,"
          "   role TEXT NOT NULL CHECK(role IN ('system', 'user', 'assistant', 'tool')),"
          "   content TEXT NOT NULL,"
          "   created_at INTEGER NOT NULL,"
          "   FOREIGN KEY (conversation_id) REFERENCES conversations(id) ON DELETE CASCADE"
          ");"
          "INSERT INTO messages_new SELECT * FROM messages;"
          "DROP TABLE messages;"
          "ALTER TABLE messages_new RENAME TO messages;"
          "CREATE INDEX IF NOT EXISTS idx_messages_conversation ON messages(conversation_id, id "
          "ASC);"
          "COMMIT;";

      rc = sqlite3_exec(s_db.db, migration_sql, NULL, NULL, &errmsg);
      if (rc != SQLITE_OK) {
         OLOG_ERROR("auth_db: v6 migration failed: %s", errmsg ? errmsg : "unknown");
         sqlite3_free(errmsg);
         errmsg = NULL;
         /* Rollback on failure */
         sqlite3_exec(s_db.db, "ROLLBACK;", NULL, NULL, NULL);
      } else {
         OLOG_INFO("auth_db: migrated messages table to v6 (added 'tool' role)");
      }
   }

   /* v7 migration: add continued_from and compaction_summary columns to conversations
    * These support conversation continuation when context compaction occurs */
   if (current_version >= 4 && current_version < 7) {
      rc = sqlite3_exec(s_db.db,
                        "ALTER TABLE conversations ADD COLUMN continued_from INTEGER DEFAULT NULL "
                        "REFERENCES conversations(id) ON DELETE SET NULL",
                        NULL, NULL, &errmsg);
      if (rc != SQLITE_OK) {
         OLOG_INFO("auth_db: v7 migration note (continued_from): %s", errmsg ? errmsg : "ok");
         sqlite3_free(errmsg);
         errmsg = NULL;
      }
      rc = sqlite3_exec(s_db.db,
                        "ALTER TABLE conversations ADD COLUMN compaction_summary TEXT DEFAULT NULL",
                        NULL, NULL, &errmsg);
      if (rc != SQLITE_OK) {
         OLOG_INFO("auth_db: v7 migration note (compaction_summary): %s", errmsg ? errmsg : "ok");
         sqlite3_free(errmsg);
         errmsg = NULL;
      }
      /* Add index for finding child conversations */
      rc = sqlite3_exec(
          s_db.db,
          "CREATE INDEX IF NOT EXISTS idx_conversations_continued ON conversations(continued_from)",
          NULL, NULL, &errmsg);
      if (rc != SQLITE_OK) {
         OLOG_INFO("auth_db: v7 migration note (index): %s", errmsg ? errmsg : "ok");
         sqlite3_free(errmsg);
         errmsg = NULL;
      } else {
         OLOG_INFO("auth_db: added continuation columns to conversations (v7)");
      }
   }

   /* v8 migration: session_metrics table
    * The table is created by SCHEMA_SQL with IF NOT EXISTS, so no explicit
    * migration is needed. Just log the upgrade for existing databases. */
   if (current_version >= 1 && current_version < 8) {
      OLOG_INFO("auth_db: added session_metrics table (v8)");
   }

   /* v9 migration: add theme column to user_settings */
   if (current_version >= 1 && current_version < 9) {
      rc = sqlite3_exec(s_db.db, "ALTER TABLE user_settings ADD COLUMN theme TEXT DEFAULT 'cyan'",
                        NULL, NULL, &errmsg);
      if (rc != SQLITE_OK) {
         OLOG_INFO("auth_db: v9 migration note (theme): %s", errmsg ? errmsg : "ok");
         sqlite3_free(errmsg);
         errmsg = NULL;
      } else {
         OLOG_INFO("auth_db: added theme column to user_settings");
      }
   }

   /* v10 migration: add expires_at column to sessions for "Remember Me" feature
    * Existing sessions get expires_at = last_activity + 24 hours */
   if (current_version >= 1 && current_version < 10) {
      rc = sqlite3_exec(s_db.db, "ALTER TABLE sessions ADD COLUMN expires_at INTEGER", NULL, NULL,
                        &errmsg);
      if (rc != SQLITE_OK) {
         OLOG_INFO("auth_db: v10 migration note (expires_at): %s", errmsg ? errmsg : "ok");
         sqlite3_free(errmsg);
         errmsg = NULL;
      } else {
         /* Set default expires_at for existing sessions (last_activity + the
          * 24 hours a login lasted then) */
         char update_sql[128];
         snprintf(update_sql, sizeof(update_sql),
                  "UPDATE sessions SET expires_at = last_activity + %d WHERE expires_at IS NULL",
                  V10_SESSION_LIFETIME_SEC);
         rc = sqlite3_exec(s_db.db, update_sql, NULL, NULL, &errmsg);
         if (rc != SQLITE_OK) {
            OLOG_WARNING("auth_db: v10 migration (set defaults): %s", errmsg ? errmsg : "ok");
            sqlite3_free(errmsg);
            errmsg = NULL;
         }
         OLOG_INFO("auth_db: added expires_at column to sessions (v10)");
      }
      /* Create index for efficient cleanup queries */
      rc = sqlite3_exec(s_db.db,
                        "CREATE INDEX IF NOT EXISTS idx_sessions_expires ON sessions(expires_at)",
                        NULL, NULL, &errmsg);
      if (rc != SQLITE_OK) {
         OLOG_INFO("auth_db: v10 migration (index): %s", errmsg ? errmsg : "ok");
         sqlite3_free(errmsg);
         errmsg = NULL;
      }
   }

   /* v11 migration: add per-conversation LLM settings columns */
   if (current_version >= 4 && current_version < 11) {
      const char *cols[] = {
         "ALTER TABLE conversations ADD COLUMN llm_type TEXT DEFAULT NULL",
         "ALTER TABLE conversations ADD COLUMN cloud_provider TEXT DEFAULT NULL",
         "ALTER TABLE conversations ADD COLUMN model TEXT DEFAULT NULL",
         "ALTER TABLE conversations ADD COLUMN tools_mode TEXT DEFAULT NULL",
         "ALTER TABLE conversations ADD COLUMN thinking_mode TEXT DEFAULT NULL"
      };
      for (int i = 0; i < 5; i++) {
         rc = sqlite3_exec(s_db.db, cols[i], NULL, NULL, &errmsg);
         if (rc != SQLITE_OK) {
            OLOG_INFO("auth_db: v11 migration note: %s", errmsg ? errmsg : "ok");
            sqlite3_free(errmsg);
            errmsg = NULL;
         }
      }
      OLOG_INFO("auth_db: added LLM settings columns to conversations (v11)");
   }

   /* v12 migration: images table for vision uploads (now superseded by v13) */
   if (current_version >= 1 && current_version < 12) {
      OLOG_INFO("auth_db: added images table for vision uploads (v12)");
   }

   /* v13 migration: add data BLOB column to images table
    * Since v12 images table didn't have the data column, we need to recreate it.
    * Drop existing table (likely empty) and let SCHEMA_SQL recreate with data column. */
   if (current_version == 12) {
      rc = sqlite3_exec(s_db.db, "DROP TABLE IF EXISTS images", NULL, NULL, &errmsg);
      if (rc != SQLITE_OK) {
         OLOG_WARNING("auth_db: v13 migration - failed to drop images: %s", errmsg ? errmsg : "ok");
         sqlite3_free(errmsg);
         errmsg = NULL;
      }
      /* Recreate with data column (from SCHEMA_SQL) */
      const char *images_sql =
          "CREATE TABLE IF NOT EXISTS images ("
          "   id TEXT PRIMARY KEY,"
          "   user_id INTEGER NOT NULL,"
          "   mime_type TEXT NOT NULL,"
          "   size INTEGER NOT NULL,"
          "   data BLOB NOT NULL,"
          "   created_at INTEGER NOT NULL,"
          "   last_accessed INTEGER,"
          "   FOREIGN KEY (user_id) REFERENCES users(id) ON DELETE CASCADE"
          ");"
          "CREATE INDEX IF NOT EXISTS idx_images_user ON images(user_id);"
          "CREATE INDEX IF NOT EXISTS idx_images_created ON images(created_at);";
      rc = sqlite3_exec(s_db.db, images_sql, NULL, NULL, &errmsg);
      if (rc != SQLITE_OK) {
         OLOG_ERROR("auth_db: v13 migration - failed to create images: %s", errmsg ? errmsg : "ok");
         sqlite3_free(errmsg);
         return AUTH_DB_FAILURE;
      }
      OLOG_INFO("auth_db: migrated images table to include BLOB storage (v13)");
   }

   /* v14 migration: add memory system tables
    * Creates memory_facts, memory_preferences, and memory_summaries tables */
   if (current_version >= 1 && current_version < 14) {
      const char *memory_sql =
          /* memory_facts table */
          "CREATE TABLE IF NOT EXISTS memory_facts ("
          "   id INTEGER PRIMARY KEY AUTOINCREMENT,"
          "   user_id INTEGER NOT NULL,"
          "   fact_text TEXT NOT NULL,"
          "   confidence REAL DEFAULT 1.0,"
          "   source TEXT DEFAULT 'inferred',"
          "   created_at INTEGER NOT NULL DEFAULT (strftime('%s','now')),"
          "   last_accessed INTEGER,"
          "   access_count INTEGER DEFAULT 0,"
          "   superseded_by INTEGER,"
          "   FOREIGN KEY (user_id) REFERENCES users(id) ON DELETE CASCADE,"
          "   FOREIGN KEY (superseded_by) REFERENCES memory_facts(id) ON DELETE SET NULL"
          ");"
          "CREATE INDEX IF NOT EXISTS idx_memory_facts_user ON memory_facts(user_id);"
          "CREATE INDEX IF NOT EXISTS idx_memory_facts_confidence ON "
          "memory_facts(user_id, confidence DESC);"

          /* memory_preferences table */
          "CREATE TABLE IF NOT EXISTS memory_preferences ("
          "   id INTEGER PRIMARY KEY AUTOINCREMENT,"
          "   user_id INTEGER NOT NULL,"
          "   category TEXT NOT NULL,"
          "   value TEXT NOT NULL,"
          "   confidence REAL DEFAULT 0.5,"
          "   source TEXT DEFAULT 'inferred',"
          "   created_at INTEGER NOT NULL DEFAULT (strftime('%s','now')),"
          "   updated_at INTEGER NOT NULL DEFAULT (strftime('%s','now')),"
          "   reinforcement_count INTEGER DEFAULT 1,"
          "   FOREIGN KEY (user_id) REFERENCES users(id) ON DELETE CASCADE,"
          "   UNIQUE(user_id, category)"
          ");"

          /* memory_summaries table */
          "CREATE TABLE IF NOT EXISTS memory_summaries ("
          "   id INTEGER PRIMARY KEY AUTOINCREMENT,"
          "   user_id INTEGER NOT NULL,"
          "   session_id TEXT NOT NULL,"
          "   summary TEXT NOT NULL,"
          "   topics TEXT,"
          "   sentiment TEXT,"
          "   created_at INTEGER NOT NULL DEFAULT (strftime('%s','now')),"
          "   message_count INTEGER,"
          "   duration_seconds INTEGER,"
          "   consolidated INTEGER DEFAULT 0,"
          "   FOREIGN KEY (user_id) REFERENCES users(id) ON DELETE CASCADE"
          ");"
          "CREATE INDEX IF NOT EXISTS idx_memory_summaries_user ON "
          "memory_summaries(user_id, created_at DESC);";

      rc = sqlite3_exec(s_db.db, memory_sql, NULL, NULL, &errmsg);
      if (rc != SQLITE_OK) {
         OLOG_ERROR("auth_db: v14 migration - failed to create memory tables: %s",
                    errmsg ? errmsg : "unknown");
         sqlite3_free(errmsg);
         return AUTH_DB_FAILURE;
      }
      OLOG_INFO("auth_db: added memory system tables (v14)");
   }

   /* v15 migration: add deduplication and extraction tracking
    * - normalized_hash for fast duplicate detection in memory_facts
    * - last_extracted_msg_count for incremental extraction in conversations */
   if (current_version >= 1 && current_version < 15) {
      const char *v15_sql =
          "ALTER TABLE memory_facts ADD COLUMN normalized_hash INTEGER DEFAULT 0;"
          "CREATE INDEX IF NOT EXISTS idx_memory_facts_hash ON memory_facts(user_id, "
          "normalized_hash);"
          "ALTER TABLE conversations ADD COLUMN last_extracted_msg_count INTEGER DEFAULT 0;";

      rc = sqlite3_exec(s_db.db, v15_sql, NULL, NULL, &errmsg);
      if (rc != SQLITE_OK) {
         OLOG_ERROR("auth_db: v15 migration failed: %s", errmsg ? errmsg : "unknown");
         sqlite3_free(errmsg);
         return AUTH_DB_FAILURE;
      }
      OLOG_INFO("auth_db: added deduplication and extraction tracking (v15)");
   }

   /* v16 migration: add is_private flag to conversations for privacy mode */
   if (current_version >= 1 && current_version < 16) {
      const char *v16_sql = "ALTER TABLE conversations ADD COLUMN is_private INTEGER DEFAULT 0;";

      rc = sqlite3_exec(s_db.db, v16_sql, NULL, NULL, &errmsg);
      if (rc != SQLITE_OK) {
         OLOG_ERROR("auth_db: v16 migration failed: %s", errmsg ? errmsg : "unknown");
         sqlite3_free(errmsg);
         return AUTH_DB_FAILURE;
      }
      OLOG_INFO("auth_db: added conversation privacy flag (v16)");
   }

   /* v17 migration: add origin column to conversations for voice/webui distinction */
   if (current_version >= 1 && current_version < 17) {
      const char *v17_sql = "ALTER TABLE conversations ADD COLUMN origin TEXT DEFAULT 'webui';";

      rc = sqlite3_exec(s_db.db, v17_sql, NULL, NULL, &errmsg);
      if (rc != SQLITE_OK) {
         OLOG_ERROR("auth_db: v17 migration failed: %s", errmsg ? errmsg : "unknown");
         sqlite3_free(errmsg);
         return AUTH_DB_FAILURE;
      }
      OLOG_INFO("auth_db: added conversation origin column (v17)");
   }

   /* v18 migration: scheduler events table */
   if (current_version >= 1 && current_version < 18) {
      const char *v18_sql = "CREATE TABLE IF NOT EXISTS scheduled_events ("
                            "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
                            "  user_id INTEGER NOT NULL,"
                            "  event_type TEXT NOT NULL DEFAULT 'timer',"
                            "  status TEXT NOT NULL DEFAULT 'pending',"
                            "  name TEXT NOT NULL,"
                            "  message TEXT,"
                            "  fire_at INTEGER NOT NULL,"
                            "  created_at INTEGER NOT NULL,"
                            "  duration_sec INTEGER DEFAULT 0,"
                            "  snoozed_until INTEGER DEFAULT 0,"
                            "  recurrence TEXT DEFAULT 'once',"
                            "  recurrence_days TEXT,"
                            "  original_time TEXT,"
                            "  source_uuid TEXT,"
                            "  source_location TEXT,"
                            "  announce_all INTEGER DEFAULT 0,"
                            "  tool_name TEXT,"
                            "  tool_action TEXT,"
                            "  tool_value TEXT,"
                            "  fired_at INTEGER DEFAULT 0,"
                            "  snooze_count INTEGER DEFAULT 0,"
                            "  FOREIGN KEY (user_id) REFERENCES users(id)"
                            ");"
                            "CREATE INDEX IF NOT EXISTS idx_sched_status_fire "
                            "  ON scheduled_events(status, fire_at);"
                            "CREATE INDEX IF NOT EXISTS idx_sched_user "
                            "  ON scheduled_events(user_id, status);"
                            "CREATE INDEX IF NOT EXISTS idx_sched_user_name "
                            "  ON scheduled_events(user_id, status, name);"
                            "CREATE INDEX IF NOT EXISTS idx_sched_source "
                            "  ON scheduled_events(source_uuid);";

      rc = sqlite3_exec(s_db.db, v18_sql, NULL, NULL, &errmsg);
      if (rc != SQLITE_OK) {
         OLOG_ERROR("auth_db: v18 migration failed: %s", errmsg ? errmsg : "unknown");
         sqlite3_free(errmsg);
         return AUTH_DB_FAILURE;
      }
      OLOG_INFO("auth_db: added scheduled_events table (v18)");
   }

   /* v19 migration: semantic memory embeddings + entity/relation tables */
   if (current_version >= 1 && current_version < 19) {
      const char *v19_sql =
          /* Add embedding columns to existing memory_facts table */
          "ALTER TABLE memory_facts ADD COLUMN embedding BLOB DEFAULT NULL;"
          "ALTER TABLE memory_facts ADD COLUMN embedding_norm REAL DEFAULT NULL;"

          /* Entity table (populated in Phase S4, created now for schema stability) */
          "CREATE TABLE IF NOT EXISTS memory_entities ("
          "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
          "  user_id INTEGER NOT NULL,"
          "  name TEXT NOT NULL,"
          "  entity_type TEXT NOT NULL,"
          "  canonical_name TEXT NOT NULL,"
          "  embedding BLOB DEFAULT NULL,"
          "  embedding_norm REAL DEFAULT NULL,"
          "  first_seen INTEGER NOT NULL DEFAULT (strftime('%s','now')),"
          "  last_seen INTEGER,"
          "  mention_count INTEGER DEFAULT 1,"
          "  FOREIGN KEY (user_id) REFERENCES users(id) ON DELETE CASCADE,"
          "  UNIQUE(user_id, canonical_name)"
          ");"
          "CREATE INDEX IF NOT EXISTS idx_memory_entities_user "
          "  ON memory_entities(user_id);"

          /* Relation triples (populated in Phase S4, created now) */
          "CREATE TABLE IF NOT EXISTS memory_relations ("
          "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
          "  user_id INTEGER NOT NULL,"
          "  subject_entity_id INTEGER NOT NULL,"
          "  relation TEXT NOT NULL,"
          "  object_entity_id INTEGER,"
          "  object_value TEXT,"
          "  fact_id INTEGER,"
          "  confidence REAL DEFAULT 0.8,"
          "  created_at INTEGER NOT NULL DEFAULT (strftime('%s','now')),"
          "  FOREIGN KEY (user_id) REFERENCES users(id) ON DELETE CASCADE,"
          "  FOREIGN KEY (subject_entity_id) REFERENCES memory_entities(id) ON DELETE CASCADE,"
          "  FOREIGN KEY (object_entity_id) REFERENCES memory_entities(id) ON DELETE SET NULL,"
          "  FOREIGN KEY (fact_id) REFERENCES memory_facts(id) ON DELETE SET NULL"
          ");"
          "CREATE INDEX IF NOT EXISTS idx_memory_relations_subject "
          "  ON memory_relations(subject_entity_id);"
          "CREATE INDEX IF NOT EXISTS idx_memory_relations_object "
          "  ON memory_relations(object_entity_id);"
          "CREATE INDEX IF NOT EXISTS idx_memory_relations_user "
          "  ON memory_relations(user_id);";

      rc = sqlite3_exec(s_db.db, v19_sql, NULL, NULL, &errmsg);
      if (rc != SQLITE_OK) {
         OLOG_ERROR("auth_db: v19 migration failed: %s", errmsg ? errmsg : "unknown");
         sqlite3_free(errmsg);
         return AUTH_DB_FAILURE;
      }
      OLOG_INFO("auth_db: added embedding columns and entity/relation tables (v19)");
   }

   /* v20 migration: satellite_mappings table for persistent satellite-to-user mappings */
   if (current_version >= 1 && current_version < 20) {
      const char *v20_sql =
          "CREATE TABLE IF NOT EXISTS satellite_mappings ("
          "  uuid TEXT PRIMARY KEY,"
          "  name TEXT NOT NULL DEFAULT '',"
          "  location TEXT NOT NULL DEFAULT '',"
          "  ha_area TEXT DEFAULT '',"
          "  user_id INTEGER DEFAULT NULL,"
          "  tier INTEGER DEFAULT 1,"
          "  last_seen INTEGER DEFAULT 0,"
          "  created_at INTEGER NOT NULL,"
          "  enabled INTEGER DEFAULT 1,"
          "  FOREIGN KEY (user_id) REFERENCES users(id) ON DELETE SET NULL"
          ");"
          "CREATE INDEX IF NOT EXISTS idx_satellite_user ON satellite_mappings(user_id);";

      rc = sqlite3_exec(s_db.db, v20_sql, NULL, NULL, &errmsg);
      if (rc != SQLITE_OK) {
         OLOG_ERROR("auth_db: v20 migration failed: %s", errmsg ? errmsg : "unknown");
         sqlite3_free(errmsg);
         return AUTH_DB_FAILURE;
      }
      OLOG_INFO("auth_db: added satellite_mappings table (v20)");
   }

   /* v21 migration: fix satellite_mappings FK (DEFAULT 0 -> DEFAULT NULL, SET NULL) */
   if (current_version >= 20 && current_version < 21) {
      const char *v21_sql =
          "BEGIN TRANSACTION;"
          "CREATE TABLE IF NOT EXISTS satellite_mappings_new ("
          "  uuid TEXT PRIMARY KEY,"
          "  name TEXT NOT NULL DEFAULT '',"
          "  location TEXT NOT NULL DEFAULT '',"
          "  ha_area TEXT DEFAULT '',"
          "  user_id INTEGER DEFAULT NULL,"
          "  tier INTEGER DEFAULT 1,"
          "  last_seen INTEGER DEFAULT 0,"
          "  created_at INTEGER NOT NULL,"
          "  enabled INTEGER DEFAULT 1,"
          "  FOREIGN KEY (user_id) REFERENCES users(id) ON DELETE SET NULL"
          ");"
          "INSERT INTO satellite_mappings_new SELECT uuid, name, location, ha_area,"
          "  CASE WHEN user_id = 0 THEN NULL ELSE user_id END,"
          "  tier, last_seen, created_at, enabled FROM satellite_mappings;"
          "DROP TABLE satellite_mappings;"
          "ALTER TABLE satellite_mappings_new RENAME TO satellite_mappings;"
          "CREATE INDEX IF NOT EXISTS idx_satellite_user ON satellite_mappings(user_id);"
          "COMMIT;";

      rc = sqlite3_exec(s_db.db, v21_sql, NULL, NULL, &errmsg);
      if (rc != SQLITE_OK) {
         OLOG_ERROR("auth_db: v21 migration failed: %s", errmsg ? errmsg : "unknown");
         sqlite3_free(errmsg);
         return AUTH_DB_FAILURE;
      }
      OLOG_INFO("auth_db: fixed satellite_mappings FK constraints (v21)");
   }

   /* v22 migration: documents and document_chunks tables for RAG search */
   if (current_version >= 1 && current_version < 22) {
      const char *v22_sql =
          "CREATE TABLE IF NOT EXISTS documents ("
          "  id INTEGER PRIMARY KEY,"
          "  user_id INTEGER,"
          "  filename TEXT NOT NULL,"
          "  filepath TEXT NOT NULL,"
          "  filetype TEXT NOT NULL,"
          "  file_hash TEXT NOT NULL,"
          "  num_chunks INTEGER NOT NULL,"
          "  is_global INTEGER DEFAULT 0,"
          "  created_at INTEGER NOT NULL,"
          "  FOREIGN KEY(user_id) REFERENCES users(id) ON DELETE CASCADE"
          ");"
          "CREATE TABLE IF NOT EXISTS document_chunks ("
          "  id INTEGER PRIMARY KEY,"
          "  document_id INTEGER NOT NULL,"
          "  chunk_index INTEGER NOT NULL,"
          "  text TEXT NOT NULL,"
          "  embedding BLOB NOT NULL,"
          "  embedding_norm REAL NOT NULL,"
          "  FOREIGN KEY(document_id) REFERENCES documents(id) ON DELETE CASCADE"
          ");"
          "CREATE INDEX IF NOT EXISTS idx_doc_chunks_doc ON document_chunks(document_id);"
          "CREATE INDEX IF NOT EXISTS idx_documents_user ON documents(user_id);"
          "CREATE INDEX IF NOT EXISTS idx_documents_hash ON documents(file_hash);";

      rc = sqlite3_exec(s_db.db, v22_sql, NULL, NULL, &errmsg);
      if (rc != SQLITE_OK) {
         OLOG_ERROR("auth_db: v22 migration failed: %s", errmsg ? errmsg : "unknown");
         sqlite3_free(errmsg);
         return AUTH_DB_FAILURE;
      }
      OLOG_INFO("auth_db: added documents and document_chunks tables (v22)");
   }

   /* v23 migration: calendar tables for CalDAV integration */
   if (current_version >= 1 && current_version < 23) {
      const char *v23_sql =
          "CREATE TABLE IF NOT EXISTS calendar_accounts ("
          "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
          "  user_id INTEGER NOT NULL,"
          "  name TEXT NOT NULL,"
          "  caldav_url TEXT NOT NULL,"
          "  username TEXT NOT NULL,"
          "  encrypted_password BLOB NOT NULL,"
          "  auth_type TEXT DEFAULT 'basic',"
          "  principal_url TEXT DEFAULT '',"
          "  calendar_home_url TEXT DEFAULT '',"
          "  enabled INTEGER DEFAULT 1,"
          "  read_only INTEGER DEFAULT 0,"
          "  last_sync INTEGER DEFAULT 0,"
          "  sync_interval_sec INTEGER DEFAULT 900,"
          "  created_at INTEGER NOT NULL,"
          "  FOREIGN KEY(user_id) REFERENCES users(id) ON DELETE CASCADE"
          ");"
          "CREATE TABLE IF NOT EXISTS calendar_calendars ("
          "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
          "  account_id INTEGER NOT NULL,"
          "  caldav_path TEXT NOT NULL,"
          "  display_name TEXT DEFAULT '',"
          "  color TEXT DEFAULT '',"
          "  is_active INTEGER DEFAULT 1,"
          "  ctag TEXT DEFAULT '',"
          "  created_at INTEGER NOT NULL,"
          "  FOREIGN KEY(account_id) REFERENCES calendar_accounts(id) ON DELETE CASCADE"
          ");"
          "CREATE TABLE IF NOT EXISTS calendar_events ("
          "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
          "  calendar_id INTEGER NOT NULL,"
          "  uid TEXT NOT NULL,"
          "  etag TEXT DEFAULT '',"
          "  summary TEXT DEFAULT '',"
          "  description TEXT DEFAULT '',"
          "  location TEXT DEFAULT '',"
          "  dtstart INTEGER DEFAULT 0,"
          "  dtend INTEGER DEFAULT 0,"
          "  duration_sec INTEGER DEFAULT 0,"
          "  all_day INTEGER DEFAULT 0,"
          "  dtstart_date TEXT DEFAULT '',"
          "  dtend_date TEXT DEFAULT '',"
          "  rrule TEXT DEFAULT '',"
          "  raw_ical TEXT,"
          "  last_synced INTEGER DEFAULT 0,"
          "  FOREIGN KEY(calendar_id) REFERENCES calendar_calendars(id) ON DELETE CASCADE"
          ");"
          "CREATE UNIQUE INDEX IF NOT EXISTS idx_cal_events_uid "
          "  ON calendar_events(calendar_id, uid);"
          "CREATE TABLE IF NOT EXISTS calendar_occurrences ("
          "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
          "  event_id INTEGER NOT NULL,"
          "  dtstart INTEGER DEFAULT 0,"
          "  dtend INTEGER DEFAULT 0,"
          "  all_day INTEGER DEFAULT 0,"
          "  dtstart_date TEXT DEFAULT '',"
          "  dtend_date TEXT DEFAULT '',"
          "  summary TEXT DEFAULT '',"
          "  location TEXT DEFAULT '',"
          "  is_override INTEGER DEFAULT 0,"
          "  is_cancelled INTEGER DEFAULT 0,"
          "  recurrence_id TEXT DEFAULT '',"
          "  FOREIGN KEY(event_id) REFERENCES calendar_events(id) ON DELETE CASCADE"
          ");"
          "CREATE INDEX IF NOT EXISTS idx_cal_occ_event ON calendar_occurrences(event_id);"
          "CREATE INDEX IF NOT EXISTS idx_cal_occ_time ON calendar_occurrences(dtstart, dtend);"
          "CREATE INDEX IF NOT EXISTS idx_cal_occ_date ON calendar_occurrences(dtstart_date);"
          "CREATE INDEX IF NOT EXISTS idx_cal_acct_user ON calendar_accounts(user_id);";

      rc = sqlite3_exec(s_db.db, v23_sql, NULL, NULL, &errmsg);
      if (rc != SQLITE_OK) {
         OLOG_ERROR("auth_db: v23 migration failed: %s", errmsg ? errmsg : "unknown");
         sqlite3_free(errmsg);
         return AUTH_DB_FAILURE;
      }
      OLOG_INFO("auth_db: added calendar tables (v23)");
   }

   /* v24 migration: add read_only flag to calendar_accounts */
   if (current_version >= 23 && current_version < 24) {
      const char *v24_sql = "ALTER TABLE calendar_accounts ADD COLUMN read_only INTEGER DEFAULT 0;";
      rc = sqlite3_exec(s_db.db, v24_sql, NULL, NULL, &errmsg);
      if (rc != SQLITE_OK) {
         OLOG_ERROR("auth_db: v24 migration failed: %s", errmsg ? errmsg : "unknown");
         sqlite3_free(errmsg);
         return AUTH_DB_FAILURE;
      }
      OLOG_INFO("auth_db: added calendar read_only column (v24)");
   }

   /* v25 migration: OAuth token storage + calendar account OAuth support */
   if (current_version >= 1 && current_version < 25) {
      const char *v25_sql = "CREATE TABLE IF NOT EXISTS oauth_tokens ("
                            "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
                            "  user_id INTEGER NOT NULL,"
                            "  provider TEXT NOT NULL,"
                            "  account_key TEXT NOT NULL,"
                            "  encrypted_data BLOB NOT NULL,"
                            "  encrypted_data_len INTEGER NOT NULL,"
                            "  scopes TEXT DEFAULT '',"
                            "  created_at INTEGER NOT NULL,"
                            "  updated_at INTEGER NOT NULL,"
                            "  FOREIGN KEY(user_id) REFERENCES users(id) ON DELETE CASCADE,"
                            "  UNIQUE(user_id, provider, account_key)"
                            ");"
                            "CREATE INDEX IF NOT EXISTS idx_oauth_user_provider "
                            "  ON oauth_tokens(user_id, provider);";

      rc = sqlite3_exec(s_db.db, v25_sql, NULL, NULL, &errmsg);
      if (rc != SQLITE_OK) {
         OLOG_ERROR("auth_db: v25 migration (oauth_tokens) failed: %s",
                    errmsg ? errmsg : "unknown");
         sqlite3_free(errmsg);
         return AUTH_DB_FAILURE;
      }

      /* Add oauth_account_key column to calendar_accounts */
      rc = sqlite3_exec(
          s_db.db, "ALTER TABLE calendar_accounts ADD COLUMN oauth_account_key TEXT DEFAULT ''",
          NULL, NULL, &errmsg);
      if (rc != SQLITE_OK) {
         OLOG_INFO("auth_db: v25 migration note (oauth_account_key): %s", errmsg ? errmsg : "ok");
         sqlite3_free(errmsg);
         errmsg = NULL;
      }

      OLOG_INFO("auth_db: added oauth_tokens table and calendar OAuth support (v25)");
   }

   /* v26 migration: contacts table + email_accounts table */
   if (current_version >= 1 && current_version < 26) {
      const char *v26_sql =
          "CREATE TABLE IF NOT EXISTS contacts ("
          "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
          "  user_id INTEGER NOT NULL,"
          "  entity_id INTEGER NOT NULL,"
          "  field_type TEXT NOT NULL,"
          "  value TEXT NOT NULL,"
          "  label TEXT DEFAULT '',"
          "  created_at INTEGER NOT NULL,"
          "  FOREIGN KEY(user_id) REFERENCES users(id) ON DELETE CASCADE,"
          "  FOREIGN KEY(entity_id) REFERENCES memory_entities(id) ON DELETE CASCADE"
          ");"
          "CREATE INDEX IF NOT EXISTS idx_contacts_entity ON contacts(entity_id);"
          "CREATE INDEX IF NOT EXISTS idx_contacts_user_type ON contacts(user_id, field_type);"
          "CREATE TABLE IF NOT EXISTS email_accounts ("
          "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
          "  user_id INTEGER NOT NULL,"
          "  name TEXT NOT NULL,"
          "  imap_server TEXT NOT NULL,"
          "  imap_port INTEGER DEFAULT 993,"
          "  imap_ssl INTEGER DEFAULT 1,"
          "  smtp_server TEXT NOT NULL,"
          "  smtp_port INTEGER DEFAULT 465,"
          "  smtp_ssl INTEGER DEFAULT 1,"
          "  username TEXT NOT NULL,"
          "  display_name TEXT DEFAULT '',"
          "  encrypted_password BLOB,"
          "  encrypted_password_len INTEGER DEFAULT 0,"
          "  auth_type TEXT DEFAULT 'app_password',"
          "  oauth_account_key TEXT DEFAULT '',"
          "  enabled INTEGER DEFAULT 1,"
          "  read_only INTEGER DEFAULT 0,"
          "  max_recent INTEGER DEFAULT 10,"
          "  max_body_chars INTEGER DEFAULT 4000,"
          "  created_at INTEGER NOT NULL,"
          "  FOREIGN KEY(user_id) REFERENCES users(id) ON DELETE CASCADE"
          ");"
          "CREATE INDEX IF NOT EXISTS idx_email_acct_user ON email_accounts(user_id);";

      rc = sqlite3_exec(s_db.db, v26_sql, NULL, NULL, &errmsg);
      if (rc != SQLITE_OK) {
         OLOG_ERROR("auth_db: v26 migration (contacts + email_accounts) failed: %s",
                    errmsg ? errmsg : "unknown");
         sqlite3_free(errmsg);
         return AUTH_DB_FAILURE;
      }

      OLOG_INFO("auth_db: added contacts and email_accounts tables (v26)");
   }

   /* v27 migration: add title_locked column to conversations for auto-title feature */
   if (current_version >= 4 && current_version < 27) {
      rc = sqlite3_exec(s_db.db,
                        "ALTER TABLE conversations ADD COLUMN title_locked INTEGER DEFAULT 0", NULL,
                        NULL, &errmsg);
      if (rc != SQLITE_OK) {
         OLOG_INFO("auth_db: v27 migration note (title_locked): %s", errmsg ? errmsg : "ok");
         sqlite3_free(errmsg);
         errmsg = NULL;
      } else {
         OLOG_INFO("auth_db: added title_locked column to conversations (v27)");
      }
   }

   /* v28 migration: add source_client_type to scheduled_events for notification routing */
   if (current_version >= 18 && current_version < 28) {
      rc = sqlite3_exec(
          s_db.db, "ALTER TABLE scheduled_events ADD COLUMN source_client_type INTEGER DEFAULT 0",
          NULL, NULL, &errmsg);
      if (rc != SQLITE_OK) {
         OLOG_INFO("auth_db: v28 migration note (source_client_type): %s", errmsg ? errmsg : "ok");
         sqlite3_free(errmsg);
         errmsg = NULL;
      } else {
         OLOG_INFO("auth_db: added source_client_type to scheduled_events (v28)");
      }
   }

   /* v29 migration: phone call and SMS log tables */
   if (current_version >= 1 && current_version < 29) {
      const char *v29_sql = "CREATE TABLE IF NOT EXISTS phone_call_log ("
                            "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
                            "  user_id INTEGER NOT NULL,"
                            "  direction INTEGER NOT NULL,"
                            "  number TEXT NOT NULL,"
                            "  contact_name TEXT DEFAULT '',"
                            "  duration_sec INTEGER DEFAULT 0,"
                            "  timestamp INTEGER NOT NULL,"
                            "  status INTEGER NOT NULL"
                            ");"
                            "CREATE INDEX IF NOT EXISTS idx_phone_call_user_ts "
                            "  ON phone_call_log(user_id, timestamp DESC);"
                            "CREATE TABLE IF NOT EXISTS phone_sms_log ("
                            "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
                            "  user_id INTEGER NOT NULL,"
                            "  direction INTEGER NOT NULL,"
                            "  number TEXT NOT NULL,"
                            "  contact_name TEXT DEFAULT '',"
                            "  body TEXT NOT NULL,"
                            "  timestamp INTEGER NOT NULL,"
                            "  read INTEGER DEFAULT 0"
                            ");"
                            "CREATE INDEX IF NOT EXISTS idx_phone_sms_user_ts "
                            "  ON phone_sms_log(user_id, timestamp DESC);"
                            "CREATE INDEX IF NOT EXISTS idx_phone_sms_unread "
                            "  ON phone_sms_log(user_id, read) WHERE read = 0;";

      rc = sqlite3_exec(s_db.db, v29_sql, NULL, NULL, &errmsg);
      if (rc != SQLITE_OK) {
         OLOG_ERROR("auth_db: v29 migration (phone tables) failed: %s",
                    errmsg ? errmsg : "unknown");
         sqlite3_free(errmsg);
         errmsg = NULL;
      } else {
         OLOG_INFO("auth_db: added phone_call_log and phone_sms_log tables (v29)");
      }
   }

   /* v30 migration: image store BLOB → filesystem + phone_sms_log image_id column
    * Export image BLOBs to <data_dir>/images/ files, rebuild table without BLOB column.
    * Also add image_id column to phone_sms_log for MMS attachment references. */
   if (current_version >= 12 && current_version < 30) {
      /* Derive images directory from db_path parent */
      char images_dir[PATH_MAX];
      char db_path_copy[PATH_MAX];
      safe_strscpy(db_path_copy, db_path);
      char *parent = dirname(db_path_copy);
      snprintf(images_dir, sizeof(images_dir), "%s/images", parent);

      /* Create images directory */
      if (mkdir(images_dir, 0750) != 0 && errno != EEXIST) {
         OLOG_ERROR("auth_db: v30 migration - failed to create %s: %s", images_dir,
                    strerror(errno));
         return AUTH_DB_FAILURE;
      }

      /* Export BLOBs to files */
      sqlite3_stmt *export_stmt = NULL;
      rc = sqlite3_prepare_v2(s_db.db,
                              "SELECT id, mime_type, data FROM images WHERE data IS NOT NULL", -1,
                              &export_stmt, NULL);
      if (rc != SQLITE_OK) {
         OLOG_ERROR("auth_db: v30 migration - prepare export failed: %s", sqlite3_errmsg(s_db.db));
         return AUTH_DB_FAILURE;
      }

      int exported = 0;
      int export_failed = 0;
      while (sqlite3_step(export_stmt) == SQLITE_ROW) {
         const char *id = (const char *)sqlite3_column_text(export_stmt, 0);
         const char *mime = (const char *)sqlite3_column_text(export_stmt, 1);
         const void *blob = sqlite3_column_blob(export_stmt, 2);
         int blob_size = sqlite3_column_bytes(export_stmt, 2);

         if (!id || !blob || blob_size <= 0)
            continue;

         /* Determine file extension from MIME */
         const char *ext = "bin";
         if (mime) {
            if (strcmp(mime, "image/jpeg") == 0)
               ext = "jpg";
            else if (strcmp(mime, "image/png") == 0)
               ext = "png";
            else if (strcmp(mime, "image/gif") == 0)
               ext = "gif";
            else if (strcmp(mime, "image/webp") == 0)
               ext = "webp";
         }

         /* Write to tmp file, fsync, rename for atomicity */
         char filepath[PATH_MAX + 32];
         char tmppath[PATH_MAX + 32];
         snprintf(filepath, sizeof(filepath), "%s/%s.%s", images_dir, id, ext);
         snprintf(tmppath, sizeof(tmppath), "%s/.%s.%s.tmp", images_dir, id, ext);

         int fd = open(tmppath, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0640);
         if (fd < 0) {
            OLOG_WARNING("auth_db: v30 migration - failed to create %s: %s", tmppath,
                         strerror(errno));
            export_failed++;
            continue;
         }

         const unsigned char *wp = (const unsigned char *)blob;
         size_t remaining = (size_t)blob_size;
         bool write_ok = true;
         while (remaining > 0) {
            ssize_t written = write(fd, wp, remaining);
            if (written < 0) {
               if (errno == EINTR)
                  continue;
               OLOG_WARNING("auth_db: v30 migration - write failed for %s: %s", id,
                            strerror(errno));
               write_ok = false;
               break;
            }
            wp += written;
            remaining -= (size_t)written;
         }
         if (!write_ok) {
            close(fd);
            unlink(tmppath);
            export_failed++;
            continue;
         }

         fsync(fd);
         close(fd);

         if (rename(tmppath, filepath) != 0) {
            OLOG_WARNING("auth_db: v30 migration - rename failed for %s: %s", id, strerror(errno));
            unlink(tmppath);
            export_failed++;
            continue;
         }

         exported++;
      }
      sqlite3_finalize(export_stmt);

      if (export_failed > 0) {
         OLOG_ERROR("auth_db: v30 migration - %d/%d images failed to export", export_failed,
                    exported + export_failed);
         return AUTH_DB_FAILURE;
      }

      /* Rebuild images table without BLOB column (transactional) */
      const char *v30_images_sql =
          "BEGIN TRANSACTION;"
          "DROP TABLE IF EXISTS images_new;"
          "CREATE TABLE images_new ("
          "   id TEXT PRIMARY KEY,"
          "   user_id INTEGER NOT NULL,"
          "   source INTEGER NOT NULL DEFAULT 0,"
          "   retention_policy INTEGER NOT NULL DEFAULT 0,"
          "   mime_type TEXT NOT NULL,"
          "   size INTEGER NOT NULL,"
          "   filename TEXT NOT NULL,"
          "   created_at INTEGER NOT NULL,"
          "   last_accessed INTEGER,"
          "   FOREIGN KEY (user_id) REFERENCES users(id) ON DELETE CASCADE"
          ");"
          "INSERT INTO images_new (id, user_id, source, retention_policy, mime_type, size, "
          "filename, created_at, last_accessed) "
          "SELECT id, user_id, 0, 0, mime_type, size, "
          "id || '.' || CASE mime_type "
          "  WHEN 'image/jpeg' THEN 'jpg' "
          "  WHEN 'image/png' THEN 'png' "
          "  WHEN 'image/gif' THEN 'gif' "
          "  WHEN 'image/webp' THEN 'webp' "
          "  ELSE 'bin' END, "
          "created_at, last_accessed FROM images;"
          "DROP TABLE images;"
          "ALTER TABLE images_new RENAME TO images;"
          "CREATE INDEX IF NOT EXISTS idx_images_user ON images(user_id);"
          "CREATE INDEX IF NOT EXISTS idx_images_created ON images(created_at);"
          "CREATE INDEX IF NOT EXISTS idx_images_retention ON images(retention_policy);"
          "COMMIT;";

      rc = sqlite3_exec(s_db.db, v30_images_sql, NULL, NULL, &errmsg);
      if (rc != SQLITE_OK) {
         OLOG_ERROR("auth_db: v30 migration (images table rebuild) failed: %s",
                    errmsg ? errmsg : "unknown");
         sqlite3_free(errmsg);
         sqlite3_exec(s_db.db, "ROLLBACK;", NULL, NULL, NULL);
         return AUTH_DB_FAILURE;
      }

      OLOG_INFO("auth_db: migrated %d images from BLOB to filesystem (v30)", exported);
   }

   /* v30 migration: add image_id to phone_sms_log (for MMS attachments) */
   if (current_version >= 29 && current_version < 30) {
      rc = sqlite3_exec(s_db.db, "ALTER TABLE phone_sms_log ADD COLUMN image_id TEXT DEFAULT NULL",
                        NULL, NULL, &errmsg);
      if (rc != SQLITE_OK) {
         OLOG_WARNING("auth_db: v30 migration (sms image_id) failed: %s",
                      errmsg ? errmsg : "unknown");
         sqlite3_free(errmsg);
         errmsg = NULL;
      } else {
         OLOG_INFO("auth_db: added image_id column to phone_sms_log (v30)");
      }
   }

   /* v31 migration: add photo_id to memory_entities for contact photos */
   if (current_version >= 19 && current_version < 31) {
      rc = sqlite3_exec(s_db.db,
                        "ALTER TABLE memory_entities ADD COLUMN photo_id TEXT DEFAULT NULL", NULL,
                        NULL, &errmsg);
      if (rc != SQLITE_OK) {
         OLOG_WARNING("auth_db: v31 migration (entity photo_id) failed: %s",
                      errmsg ? errmsg : "unknown");
         sqlite3_free(errmsg);
         errmsg = NULL;
      } else {
         OLOG_INFO("auth_db: added photo_id column to memory_entities (v31)");
      }
   }

   /* v32 migration: missed_notifications table for offline-user notification queue */
   if (current_version >= 1 && current_version < 32) {
      const char *v32_sql = "CREATE TABLE IF NOT EXISTS missed_notifications ("
                            "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
                            "  user_id INTEGER NOT NULL,"
                            "  event_id INTEGER NOT NULL,"
                            "  event_type TEXT NOT NULL,"
                            "  status TEXT NOT NULL,"
                            "  name TEXT NOT NULL,"
                            "  message TEXT,"
                            "  fire_at INTEGER NOT NULL,"
                            "  conversation_id INTEGER DEFAULT 0,"
                            "  created_at INTEGER NOT NULL,"
                            "  FOREIGN KEY (user_id) REFERENCES users(id) ON DELETE CASCADE"
                            ");"
                            "CREATE INDEX IF NOT EXISTS idx_missed_notif_user "
                            "  ON missed_notifications(user_id, created_at);";
      rc = sqlite3_exec(s_db.db, v32_sql, NULL, NULL, &errmsg);
      if (rc != SQLITE_OK) {
         OLOG_ERROR("auth_db: v32 migration (missed_notifications) failed: %s",
                    errmsg ? errmsg : "unknown");
         sqlite3_free(errmsg);
         return AUTH_DB_FAILURE;
      }
      OLOG_INFO("auth_db: added missed_notifications table (v32)");
   }

   /* v33 migration: temporal validity columns on memory_relations.
    * NULL = open-ended (no bound).  "currently true" predicate:
    *   valid_to IS NULL OR valid_to > strftime('%s','now')
    * Future relation-decay implementations should skip rows where valid_to is set
    * and in the past — those are historical facts, not stale beliefs. */
   if (current_version >= 19 && current_version < 33) {
      const char *v33_sql = "ALTER TABLE memory_relations ADD COLUMN valid_from INTEGER "
                            "  DEFAULT NULL;"
                            "ALTER TABLE memory_relations ADD COLUMN valid_to INTEGER "
                            "  DEFAULT NULL;"
                            "CREATE INDEX IF NOT EXISTS idx_memory_relations_user_validity "
                            "  ON memory_relations(user_id, valid_to);"
                            "CREATE INDEX IF NOT EXISTS idx_memory_relations_subject_open "
                            "  ON memory_relations(subject_entity_id, relation) "
                            "  WHERE valid_to IS NULL;";
      rc = sqlite3_exec(s_db.db, v33_sql, NULL, NULL, &errmsg);
      if (rc != SQLITE_OK) {
         /* Column may already exist if a previous migration partially ran — log and continue. */
         OLOG_WARNING("auth_db: v33 migration (memory_relations validity) returned: %s",
                      errmsg ? errmsg : "unknown");
         sqlite3_free(errmsg);
         errmsg = NULL;
      } else {
         OLOG_INFO("auth_db: added valid_from/valid_to to memory_relations (v33)");
      }
   }

   /* v34 migration: fact category column + per-user backfill gate.
    * categories_backfilled_at = 0 means embedding-centroid classification has not yet run
    * for that user; the user's next complete embedding-backfill pass runs it. */
   if (current_version >= 1 && current_version < 34) {
      const char *v34_sql = "ALTER TABLE memory_facts ADD COLUMN category TEXT NOT NULL "
                            "  DEFAULT 'general';"
                            "ALTER TABLE users ADD COLUMN categories_backfilled_at INTEGER "
                            "  DEFAULT 0;";
      rc = sqlite3_exec(s_db.db, v34_sql, NULL, NULL, &errmsg);
      if (rc != SQLITE_OK) {
         OLOG_WARNING("auth_db: v34 migration (fact category) returned: %s",
                      errmsg ? errmsg : "unknown");
         sqlite3_free(errmsg);
         errmsg = NULL;
      } else {
         OLOG_INFO("auth_db: added category column + backfill gate (v34)");
      }
   }

   /* v35 migration: per-chunk created_at for temporal-query scoring.  0 = unknown
    * (chunk gets no proximity boost).  Backfill from documents.created_at would
    * be a follow-up — for v1, only chunks ingested after this migration get a
    * timestamp; older chunks default to 0 and behave as before. */
   if (current_version >= 22 && current_version < 35) {
      const char *v35_sql = "ALTER TABLE document_chunks ADD COLUMN created_at INTEGER "
                            "  NOT NULL DEFAULT 0;";
      rc = sqlite3_exec(s_db.db, v35_sql, NULL, NULL, &errmsg);
      if (rc != SQLITE_OK) {
         OLOG_WARNING("auth_db: v35 migration (chunk created_at) returned: %s",
                      errmsg ? errmsg : "unknown");
         sqlite3_free(errmsg);
         errmsg = NULL;
      } else {
         OLOG_INFO("auth_db: added created_at to document_chunks (v35)");
      }
   }

   /* v36 migration: per-conversation reasoning_effort lock.  Without this column
    * the locked-settings restore on page refresh forgets the user's chosen
    * effort and the dropdown snaps back to the global default ("low").
    *
    * No lower bound on current_version: a DB at v10 will run the v11 block
    * above (which adds the conversations LLM-lock columns) AND this v36 block
    * in the same startup. `current_version` is captured once and not bumped
    * between migration blocks, so a `>= 11` guard here would incorrectly skip
    * the column add on v10-or-earlier DBs. ALTER TABLE errors (e.g. if the
    * column already exists on a concurrent path) are logged and swallowed, so
    * the migration is idempotent.  A fresh database (current_version 0) already
    * has the column from SCHEMA_SQL. */
   if (current_version > 0 && current_version < 36) {
      const char *v36_sql =
          "ALTER TABLE conversations ADD COLUMN reasoning_effort TEXT DEFAULT NULL;";
      rc = sqlite3_exec(s_db.db, v36_sql, NULL, NULL, &errmsg);
      if (rc != SQLITE_OK) {
         OLOG_WARNING("auth_db: v36 migration (reasoning_effort) returned: %s",
                      errmsg ? errmsg : "unknown");
         sqlite3_free(errmsg);
         errmsg = NULL;
      } else {
         OLOG_INFO("auth_db: added reasoning_effort to conversations (v36)");
      }
   }

   /* v37 migration: backfill document_chunks.created_at from parent document.
    * Legacy chunks (ingested before v35 added created_at) have created_at = 0,
    * which forfeits temporal-query scoring.  Inherit the parent document's
    * created_at as a reasonable proxy.  Idempotent (WHERE created_at = 0).
    * Lower bound >= 35: the created_at column only exists from v35 onward. */
   if (current_version >= 35 && current_version < 37) {
      const char *v37_sql = "UPDATE document_chunks SET created_at = "
                            "(SELECT d.created_at FROM documents d "
                            "WHERE d.id = document_chunks.document_id) "
                            "WHERE created_at = 0;";
      rc = sqlite3_exec(s_db.db, v37_sql, NULL, NULL, &errmsg);
      if (rc != SQLITE_OK) {
         OLOG_WARNING("auth_db: v37 migration (chunk created_at backfill): %s",
                      errmsg ? errmsg : "unknown");
         sqlite3_free(errmsg);
         errmsg = NULL;
      } else {
         int affected = sqlite3_changes(s_db.db);
         OLOG_INFO("auth_db: backfilled created_at on %d document chunks (v37)", affected);
      }
   }

   /* v38 migration: summary_nodes table for LCM Phase 4 (hierarchical summaries).
    * Each compaction creates a node linking to its predecessor, enabling multi-resolution
    * drill-down via the context_expand tool. */
   if (current_version < 38) {
      const char *v38_sql =
          "CREATE TABLE IF NOT EXISTS summary_nodes ("
          "id INTEGER PRIMARY KEY AUTOINCREMENT, "
          "conversation_id INTEGER NOT NULL, "
          "prior_node_id INTEGER, "
          "depth INTEGER NOT NULL DEFAULT 0, "
          "msg_id_start INTEGER NOT NULL, "
          "msg_id_end INTEGER NOT NULL, "
          "level INTEGER NOT NULL DEFAULT 0, "
          "summary_text TEXT NOT NULL, "
          "token_count INTEGER, "
          "created_at INTEGER, "
          "FOREIGN KEY (conversation_id) REFERENCES conversations(id) ON DELETE CASCADE, "
          "FOREIGN KEY (prior_node_id) REFERENCES summary_nodes(id) ON DELETE SET NULL)";
      rc = sqlite3_exec(s_db.db, v38_sql, NULL, NULL, &errmsg);
      if (rc != SQLITE_OK) {
         OLOG_ERROR("auth_db: v38 migration (summary_nodes) failed: %s",
                    errmsg ? errmsg : "unknown");
         sqlite3_free(errmsg);
         return AUTH_DB_FAILURE;
      }
      OLOG_INFO("auth_db: created summary_nodes table (v38)");
   }

   /* v39 migration: extraction recovery tracking on conversations.
    * extraction_attempts: incremented before each recovery trigger, reset on success.
    *   Capped by config max_attempts to prevent poison-pill loops.
    * extraction_last_attempt_at: unix timestamp of last recovery attempt (0 = never).
    * The `>= 1` guard mirrors v3-v17 — fresh installs (current_version == 0) get
    * the columns from SCHEMA_SQL and don't need the ALTER. */
   if (current_version >= 1 && current_version < 39) {
      const char *v39_attempts =
          "ALTER TABLE conversations ADD COLUMN extraction_attempts INTEGER DEFAULT 0";
      rc = sqlite3_exec(s_db.db, v39_attempts, NULL, NULL, &errmsg);
      if (rc != SQLITE_OK && !(errmsg && strstr(errmsg, "duplicate column"))) {
         OLOG_WARNING("auth_db: v39 migration (extraction_attempts) returned: %s",
                      errmsg ? errmsg : "unknown");
      }
      sqlite3_free(errmsg);
      errmsg = NULL;

      const char *v39_last =
          "ALTER TABLE conversations ADD COLUMN extraction_last_attempt_at INTEGER DEFAULT 0";
      rc = sqlite3_exec(s_db.db, v39_last, NULL, NULL, &errmsg);
      if (rc != SQLITE_OK && !(errmsg && strstr(errmsg, "duplicate column"))) {
         OLOG_WARNING("auth_db: v39 migration (extraction_last_attempt_at) returned: %s",
                      errmsg ? errmsg : "unknown");
      }
      sqlite3_free(errmsg);
      errmsg = NULL;

      OLOG_INFO("auth_db: added extraction recovery columns (v39)");
   }

   /* v40 migration: memory provenance + ID-based extraction cursor.
    * source_conversation_id / source_msg_id_start / source_msg_id_end link
    * each extracted item back to the message range that produced it.
    * last_extracted_msg_id is the role-agnostic extraction cursor (replaces
    * the count-based cursor on fresh paths going forward; count retained for
    * back-compat one release cycle).
    * Note: migrated DBs omit the FK clause — SQLite cannot add FKs retroactively.
    * Fresh installs get the FK via SCHEMA_SQL. */
   if (current_version >= 1 && current_version < 40) {
      /* Wrap in a transaction so a crash mid-migration leaves the schema clean.
       * Each ALTER is idempotent via duplicate-column check on re-run. */
      rc = sqlite3_exec(s_db.db, "BEGIN IMMEDIATE", NULL, NULL, &errmsg);
      if (rc != SQLITE_OK) {
         OLOG_WARNING("auth_db: v40 migration BEGIN failed: %s", errmsg ? errmsg : "unknown");
         sqlite3_free(errmsg);
         errmsg = NULL;
      } else {
         static const char *const v40_alters[] = {
            "ALTER TABLE memory_facts       ADD COLUMN source_conversation_id INTEGER DEFAULT NULL",
            "ALTER TABLE memory_facts       ADD COLUMN source_msg_id_start    INTEGER DEFAULT NULL",
            "ALTER TABLE memory_facts       ADD COLUMN source_msg_id_end      INTEGER DEFAULT NULL",
            "ALTER TABLE memory_relations   ADD COLUMN source_conversation_id INTEGER DEFAULT NULL",
            "ALTER TABLE memory_relations   ADD COLUMN source_msg_id_start    INTEGER DEFAULT NULL",
            "ALTER TABLE memory_relations   ADD COLUMN source_msg_id_end      INTEGER DEFAULT NULL",
            "ALTER TABLE memory_summaries   ADD COLUMN source_conversation_id INTEGER DEFAULT NULL",
            "ALTER TABLE memory_summaries   ADD COLUMN source_msg_id_start    INTEGER DEFAULT NULL",
            "ALTER TABLE memory_summaries   ADD COLUMN source_msg_id_end      INTEGER DEFAULT NULL",
            "ALTER TABLE memory_preferences ADD COLUMN source_conversation_id INTEGER DEFAULT NULL",
            "ALTER TABLE memory_preferences ADD COLUMN source_msg_id_start    INTEGER DEFAULT NULL",
            "ALTER TABLE memory_preferences ADD COLUMN source_msg_id_end      INTEGER DEFAULT NULL",
            /* one SQL statement split across lines */
            // NOLINTNEXTLINE(bugprone-suspicious-missing-comma)
            "ALTER TABLE conversations      ADD COLUMN last_extracted_msg_id  INTEGER NOT NULL "
            "DEFAULT 0",
            NULL,
         };
         for (int ai = 0; v40_alters[ai]; ai++) {
            char *v40_err = NULL;
            int v40_rc = sqlite3_exec(s_db.db, v40_alters[ai], NULL, NULL, &v40_err);
            if (v40_rc != SQLITE_OK && !(v40_err && strstr(v40_err, "duplicate column"))) {
               OLOG_WARNING("auth_db: v40 migration ALTER failed: %s",
                            v40_err ? v40_err : "unknown");
            }
            sqlite3_free(v40_err);
         }
         rc = sqlite3_exec(s_db.db, "COMMIT", NULL, NULL, &errmsg);
         if (rc != SQLITE_OK) {
            OLOG_WARNING("auth_db: v40 migration COMMIT failed: %s", errmsg ? errmsg : "unknown");
            sqlite3_free(errmsg);
            errmsg = NULL;
         }
         OLOG_INFO("auth_db: added memory provenance columns + last_extracted_msg_id (v40)");
      }
   }

   /* v41 migration: system_metadata table + users.embeddings_model_id.
    * system_metadata is a generic key/value store for daemon-level state.
    * embeddings_model_id mirrors the categories_backfilled_at pattern — NULL
    * means the user's embeddings pre-date the current model and need recomputing. */
   if (current_version >= 1 && current_version < 41) {
      rc = sqlite3_exec(s_db.db,
                        "BEGIN IMMEDIATE;"
                        "CREATE TABLE IF NOT EXISTS system_metadata ("
                        "   key   TEXT PRIMARY KEY,"
                        "   value TEXT NOT NULL"
                        ");"
                        "COMMIT;",
                        NULL, NULL, &errmsg);
      if (rc != SQLITE_OK) {
         OLOG_WARNING("auth_db: v41 migration (system_metadata) returned: %s",
                      errmsg ? errmsg : "unknown");
         sqlite3_free(errmsg);
         errmsg = NULL;
         sqlite3_exec(s_db.db, "ROLLBACK", NULL, NULL, NULL);
      } else {
         OLOG_INFO("auth_db: created system_metadata table (v41)");
      }

      rc = sqlite3_exec(s_db.db,
                        "ALTER TABLE users ADD COLUMN embeddings_model_id TEXT DEFAULT NULL", NULL,
                        NULL, &errmsg);
      if (rc != SQLITE_OK && !(errmsg && strstr(errmsg, "duplicate column"))) {
         OLOG_WARNING("auth_db: v41 migration (embeddings_model_id) returned: %s",
                      errmsg ? errmsg : "unknown");
      }
      sqlite3_free(errmsg);
      errmsg = NULL;
      OLOG_INFO("auth_db: added embeddings_model_id to users (v41)");
   }

   /* v42 migration: conversations.anchor_date for cat-2 temporal extraction.
    * Holds the conversation's logical anchor timestamp (epoch seconds).  Production
    * conv_db_create_* writers populate at insert with time(NULL); the bench harness
    * passes session_X_date_time so LoCoMo's synthetic anchors flow through.  Read by
    * memory_extraction.c when building the prompt so the LLM can resolve relative
    * temporal phrases ("yesterday", "last month", "five years ago") against it.
    *
    * Default 0 (= ANCHOR_DATE_NONE) for legacy rows; the extraction prompt omits
    * the anchor line when this is 0.  The literal-constant default is required for
    * SQLite's O(1) metadata-only ALTER path — switching to strftime() or
    * CURRENT_TIMESTAMP would silently regress this to a full-table rewrite under
    * the auth_db lock at startup.  See atlas/dawn/memory/CAT2_TEMPORAL.md L1+L5. */
   if (current_version >= 1 && current_version < 42) {
      rc = sqlite3_exec(
          s_db.db, "ALTER TABLE conversations ADD COLUMN anchor_date INTEGER NOT NULL DEFAULT 0",
          NULL, NULL, &errmsg);
      if (rc != SQLITE_OK && !(errmsg && strstr(errmsg, "duplicate column"))) {
         OLOG_WARNING("auth_db: v42 migration (anchor_date) returned: %s",
                      errmsg ? errmsg : "unknown");
      } else {
         OLOG_INFO("auth_db: added anchor_date to conversations (v42)");
      }
      sqlite3_free(errmsg);
      errmsg = NULL;
   }

   /* v43 migration: entity-merge / user-identity-dedup workstream.
    *   memory_entities.canonical_id  — soft alias self-FK (NULL = self is canonical).
    *                                   ON DELETE SET NULL so dropping a canonical
    *                                   demotes its aliases to canonical rather than
    *                                   cascade-deleting them.
    *   memory_entities.is_user_self  — exactly-one-per-user flag, enforced by the
    *                                   partial UNIQUE index in the post-migration block.
    *   memory_entity_aliases         — append-only audit log for soft/hard merges.
    *   memory_entity_merge_proposals — review band staging for the Phase 2 auto-merge
    *                                   gate.
    * Both ALTER ADD COLUMNs use literal-constant defaults (NULL and 0) so SQLite
    * takes the O(1) metadata-only path — no full-table rewrite under the auth_db
    * lock at startup.  See atlas/dawn/memory/ENTITY_MERGE_DESIGN.md §3. */
   if (current_version >= 1 && current_version < 43) {
      rc = sqlite3_exec(s_db.db,
                        "ALTER TABLE memory_entities ADD COLUMN canonical_id INTEGER DEFAULT NULL "
                        "REFERENCES memory_entities(id) ON DELETE SET NULL",
                        NULL, NULL, &errmsg);
      if (rc != SQLITE_OK && !(errmsg && strstr(errmsg, "duplicate column"))) {
         OLOG_WARNING("auth_db: v43 migration (canonical_id) returned: %s",
                      errmsg ? errmsg : "unknown");
      } else {
         OLOG_INFO("auth_db: added canonical_id to memory_entities (v43)");
      }
      sqlite3_free(errmsg);
      errmsg = NULL;

      rc = sqlite3_exec(
          s_db.db, "ALTER TABLE memory_entities ADD COLUMN is_user_self INTEGER NOT NULL DEFAULT 0",
          NULL, NULL, &errmsg);
      if (rc != SQLITE_OK && !(errmsg && strstr(errmsg, "duplicate column"))) {
         OLOG_WARNING("auth_db: v43 migration (is_user_self) returned: %s",
                      errmsg ? errmsg : "unknown");
      } else {
         OLOG_INFO("auth_db: added is_user_self to memory_entities (v43)");
      }
      sqlite3_free(errmsg);
      errmsg = NULL;

      const char *v43_tables_sql =
          "CREATE TABLE IF NOT EXISTS memory_entity_aliases ("
          "  id                    INTEGER PRIMARY KEY AUTOINCREMENT,"
          "  user_id               INTEGER NOT NULL,"
          "  source_entity_id      INTEGER,"
          "  target_entity_id      INTEGER NOT NULL,"
          "  source_canonical_name TEXT NOT NULL,"
          "  target_canonical_name TEXT NOT NULL,"
          "  link_kind             TEXT NOT NULL,"
          "  reason                TEXT NOT NULL,"
          "  composite_score       REAL,"
          "  evidence_json         TEXT,"
          "  linked_at             INTEGER NOT NULL,"
          "  consolidated_at       INTEGER,"
          "  unlinked_at           INTEGER,"
          "  unlink_reason         TEXT,"
          "  FOREIGN KEY (user_id)          REFERENCES users(id)           ON DELETE CASCADE,"
          "  FOREIGN KEY (source_entity_id) REFERENCES memory_entities(id) ON DELETE SET NULL,"
          "  FOREIGN KEY (target_entity_id) REFERENCES memory_entities(id) ON DELETE SET NULL"
          ");"
          "CREATE TABLE IF NOT EXISTS memory_entity_merge_proposals ("
          "  id               INTEGER PRIMARY KEY AUTOINCREMENT,"
          "  user_id          INTEGER NOT NULL,"
          "  source_entity_id INTEGER NOT NULL,"
          "  target_entity_id INTEGER NOT NULL,"
          "  composite_score  REAL NOT NULL,"
          "  evidence_json    TEXT NOT NULL,"
          "  proposed_at      INTEGER NOT NULL,"
          "  resolved_at      INTEGER,"
          "  resolution       TEXT,"
          "  FOREIGN KEY (user_id)          REFERENCES users(id)           ON DELETE CASCADE,"
          "  FOREIGN KEY (source_entity_id) REFERENCES memory_entities(id) ON DELETE CASCADE,"
          "  FOREIGN KEY (target_entity_id) REFERENCES memory_entities(id) ON DELETE CASCADE"
          ");";

      rc = sqlite3_exec(s_db.db, v43_tables_sql, NULL, NULL, &errmsg);
      if (rc != SQLITE_OK) {
         OLOG_ERROR("auth_db: v43 migration (alias tables) failed: %s",
                    errmsg ? errmsg : "unknown");
         sqlite3_free(errmsg);
         return AUTH_DB_FAILURE;
      }
      OLOG_INFO("auth_db: created memory_entity_aliases + memory_entity_merge_proposals (v43)");
   }

   /* v44 migration: user-identity fields on the users table.
    *   real_name         — required by the link-user-self synthetic-seed path
    *                       (gate enforced in memory_alias_link_user_self_run).
    *                       Surfaced in WebUI Settings → User → Real name.
    *   preferred_address — optional comma-separated forms; injected into the
    *                       LLM system prompt as "When you address them
    *                       directly, use any of: ..." (prompt_identity_text).
    *   identity_aliases  — optional newline-separated list of alternate names
    *                       (nicknames, formal names, email handles).  Parsed
    *                       at use-site (split on \n, strip whitespace, drop
    *                       empties, dedupe case-insensitive).  Feeds both the
    *                       system prompt and the synthetic-self resolver token
    *                       set in Phase 1.5 Ckpt B.
    * All three are nullable TEXT with DEFAULT NULL — literal-constant default
    * → SQLite's O(1) metadata-only ALTER TABLE path so startup doesn't take a
    * full-table rewrite under the auth_db lock. */
   if (current_version >= 1 && current_version < 44) {
      rc = sqlite3_exec(s_db.db, "ALTER TABLE users ADD COLUMN real_name TEXT DEFAULT NULL", NULL,
                        NULL, &errmsg);
      if (rc != SQLITE_OK && !(errmsg && strstr(errmsg, "duplicate column"))) {
         OLOG_WARNING("auth_db: v44 migration (real_name) returned: %s",
                      errmsg ? errmsg : "unknown");
      } else {
         OLOG_INFO("auth_db: added real_name to users (v44)");
      }
      sqlite3_free(errmsg);
      errmsg = NULL;

      rc = sqlite3_exec(s_db.db, "ALTER TABLE users ADD COLUMN preferred_address TEXT DEFAULT NULL",
                        NULL, NULL, &errmsg);
      if (rc != SQLITE_OK && !(errmsg && strstr(errmsg, "duplicate column"))) {
         OLOG_WARNING("auth_db: v44 migration (preferred_address) returned: %s",
                      errmsg ? errmsg : "unknown");
      } else {
         OLOG_INFO("auth_db: added preferred_address to users (v44)");
      }
      sqlite3_free(errmsg);
      errmsg = NULL;

      rc = sqlite3_exec(s_db.db, "ALTER TABLE users ADD COLUMN identity_aliases TEXT DEFAULT NULL",
                        NULL, NULL, &errmsg);
      if (rc != SQLITE_OK && !(errmsg && strstr(errmsg, "duplicate column"))) {
         OLOG_WARNING("auth_db: v44 migration (identity_aliases) returned: %s",
                      errmsg ? errmsg : "unknown");
      } else {
         OLOG_INFO("auth_db: added identity_aliases to users (v44)");
      }
      sqlite3_free(errmsg);
      errmsg = NULL;
   }

   /* v45: semantic search on memory_summaries.  Adds an `embedding BLOB`
    * column on memory_summaries (NULL default — existing rows stay
    * unembedded; the recompute worker backfills on next boot the same way
    * it handles facts and entities after a model swap).
    *
    * Literal-constant default → SQLite's O(1) ALTER fast path, no row
    * rewrite. */
   if (current_version >= 1 && current_version < 45) {
      rc = sqlite3_exec(s_db.db,
                        "ALTER TABLE memory_summaries ADD COLUMN embedding BLOB DEFAULT NULL", NULL,
                        NULL, &errmsg);
      if (rc != SQLITE_OK && !(errmsg && strstr(errmsg, "duplicate column"))) {
         OLOG_WARNING("auth_db: v45 migration (memory_summaries.embedding) returned: %s",
                      errmsg ? errmsg : "unknown");
      } else {
         OLOG_INFO("auth_db: added embedding column to memory_summaries (v45)");
      }
      sqlite3_free(errmsg);
      errmsg = NULL;
   }

   /* v46: force a recompute pass for every user so the v45-added summary
    * embedding column gets backfilled.  The recompute worker's model_id
    * gate only fires when the embedding *model* changes — adding a new
    * embedding column doesn't change that, so without this nudge the
    * historical summaries stay unembedded indefinitely and the semantic
    * summary adapter only sees rows created after v45 ships.
    *
    * Side effect: every user's facts + entities also get re-embedded.
    * Wasted work, but bounded (the dev's ~2k facts + 300 entities + 270
    * summaries take ~10 seconds total against the local ONNX engine).
    * Justified by avoiding the per-pass-metadata refactor that the
    * recompute "all-three-or-redo-all" trade-off comment in
    * src/memory/memory_embed_recompute.c references. */
   if (current_version >= 1 && current_version < 46) {
      rc = sqlite3_exec(s_db.db, "UPDATE users SET embeddings_model_id = NULL", NULL, NULL,
                        &errmsg);
      if (rc != SQLITE_OK) {
         OLOG_WARNING("auth_db: v46 migration (reset embeddings_model_id) returned: %s",
                      errmsg ? errmsg : "unknown");
      } else {
         OLOG_INFO("auth_db: reset users.embeddings_model_id to trigger v45 summary "
                   "embedding backfill (v46)");
      }
      sqlite3_free(errmsg);
      errmsg = NULL;
   }

   /* v47 migration: add memory_facts.subject_entity_id as a hard FK from each
    * fact to the entity it's about.  Backfill from existing memory_relations
    * rows where fact_id is set — that captures the ~17% of facts that already
    * have a linked relation.  The remaining ~83% stay NULL until a re-extract
    * under the current extraction prompt populates them at insert time.  A
    * follow-up migration tightens NOT NULL once backfill + re-extract complete.
    *
    * Why: facts carry an entity FK so graph traversal can go fact → entity
    * directly without the relations table hop, AND so the entity-merge
    * resolver's cascading effects apply to facts the same way they apply to
    * relations.
    *
    * NULLABLE during the migration window — re-extract uses the new prompt
    * which fills subject_entity_id at insert time via the existing entity
    * resolver, so the column populates organically as users use the system.
    *
    * Literal-NULL default → SQLite O(1) ALTER fast path. */
   if (current_version >= 1 && current_version < 47) {
      rc = sqlite3_exec(
          s_db.db, "ALTER TABLE memory_facts ADD COLUMN subject_entity_id INTEGER DEFAULT NULL",
          NULL, NULL, &errmsg);
      if (rc != SQLITE_OK && !(errmsg && strstr(errmsg, "duplicate column"))) {
         OLOG_WARNING("auth_db: v47 migration (memory_facts.subject_entity_id) returned: %s",
                      errmsg ? errmsg : "unknown");
      } else {
         OLOG_INFO("auth_db: added subject_entity_id column to memory_facts (v47)");
      }
      sqlite3_free(errmsg);
      errmsg = NULL;

      /* Backfill from memory_relations.  For each fact that has at least one
       * linked relation, copy the subject_entity_id of that relation onto the
       * fact.  When a fact has multiple linked relations (typical), MIN() is
       * a stable deterministic pick — the subject of the lowest-id linked
       * relation, which is usually the primary relation emitted first by the
       * extraction LLM.  Facts with no linked relations stay NULL and rely
       * on re-extraction to populate. */
      rc = sqlite3_exec(s_db.db,
                        "UPDATE memory_facts "
                        "   SET subject_entity_id = ("
                        "     SELECT MIN(r.subject_entity_id) "
                        "       FROM memory_relations r "
                        "      WHERE r.fact_id = memory_facts.id "
                        "        AND r.subject_entity_id IS NOT NULL"
                        "   ) "
                        " WHERE subject_entity_id IS NULL",
                        NULL, NULL, &errmsg);
      if (rc != SQLITE_OK) {
         OLOG_WARNING("auth_db: v47 migration (backfill subject_entity_id) returned: %s",
                      errmsg ? errmsg : "unknown");
      } else {
         OLOG_INFO(
             "auth_db: backfilled memory_facts.subject_entity_id from linked relations (v47)");
      }
      sqlite3_free(errmsg);
      errmsg = NULL;
   }

   /* v48 migration: BM25 keyword index via FTS5 virtual table.
    * docs/MEM0_ARCHITECTURAL_PARITY.md Phase 1.  Algorithm + sigmoid
    * normalization adapted from mem0ai/mem0 (Apache-2.0).  See NOTICE.
    *
    * Tracks v48_ok across both CREATE and backfill — only allows the
    * schema_version bump below if BOTH succeed.  Without this, a
    * transient CREATE failure would leave the DB advertised as v48 with
    * no FTS5 table; subsequent boots would skip the migration block,
    * prepare_statements would fail on stmt_memory_fact_search_bm25 prep,
    * and the daemon would refuse to start with no operator-visible
    * recovery path. */
   /* v48 is OK without running the migration block in two cases:
    * (a) DB is already at v48 or newer (nothing to do).
    * (b) Fresh install (current_version == 0) — SCHEMA_SQL creates the
    *     memory_facts_fts virtual table directly, so the migration block
    *     (which only fires on >= 1 && < 48) is correctly skipped and
    *     the schema_version bump still needs to proceed. */
   bool v48_ok = (current_version >= 48) || (current_version == 0);
   if (current_version >= 1 && current_version < 48) {
      rc = sqlite3_exec(s_db.db,
                        "CREATE VIRTUAL TABLE IF NOT EXISTS memory_facts_fts USING fts5("
                        "   fact_stems,"
                        "   tokenize='unicode61 remove_diacritics 2',"
                        "   content=''"
                        ")",
                        NULL, NULL, &errmsg);
      if (rc != SQLITE_OK) {
         OLOG_ERROR("auth_db: v48 migration (memory_facts_fts CREATE) failed: %s — "
                    "leaving schema_version at %d so next boot retries",
                    errmsg ? errmsg : "unknown", current_version);
         sqlite3_free(errmsg);
         errmsg = NULL;
      } else {
         OLOG_INFO("auth_db: created memory_facts_fts virtual table (v48)");

         /* Backfill from existing memory_facts.  Stemming runs in C —
          * SQL triggers can't call libstemmer.  Wrap the inserts in a
          * single transaction so the backfill is atomic across thousands
          * of rows. */
         (void)memory_stem_init();
         int backfill_count = 0;
         int backfill_errors = 0;
         sqlite3_stmt *select_stmt = NULL;
         sqlite3_stmt *insert_stmt = NULL;
         int prep_rc = sqlite3_prepare_v2(s_db.db, "SELECT id, fact_text FROM memory_facts", -1,
                                          &select_stmt, NULL);
         if (prep_rc == SQLITE_OK) {
            prep_rc = sqlite3_prepare_v2(
                s_db.db, "INSERT INTO memory_facts_fts(rowid, fact_stems) VALUES (?, ?)", -1,
                &insert_stmt, NULL);
         }
         int commit_rc = SQLITE_DONE;
         if (prep_rc == SQLITE_OK) {
            (void)sqlite3_exec(s_db.db, "BEGIN IMMEDIATE", NULL, NULL, NULL);
            while (sqlite3_step(select_stmt) == SQLITE_ROW) {
               int64_t fid = sqlite3_column_int64(select_stmt, 0);
               const unsigned char *txt = sqlite3_column_text(select_stmt, 1);
               char stems[MEMORY_FACT_STEMS_MAX];
               int n_stems = memory_stem_string((const char *)txt, stems, sizeof(stems));
               sqlite3_reset(insert_stmt);
               sqlite3_bind_int64(insert_stmt, 1, fid);
               sqlite3_bind_text(insert_stmt, 2, stems, -1, SQLITE_TRANSIENT);
               if (sqlite3_step(insert_stmt) != SQLITE_DONE) {
                  backfill_errors++;
               } else if (n_stems > 0) {
                  backfill_count++;
               }
            }
            commit_rc = sqlite3_exec(s_db.db, "COMMIT", NULL, NULL, NULL);
            if (commit_rc != SQLITE_OK) {
               /* COMMIT failed (e.g. SQLITE_BUSY / IO) — roll back so the
                * connection returns to autocommit instead of leaving an open
                * transaction that would hold locks and taint later startup SQL.
                * schema_version stays unbumped below, so the next boot retries. */
               (void)sqlite3_exec(s_db.db, "ROLLBACK", NULL, NULL, NULL);
            }
         }
         if (select_stmt)
            sqlite3_finalize(select_stmt);
         if (insert_stmt)
            sqlite3_finalize(insert_stmt);
         /* Promote log level when partial-failure occurred so operators
          * see it. */
         if (backfill_errors > 0) {
            OLOG_WARNING("auth_db: v48 BM25 backfill PARTIAL: %d indexed, %d failed — "
                         "some facts will not surface via BM25 keyword search until next "
                         "fact_create writes a new memory_facts_fts row or a manual rebuild",
                         backfill_count, backfill_errors);
         } else {
            OLOG_INFO("auth_db: v48 BM25 backfill complete: %d facts indexed", backfill_count);
         }
         /* Mark v48 successful only when prep, commit, and statement
          * preparation all came through cleanly.  Partial backfill (some
          * errors but commit succeeded) still advances the version —
          * those rows just won't surface until a manual rebuild; not
          * worth blocking the entire migration. */
         if (prep_rc == SQLITE_OK && commit_rc == SQLITE_OK) {
            v48_ok = true;
         } else {
            OLOG_ERROR("auth_db: v48 migration COMMIT or statement prep failed — "
                       "leaving schema_version at %d so next boot retries",
                       current_version);
         }
      }
   }

   /* v49 migration: deduplicate memory_relations + enforce partial UNIQUE on
    * open edges.  Background: extraction's production write path
    * (memory_db_relation_supersede Phase 3) was a plain INSERT, so the same
    * (subject, predicate, object) edge accreted a new row on every re-witness.
    * Live measurement on the dev's DB: 1335 rows in the Jon equivalence class,
    * 1008 distinct tuples — 24% duplication, top offender (Jon, working_on, DAWN)
    * × 49.  Facts dedup via paraphrase-merge, entities via UNIQUE+upsert;
    * relations were the outlier.  This migration closes the gap.
    *
    * Strategy: ALTER outside transaction (SQLite ALTER-in-transaction limitation
    * prior to 3.35), then in one BEGIN IMMEDIATE —
    *   Step 1 — stamp winners: UPDATE the MIN(id) row of each open
    *       duplicate group with mention_count = group size + confidence = MAX.
    *   Step 2 — refresh winner provenance: row-valued UPDATE pulling
    *       source_* / fact_id from the row with MAX(id) inside each group.
    *       One SELECT subquery so all four columns come from the SAME source
    *       row (architecture-review H1 fix).
    *   Step 3 — DELETE non-winner duplicates via correlated EXISTS
    *       (w.id < d.id).  EXISTS avoids the temp B-tree GROUP BY that
    *       NOT IN (SELECT MIN(id) GROUP BY ...) would materialize; both forms
    *       are mechanically equivalent, EXISTS scales linearly at 50k+ rows
    *       (embedded-efficiency-reviewer MED-1 fix).
    *   Step 4 — CREATE UNIQUE INDEX idx_memory_relations_unique_open
    *       partial-scoped to valid_to IS NULL.  Future inserts upsert against
    *       it via the stmt_memory_relation_create ON CONFLICT clause.
    *
    * Scope: WHERE valid_to IS NULL only.  Closed historical rows may
    * legitimately repeat (married_to(A) → divorced → married_to(B) →
    * divorced → married_to(A) is a real lifecycle).  Matches the v33
    * idx_memory_relations_subject_open partial-index precedent.
    *
    * Ordering invariant: Steps 1/2/3/4 MUST stay in the same transaction.
    * If an extraction worker fires between Step 3 (DELETE losers) and Step 4
    * (CREATE UNIQUE INDEX), it could re-insert a duplicate before the index
    * can reject it.  auth_db_init runs migrations BEFORE prepare_statements
    * (and before any worker thread is spawned), so this is already safe,
    * but the comment is load-bearing for any future refactor that splits
    * migration phases.
    *
    * Index-dependency invariant: Steps 1, 2, and 3 all rely on the v33
    * idx_memory_relations_subject_open partial index for performance.
    * EXPLAIN QUERY PLAN against the schema picks it for the outer scan AND
    * every correlated subquery.  Do NOT drop the v33 index inside this
    * migration block — the drop is a separate version-bump follow-up once
    * v49's unique-open index has soaked.
    *
    * Failure-mode cascade: if v49_sql fails and ROLLBACK fires, duplicates
    * remain in the table.  v49_ok stays false → schema_version stays at 48.
    * The fresh-install index pass below ALSO fails to create
    * idx_memory_relations_unique_open (duplicates still violate the UNIQUE),
    * logging OLOG_WARNING.  stmt_memory_relation_create prepare then fails
    * (ON CONFLICT requires the index), so auth_db_prepare_statements returns
    * AUTH_DB_FAILURE and the daemon aborts startup.  This is intentional —
    * the daemon cannot run v49 logic without a deduplicated table.  Fix the
    * underlying error (look earlier in the log for the OLOG_ERROR), restart,
    * and the migration re-runs cleanly on next boot.
    *
    * SQLite version requirements: ON CONFLICT(cols) WHERE expr (upsert
    * against partial UNIQUE) needs >= 3.24; the row-valued UPDATE in Step 2
    * needs >= 3.15.  Jetson and CI Docker base ship 3.37+, well above. */
   bool v49_ok = (current_version >= 49) || (current_version == 0);
   if (current_version >= 1 && current_version < 49) {
      /* ALTER outside transaction (SQLite limitation prior to 3.35; safe at
       * any version since DEFAULT is a literal constant → O(1) fast path).
       * Tolerate "duplicate column" if a previous boot ran the ALTER but
       * crashed before the transaction below committed. */
      rc = sqlite3_exec(s_db.db,
                        "ALTER TABLE memory_relations "
                        "ADD COLUMN mention_count INTEGER NOT NULL DEFAULT 1",
                        NULL, NULL, &errmsg);
      if (rc != SQLITE_OK) {
         bool benign = (errmsg && strstr(errmsg, "duplicate column"));
         if (!benign) {
            OLOG_ERROR("auth_db: v49 ALTER (mention_count column) failed: %s",
                       errmsg ? errmsg : "unknown");
            sqlite3_free(errmsg);
            return AUTH_DB_FAILURE;
         }
         sqlite3_free(errmsg);
         errmsg = NULL;
      }

      rc = sqlite3_exec(s_db.db, "BEGIN IMMEDIATE", NULL, NULL, &errmsg);
      if (rc != SQLITE_OK) {
         OLOG_ERROR("auth_db: v49 BEGIN failed: %s", errmsg ? errmsg : "unknown");
         sqlite3_free(errmsg);
         return AUTH_DB_FAILURE;
      }

      /* Snapshot pre-state for the boot-log delta line. */
      int pre_open_count = 0;
      sqlite3_stmt *count_stmt = NULL;
      if (sqlite3_prepare_v2(s_db.db,
                             "SELECT COUNT(*) FROM memory_relations WHERE valid_to IS NULL", -1,
                             &count_stmt, NULL) == SQLITE_OK) {
         if (sqlite3_step(count_stmt) == SQLITE_ROW) {
            pre_open_count = sqlite3_column_int(count_stmt, 0);
         }
         sqlite3_finalize(count_stmt);
      }

      /* Group key throughout: (user_id, subject_entity_id, relation,
       * COALESCE(object_entity_id, 0), COALESCE(object_value, '')) WHERE valid_to IS NULL.
       * COALESCE wrappers mirror the partial UNIQUE index expression so
       * NULL-object-entity-id and NULL-object-value resolve consistently
       * across grouping and conflict-target. */
      const char *v49_sql =
          /* Step 1: stamp winners.  MIN(id) row per group gets the count +
           * MAX(confidence).  Groups of size 1 fall through harmlessly
           * (mention_count stays at the ALTER default of 1). */
          "UPDATE memory_relations AS w SET "
          "  mention_count = ("
          "    SELECT COUNT(*) FROM memory_relations d "
          "     WHERE d.user_id = w.user_id "
          "       AND d.subject_entity_id = w.subject_entity_id "
          "       AND d.relation = w.relation "
          "       AND COALESCE(d.object_entity_id, 0) = COALESCE(w.object_entity_id, 0) "
          "       AND COALESCE(d.object_value, '') = COALESCE(w.object_value, '') "
          "       AND d.valid_to IS NULL), "
          "  confidence = ("
          "    SELECT MAX(d.confidence) FROM memory_relations d "
          "     WHERE d.user_id = w.user_id "
          "       AND d.subject_entity_id = w.subject_entity_id "
          "       AND d.relation = w.relation "
          "       AND COALESCE(d.object_entity_id, 0) = COALESCE(w.object_entity_id, 0) "
          "       AND COALESCE(d.object_value, '') = COALESCE(w.object_value, '') "
          "       AND d.valid_to IS NULL) "
          "WHERE w.valid_to IS NULL "
          "  AND w.id = (SELECT MIN(d.id) FROM memory_relations d "
          "               WHERE d.user_id = w.user_id "
          "                 AND d.subject_entity_id = w.subject_entity_id "
          "                 AND d.relation = w.relation "
          "                 AND COALESCE(d.object_entity_id, 0) = COALESCE(w.object_entity_id, 0) "
          "                 AND COALESCE(d.object_value, '') = COALESCE(w.object_value, '') "
          "                 AND d.valid_to IS NULL);"
          /* Step 2: refresh winner provenance to the latest witness as ONE
           * row-valued subquery.  Four columns from the same source row — a
           * tuple of separate scalar subqueries each pinned to MAX(id) would
           * not guarantee row-level consistency.  Skip groups of size 1
           * (mention_count = 1 means no dedup happened). */
          "UPDATE memory_relations AS w "
          "SET (source_conversation_id, source_msg_id_start, source_msg_id_end, fact_id) = ("
          "    SELECT d.source_conversation_id, d.source_msg_id_start, d.source_msg_id_end, "
          "           COALESCE(w.fact_id, d.fact_id) "
          "    FROM memory_relations d "
          "    WHERE d.user_id = w.user_id "
          "      AND d.subject_entity_id = w.subject_entity_id "
          "      AND d.relation = w.relation "
          "      AND COALESCE(d.object_entity_id, 0) = COALESCE(w.object_entity_id, 0) "
          "      AND COALESCE(d.object_value, '') = COALESCE(w.object_value, '') "
          "      AND d.valid_to IS NULL "
          "    ORDER BY d.id DESC LIMIT 1) "
          "WHERE w.valid_to IS NULL AND w.mention_count > 1 "
          "  AND w.id = (SELECT MIN(d.id) FROM memory_relations d "
          "               WHERE d.user_id = w.user_id "
          "                 AND d.subject_entity_id = w.subject_entity_id "
          "                 AND d.relation = w.relation "
          "                 AND COALESCE(d.object_entity_id, 0) = COALESCE(w.object_entity_id, 0) "
          "                 AND COALESCE(d.object_value, '') = COALESCE(w.object_value, '') "
          "                 AND d.valid_to IS NULL);"
          /* Step 3: DELETE non-winner duplicates from open rows only.
           * Closed historical rows untouched.  EXISTS with w.id < d.id finds
           * any earlier-id row in the same group → current row is a loser
           * iff such a row exists.  Reuses idx_memory_relations_subject_open
           * for both outer scan and EXISTS probe; no temp B-tree GROUP BY.
           * Equivalent to the simpler "id NOT IN (SELECT MIN(id) GROUP BY ...)"
           * shape but scales linearly with open-row count instead of holding
           * 50k+ tuples in scratch (embedded-efficiency-reviewer MED-1 fix). */
          "DELETE FROM memory_relations AS d "
          "WHERE d.valid_to IS NULL "
          "  AND EXISTS ("
          "    SELECT 1 FROM memory_relations w "
          "     WHERE w.valid_to IS NULL "
          "       AND w.user_id = d.user_id "
          "       AND w.subject_entity_id = d.subject_entity_id "
          "       AND w.relation = d.relation "
          "       AND COALESCE(w.object_entity_id, 0) = COALESCE(d.object_entity_id, 0) "
          "       AND COALESCE(w.object_value, '') = COALESCE(d.object_value, '') "
          "       AND w.id < d.id);"
          /* Step 4: enforce the invariant going forward.  Partial UNIQUE on
           * open relations.  COALESCE wrappers must match the ON CONFLICT
           * conflict-target in stmt_memory_relation_create exactly — SQLite
           * matches partial-index upserts on expression equality. */
          "CREATE UNIQUE INDEX IF NOT EXISTS idx_memory_relations_unique_open "
          "ON memory_relations(user_id, subject_entity_id, relation, "
          "                    COALESCE(object_entity_id, 0), "
          "                    COALESCE(object_value, '')) "
          "WHERE valid_to IS NULL;";

      rc = sqlite3_exec(s_db.db, v49_sql, NULL, NULL, &errmsg);
      if (rc != SQLITE_OK) {
         OLOG_ERROR("auth_db: v49 migration (dedup + unique index) failed: %s",
                    errmsg ? errmsg : "unknown");
         sqlite3_free(errmsg);
         errmsg = NULL;
         sqlite3_exec(s_db.db, "ROLLBACK", NULL, NULL, NULL);
      } else {
         int post_open_count = 0;
         if (sqlite3_prepare_v2(s_db.db,
                                "SELECT COUNT(*) FROM memory_relations WHERE valid_to IS NULL", -1,
                                &count_stmt, NULL) == SQLITE_OK) {
            if (sqlite3_step(count_stmt) == SQLITE_ROW) {
               post_open_count = sqlite3_column_int(count_stmt, 0);
            }
            sqlite3_finalize(count_stmt);
         }
         rc = sqlite3_exec(s_db.db, "COMMIT", NULL, NULL, &errmsg);
         if (rc != SQLITE_OK) {
            OLOG_ERROR("auth_db: v49 COMMIT failed: %s", errmsg ? errmsg : "unknown");
            sqlite3_free(errmsg);
            errmsg = NULL;
            sqlite3_exec(s_db.db, "ROLLBACK", NULL, NULL, NULL);
         } else {
            OLOG_INFO("auth_db: v49 dedup: %d open relations -> %d winners "
                      "(%d duplicates collapsed); added idx_memory_relations_unique_open",
                      pre_open_count, post_open_count, pre_open_count - post_open_count);
            v49_ok = true;
         }
      }
   }

   /* v50 — briefing_steps table for multi-step briefings.  Single
    * BEGIN IMMEDIATE wrapping CREATE TABLE + CREATE INDEX + backfill of
    * existing single-tool briefings.  Backfills regardless of status
    * (terminal rows may still surface in history queries; steps
    * CASCADE-delete with the parent on purge anyway).
    *
    * Gated `>= 18` because scheduled_events itself only exists from v18.
    * On a pre-v18 DB the table doesn't exist; fresh installs at 0 create
    * briefing_steps via SCHEMA_SQL above and skip this block. */
   bool v50_ok = (current_version >= 50) || (current_version == 0);
   if (current_version >= 18 && current_version < 50) {
      rc = sqlite3_exec(s_db.db, "BEGIN IMMEDIATE", NULL, NULL, &errmsg);
      if (rc != SQLITE_OK) {
         OLOG_ERROR("auth_db: v50 BEGIN failed: %s", errmsg ? errmsg : "unknown");
         sqlite3_free(errmsg);
         errmsg = NULL;
      } else {
         const char *v50_sql =
             "CREATE TABLE IF NOT EXISTS briefing_steps ("
             "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
             "  event_id INTEGER NOT NULL,"
             "  seq INTEGER NOT NULL,"
             "  tool_name TEXT NOT NULL,"
             "  tool_action TEXT NOT NULL DEFAULT '',"
             "  tool_value TEXT NOT NULL DEFAULT '',"
             "  FOREIGN KEY (event_id) REFERENCES scheduled_events(id) ON DELETE CASCADE"
             ");"
             "CREATE INDEX IF NOT EXISTS idx_briefing_steps_event "
             "  ON briefing_steps(event_id, seq);"
             /* Backfill existing single-tool briefings into the new table. */
             "INSERT INTO briefing_steps(event_id, seq, tool_name, tool_action, tool_value) "
             "SELECT id, 0, tool_name, COALESCE(tool_action,''), COALESCE(tool_value,'') "
             "  FROM scheduled_events "
             " WHERE event_type='briefing' AND tool_name IS NOT NULL AND tool_name != '';";
         rc = sqlite3_exec(s_db.db, v50_sql, NULL, NULL, &errmsg);
         if (rc != SQLITE_OK) {
            OLOG_ERROR("auth_db: v50 migration failed: %s", errmsg ? errmsg : "unknown");
            sqlite3_free(errmsg);
            errmsg = NULL;
            sqlite3_exec(s_db.db, "ROLLBACK", NULL, NULL, NULL);
         } else {
            int backfill = 0;
            sqlite3_stmt *count_stmt = NULL;
            if (sqlite3_prepare_v2(s_db.db, "SELECT COUNT(*) FROM briefing_steps", -1, &count_stmt,
                                   NULL) == SQLITE_OK) {
               if (sqlite3_step(count_stmt) == SQLITE_ROW)
                  backfill = sqlite3_column_int(count_stmt, 0);
               sqlite3_finalize(count_stmt);
            }
            sqlite3_exec(s_db.db, "COMMIT", NULL, NULL, NULL);
            OLOG_INFO("auth_db: v50 created briefing_steps table; backfilled %d existing "
                      "single-tool briefing(s)",
                      backfill);
            v50_ok = true;
         }
      }
   }

   /* v51 — messaging channels (Telegram / Discord / Slack / SMS).
    * Three new tables: messaging_channels (per-user channel bindings),
    * messaging_link_codes (10-min TTL one-time codes for the linking
    * flow), messaging_link_attempts (audit log for /link attempts).
    * Single BEGIN IMMEDIATE wrapping CREATE TABLE + CREATE INDEX.  No
    * data backfill (all new tables — empty on first boot).  See
    * atlas/dawn/archive/MESSAGING_CHANNELS_DESIGN.md §5. */
   bool v51_ok = (current_version >= 51) || (current_version == 0);
   if (current_version > 0 && current_version < 51) {
      rc = sqlite3_exec(s_db.db, "BEGIN IMMEDIATE", NULL, NULL, &errmsg);
      if (rc != SQLITE_OK) {
         OLOG_ERROR("auth_db: v51 BEGIN failed: %s", errmsg ? errmsg : "unknown");
         sqlite3_free(errmsg);
         errmsg = NULL;
      } else {
         const char *v51_sql =
             "CREATE TABLE IF NOT EXISTS messaging_channels ("
             "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
             "  user_id INTEGER NOT NULL,"
             "  provider TEXT NOT NULL "
             "    CHECK(provider IN ('telegram','discord','slack','sms')),"
             "  provider_address TEXT NOT NULL,"
             "  address_json TEXT NOT NULL,"
             "  display_name TEXT,"
             "  credentials_ref TEXT,"
             "  is_enabled INTEGER NOT NULL DEFAULT 1,"
             "  rate_limit_per_min INTEGER NOT NULL DEFAULT 10,"
             "  rate_limit_per_day INTEGER NOT NULL DEFAULT 200,"
             "  created_at INTEGER NOT NULL,"
             "  last_used_at INTEGER,"
             "  UNIQUE(user_id, provider, provider_address),"
             "  FOREIGN KEY (user_id) REFERENCES users(id) ON DELETE CASCADE"
             ");"
             "CREATE INDEX IF NOT EXISTS idx_messaging_channels_user "
             "  ON messaging_channels(user_id);"
             "CREATE INDEX IF NOT EXISTS idx_messaging_channels_provider_addr "
             "  ON messaging_channels(provider, provider_address);"
             "CREATE INDEX IF NOT EXISTS idx_messaging_channels_active "
             "  ON messaging_channels(provider, provider_address) WHERE is_enabled = 1;"
             "CREATE TABLE IF NOT EXISTS messaging_link_codes ("
             "  code TEXT PRIMARY KEY,"
             "  user_id INTEGER NOT NULL,"
             "  provider_hint TEXT "
             "    CHECK(provider_hint IN ('telegram','discord','slack','sms') "
             "          OR provider_hint IS NULL),"
             "  created_at INTEGER NOT NULL,"
             "  expires_at INTEGER NOT NULL,"
             "  claimed_at INTEGER,"
             "  FOREIGN KEY (user_id) REFERENCES users(id) ON DELETE CASCADE"
             ");"
             "CREATE INDEX IF NOT EXISTS idx_messaging_link_codes_expires "
             "  ON messaging_link_codes(expires_at);"
             "CREATE TABLE IF NOT EXISTS messaging_link_attempts ("
             "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
             "  provider TEXT NOT NULL,"
             "  sender_address TEXT NOT NULL,"
             "  code_tried TEXT,"
             "  result TEXT NOT NULL,"
             "  created_at INTEGER NOT NULL"
             ");"
             "CREATE INDEX IF NOT EXISTS idx_messaging_link_attempts_recent "
             "  ON messaging_link_attempts(provider, sender_address, created_at);";
         rc = sqlite3_exec(s_db.db, v51_sql, NULL, NULL, &errmsg);
         if (rc != SQLITE_OK) {
            OLOG_ERROR("auth_db: v51 migration failed: %s", errmsg ? errmsg : "unknown");
            sqlite3_free(errmsg);
            errmsg = NULL;
            sqlite3_exec(s_db.db, "ROLLBACK", NULL, NULL, NULL);
         } else {
            sqlite3_exec(s_db.db, "COMMIT", NULL, NULL, NULL);
            OLOG_INFO("auth_db: v51 created messaging_channels, messaging_link_codes, "
                      "messaging_link_attempts tables");
            v51_ok = true;
         }
      }
   }

   /* v52 — messaging_channels.conversation_id (forever-binding).
    * Adds a NULL-default column with FK to conversations(id) ON DELETE
    * SET NULL so a channel mapping persistently references one
    * conversation row that grows indefinitely.  LCM handles context
    * compaction in-place; recovery worker extracts memory
    * incrementally.  Literal-NULL default → SQLite O(1) ALTER fast
    * path.  Schema v51 just shipped (2026-05-26); no /link binding
    * predating that needs backfill — every existing row has
    * conversation_id = NULL on first read, which means "create a fresh
    * conv on next inbound."  See atlas/dawn/archive/MESSAGING_CHANNELS_DESIGN.md
    * §13 Phase 2.5 — forever-conversation model.
    *
    * Duplicate-column handling mirrors the v47 pattern: SCHEMA_SQL
    * (executed before this block on a multi-step migration from
    * pre-v51) may have already created the table at the v52 shape via
    * CREATE TABLE IF NOT EXISTS, leaving no work for the ALTER.  Treat
    * "duplicate column" as success in that case. */
   bool v52_ok = (current_version >= 52) || (current_version == 0);
   if (current_version > 0 && current_version < 52) {
      const char *v52_sql = "ALTER TABLE messaging_channels ADD COLUMN conversation_id INTEGER "
                            "REFERENCES conversations(id) ON DELETE SET NULL";
      rc = sqlite3_exec(s_db.db, v52_sql, NULL, NULL, &errmsg);
      if (rc != SQLITE_OK && !(errmsg && strstr(errmsg, "duplicate column"))) {
         OLOG_ERROR("auth_db: v52 migration failed: %s", errmsg ? errmsg : "unknown");
      } else {
         if (rc == SQLITE_OK) {
            OLOG_INFO("auth_db: v52 added messaging_channels.conversation_id (forever-binding)");
         } else {
            /* Duplicate-column path: SCHEMA_SQL already created the
             * column at v52 shape during multi-step migration via
             * CREATE TABLE IF NOT EXISTS.  Mark v52 ok without
             * claiming we did the ALTER ourselves. */
            OLOG_INFO("auth_db: v52 messaging_channels.conversation_id already present "
                      "(applied by SCHEMA_SQL during multi-step migration)");
         }
         v52_ok = true;
      }
      sqlite3_free(errmsg);
      errmsg = NULL;
   }

   /* v53 — scheduled_events.say_aloud (per-briefing TTS override).  Tri-state
    * INTEGER column with literal-zero default → SQLite O(1) ALTER fast path.
    * Backfill is implicit: every existing row reads 0 = SCHED_SAY_ALOUD_DEFAULT
    * which delegates to the source heuristic, so behavior is byte-identical
    * pre/post migration.  Only NEW briefings created via the LLM tool (or
    * future WebUI surface) opt into ALWAYS=1 / NEVER=2.
    *
    * Duplicate-column handling mirrors the v47/v52 pattern: SCHEMA_SQL
    * (executed before this block on a multi-step migration from pre-v18) may
    * have already created scheduled_events at the v53 shape via CREATE TABLE
    * IF NOT EXISTS, leaving no work for the ALTER.  Treat "duplicate column"
    * as success in that case. */
   bool v53_ok = (current_version >= 53) || (current_version == 0);
   if (current_version >= 18 && current_version < 53) {
      const char *v53_sql = "ALTER TABLE scheduled_events ADD COLUMN "
                            "say_aloud INTEGER NOT NULL DEFAULT 0";
      rc = sqlite3_exec(s_db.db, v53_sql, NULL, NULL, &errmsg);
      if (rc != SQLITE_OK && !(errmsg && strstr(errmsg, "duplicate column"))) {
         OLOG_ERROR("auth_db: v53 migration failed: %s", errmsg ? errmsg : "unknown");
      } else {
         if (rc == SQLITE_OK) {
            OLOG_INFO("auth_db: v53 added scheduled_events.say_aloud "
                      "(per-briefing TTS override)");
         } else {
            OLOG_INFO("auth_db: v53 scheduled_events.say_aloud already present "
                      "(applied by SCHEMA_SQL during multi-step migration)");
         }
         v53_ok = true;
      }
      sqlite3_free(errmsg);
      errmsg = NULL;
   }

   /* v54 — scheduled_events.deliver_to (messaging channel for fan-out).
    * Optional TEXT column holding a messaging_channels.display_name; when
    * present and non-empty at fire time, the scheduler fans the briefing
    * or task announcement out to that channel in addition to the existing
    * TTS + WebUI banner path.  NULL/empty = legacy behavior (no messaging
    * delivery).  Behavior is byte-identical pre/post migration since
    * existing rows read NULL.
    *
    * Duplicate-column handling mirrors v53. */
   bool v54_ok = (current_version >= 54) || (current_version == 0);
   if (current_version >= 18 && current_version < 54) {
      const char *v54_sql = "ALTER TABLE scheduled_events ADD COLUMN deliver_to TEXT";
      rc = sqlite3_exec(s_db.db, v54_sql, NULL, NULL, &errmsg);
      if (rc != SQLITE_OK && !(errmsg && strstr(errmsg, "duplicate column"))) {
         OLOG_ERROR("auth_db: v54 migration failed: %s", errmsg ? errmsg : "unknown");
      } else {
         if (rc == SQLITE_OK) {
            OLOG_INFO("auth_db: v54 added scheduled_events.deliver_to "
                      "(messaging channel for fan-out)");
         } else {
            OLOG_INFO("auth_db: v54 scheduled_events.deliver_to already present "
                      "(applied by SCHEMA_SQL during multi-step migration)");
         }
         v54_ok = true;
      }
      sqlite3_free(errmsg);
      errmsg = NULL;
   }

   /* v55 — raise email read body cap default to EMAIL_DEFAULT_BODY_CHARS.
    * max_body_chars caps the per-email body length returned to the LLM on
    * read.  The old 4000 default truncated ordinary newsletters mid-message;
    * the new default (mirrors EMAIL_MAX_READ_BODY_LEN in email_types.h) reads
    * virtually all real emails in full.  Per the maintainer's decision the cap
    * is treated as a ceiling, not a per-account preference, so ALL existing
    * accounts are bumped.  email_accounts is created (or recreated at current
    * shape) by SCHEMA_SQL earlier in this pass, so the table always exists by
    * the time this UPDATE runs. */
   bool v55_ok = (current_version >= 55) || (current_version == 0);
   if (current_version >= 18 && current_version < 55) {
      const char *v55_sql = "UPDATE email_accounts SET max_body_chars = " STRINGIFY(
          EMAIL_DEFAULT_BODY_CHARS);
      rc = sqlite3_exec(s_db.db, v55_sql, NULL, NULL, &errmsg);
      if (rc != SQLITE_OK) {
         OLOG_ERROR("auth_db: v55 migration failed: %s", errmsg ? errmsg : "unknown");
      } else {
         OLOG_INFO("auth_db: v55 raised email_accounts.max_body_chars to %d",
                   EMAIL_DEFAULT_BODY_CHARS);
         v55_ok = true;
      }
      sqlite3_free(errmsg);
      errmsg = NULL;
   }

   /* v56 — messages.tool_calls + messages.tool_call_id (structured tool-turn
    * persistence).  Two nullable TEXT columns: assistant rows store the OpenAI
    * tool_calls JSON array, role='tool' rows store the matching tool_call id.
    * Both NULL for the vast majority of rows (zero payload bytes), so behavior is
    * byte-identical pre/post migration.  Nullable ADD COLUMN is the O(1) fast path
    * (no table rebuild — the 'tool' role already exists in the CHECK constraint).
    * Duplicate-column handling mirrors v52/v53. */
   bool v56_ok = (current_version >= 56) || (current_version == 0);
   if (current_version >= 18 && current_version < 56) {
      bool v56_calls_ok = false;
      bool v56_id_ok = false;
      bool v56_fresh = false; /* true if either ALTER actually added a column */
      rc = sqlite3_exec(s_db.db, "ALTER TABLE messages ADD COLUMN tool_calls TEXT", NULL, NULL,
                        &errmsg);
      if (rc == SQLITE_OK) {
         v56_calls_ok = true;
         v56_fresh = true;
      } else if (errmsg && strstr(errmsg, "duplicate column")) {
         v56_calls_ok = true;
      } else {
         OLOG_ERROR("auth_db: v56 messages.tool_calls migration failed: %s",
                    errmsg ? errmsg : "unknown");
      }
      sqlite3_free(errmsg);
      errmsg = NULL;

      rc = sqlite3_exec(s_db.db, "ALTER TABLE messages ADD COLUMN tool_call_id TEXT", NULL, NULL,
                        &errmsg);
      if (rc == SQLITE_OK) {
         v56_id_ok = true;
         v56_fresh = true;
      } else if (errmsg && strstr(errmsg, "duplicate column")) {
         v56_id_ok = true;
      } else {
         OLOG_ERROR("auth_db: v56 messages.tool_call_id migration failed: %s",
                    errmsg ? errmsg : "unknown");
      }
      sqlite3_free(errmsg);
      errmsg = NULL;

      if (v56_calls_ok && v56_id_ok) {
         if (v56_fresh) {
            OLOG_INFO("auth_db: v56 added messages.tool_calls + tool_call_id "
                      "(structured tool-turn persistence)");
         } else {
            OLOG_INFO("auth_db: v56 messages.tool_call columns already present "
                      "(applied by SCHEMA_SQL during multi-step migration)");
         }
         v56_ok = true;
      }
   }

   /* v57 — messages.reasoning (display-only LLM reasoning/thinking JSON, persisted server-side
    * so the "AI thought" panel reconstructs at the correct position on reload).  Nullable for
    * nearly all rows; never read into the LLM context (only load_msg_callback delivers it to the
    * browser).  Single nullable ADD COLUMN — O(1) fast path.  Mirrors v56. */
   bool v57_ok = (current_version >= 57) || (current_version == 0);
   if (current_version >= 18 && current_version < 57) {
      bool v57_fresh = false;
      rc = sqlite3_exec(s_db.db, "ALTER TABLE messages ADD COLUMN reasoning TEXT", NULL, NULL,
                        &errmsg);
      if (rc == SQLITE_OK) {
         v57_ok = true;
         v57_fresh = true;
      } else if (errmsg && strstr(errmsg, "duplicate column")) {
         v57_ok = true;
      } else {
         OLOG_ERROR("auth_db: v57 messages.reasoning migration failed: %s",
                    errmsg ? errmsg : "unknown");
      }
      sqlite3_free(errmsg);
      errmsg = NULL;

      if (v57_ok) {
         if (v57_fresh) {
            OLOG_INFO("auth_db: v57 added messages.reasoning (server-side reasoning persistence)");
         } else {
            OLOG_INFO("auth_db: v57 messages.reasoning already present "
                      "(applied by SCHEMA_SQL during multi-step migration)");
         }
      }
   }

   /* v58 — memory_facts.expires_at (fact-lifecycle expiry / ephemerality, C3).
    * Nullable (NULL = durable, the default for every existing row), so no
    * back-fill and nothing breaks — Phase 1 is preventive: only new extractions
    * set expires_at.  Single nullable ADD COLUMN — O(1) fast path.  Mirrors v57. */
   bool v58_ok = (current_version >= 58) || (current_version == 0);
   if (current_version >= 18 && current_version < 58) {
      bool v58_fresh = false;
      rc = sqlite3_exec(s_db.db,
                        "ALTER TABLE memory_facts ADD COLUMN expires_at INTEGER DEFAULT NULL", NULL,
                        NULL, &errmsg);
      if (rc == SQLITE_OK) {
         v58_ok = true;
         v58_fresh = true;
      } else if (errmsg && strstr(errmsg, "duplicate column")) {
         v58_ok = true;
      } else {
         OLOG_ERROR("auth_db: v58 memory_facts.expires_at migration failed: %s",
                    errmsg ? errmsg : "unknown");
      }
      sqlite3_free(errmsg);
      errmsg = NULL;

      if (v58_ok) {
         if (v58_fresh) {
            OLOG_INFO("auth_db: v58 added memory_facts.expires_at (fact-lifecycle expiry)");
         } else {
            OLOG_INFO("auth_db: v58 memory_facts.expires_at already present "
                      "(applied by SCHEMA_SQL during multi-step migration)");
         }
      }
   }

   /* v59 — ota_device_state (server→satellite OTA per-device state).
    * Single new table, created on existing DBs via CREATE TABLE IF NOT EXISTS.
    * No backfill (empty on first boot; rows created lazily when a device first
    * reports a firmware_version).  See docs/OTA_DESIGN.md §5. */
   bool v59_ok = (current_version >= 59) || (current_version == 0);
   if (current_version > 0 && current_version < 59) {
      const char *v59_sql = "CREATE TABLE IF NOT EXISTS ota_device_state ("
                            "   uuid TEXT PRIMARY KEY,"
                            "   current_version TEXT NOT NULL DEFAULT '',"
                            "   target_version TEXT,"
                            "   state TEXT NOT NULL DEFAULT 'idle',"
                            "   last_error TEXT,"
                            "   token TEXT,"
                            "   token_expires INTEGER,"
                            "   created_at INTEGER NOT NULL,"
                            "   updated_at INTEGER NOT NULL"
                            ");";
      rc = sqlite3_exec(s_db.db, v59_sql, NULL, NULL, &errmsg);
      if (rc != SQLITE_OK) {
         OLOG_ERROR("auth_db: v59 ota_device_state migration failed: %s",
                    errmsg ? errmsg : "unknown");
         sqlite3_free(errmsg);
         errmsg = NULL;
      } else {
         OLOG_INFO("auth_db: v59 created ota_device_state table");
         v59_ok = true;
      }
   }

   /* v60 — ota_device_state.target_platform.  Binds the one-time download token to
    * the platform the offer was for, so a device offered rpi/X cannot consume that
    * token to fetch esp32/X.  Nullable (NULL = no in-flight offer), no backfill;
    * cleared alongside target_version.  Single nullable ADD COLUMN — O(1).  Runs on
    * any DB that already has the v59 table (which v59's migration just created for
    * pre-59 DBs, so this ALTER follows it). */
   bool v60_ok = (current_version >= 60) || (current_version == 0);
   if (current_version > 0 && current_version < 60) {
      rc = sqlite3_exec(s_db.db, "ALTER TABLE ota_device_state ADD COLUMN target_platform TEXT",
                        NULL, NULL, &errmsg);
      if (rc == SQLITE_OK) {
         v60_ok = true;
         OLOG_INFO("auth_db: v60 added ota_device_state.target_platform");
      } else if (errmsg && strstr(errmsg, "duplicate column")) {
         v60_ok = true;
      } else {
         OLOG_ERROR("auth_db: v60 ota_device_state.target_platform migration failed: %s",
                    errmsg ? errmsg : "unknown");
      }
      sqlite3_free(errmsg);
      errmsg = NULL;
   }

   /* v61 migration: two parts, both gated into v61_ok.
    *   (1) memory_facts.note_doc_id — the memory→note bridge pointer.  Plain
    *       ADD COLUMN with no inline FK, matching the v47 subject_entity_id
    *       precedent: the FK (ON DELETE SET NULL) lives in the fresh-install
    *       CREATE, and on upgraded DBs the note-delete path nulls glosses
    *       explicitly, so the FK is only a fresh-install backstop.
    *   (2) document_chunks_fts — the BM25 lexical channel for document search +
    *       exact-label note retrieval.  CREATE (idempotent) + backfill every
    *       existing chunk: stem the parent document's filename into label_stems
    *       and the chunk text into body_stems.  Mirrors the v48 memory_facts_fts
    *       backfill, including the partial-backfill-still-advances policy and the
    *       global-IDF caveat (per-user safety is the JOIN+filter in the search
    *       statement, not the index).
    * Fresh installs (current_version == 0) get both directly from SCHEMA_SQL. */
   bool v61_ok = (current_version >= 61) || (current_version == 0);
   if (current_version >= 1 && current_version < 61) {
      bool alter_ok = false;
      rc = sqlite3_exec(s_db.db,
                        "ALTER TABLE memory_facts ADD COLUMN note_doc_id INTEGER DEFAULT NULL",
                        NULL, NULL, &errmsg);
      if (rc == SQLITE_OK) {
         alter_ok = true;
         OLOG_INFO("auth_db: v61 added memory_facts.note_doc_id");
      } else if (errmsg && strstr(errmsg, "duplicate column")) {
         alter_ok = true;
      } else {
         OLOG_ERROR("auth_db: v61 memory_facts.note_doc_id migration failed: %s",
                    errmsg ? errmsg : "unknown");
      }
      sqlite3_free(errmsg);
      errmsg = NULL;

      bool fts_ok = false;
      rc = sqlite3_exec(s_db.db,
                        "CREATE VIRTUAL TABLE IF NOT EXISTS document_chunks_fts USING fts5("
                        "   label_stems,"
                        "   body_stems,"
                        "   tokenize='unicode61 remove_diacritics 2',"
                        "   content=''"
                        ")",
                        NULL, NULL, &errmsg);
      if (rc != SQLITE_OK) {
         OLOG_ERROR("auth_db: v61 migration (document_chunks_fts CREATE) failed: %s — "
                    "leaving schema_version at %d so next boot retries",
                    errmsg ? errmsg : "unknown", current_version);
         sqlite3_free(errmsg);
         errmsg = NULL;
      } else {
         OLOG_INFO("auth_db: created document_chunks_fts virtual table (v61)");

         /* Backfill from existing document_chunks.  Stemming runs in C (SQL
          * triggers can't call libstemmer); a single transaction keeps the
          * backfill atomic across all chunks. */
         (void)memory_stem_init();
         int backfill_count = 0;
         int backfill_errors = 0;
         sqlite3_stmt *select_stmt = NULL;
         sqlite3_stmt *insert_stmt = NULL;
         int prep_rc = sqlite3_prepare_v2(s_db.db,
                                          "SELECT c.id, c.text, d.filename FROM document_chunks c "
                                          "JOIN documents d ON d.id = c.document_id",
                                          -1, &select_stmt, NULL);
         if (prep_rc == SQLITE_OK) {
            prep_rc = sqlite3_prepare_v2(s_db.db,
                                         "INSERT INTO document_chunks_fts(rowid, label_stems, "
                                         "body_stems) VALUES (?, ?, ?)",
                                         -1, &insert_stmt, NULL);
         }
         int commit_rc = SQLITE_DONE;
         if (prep_rc == SQLITE_OK) {
            (void)sqlite3_exec(s_db.db, "BEGIN IMMEDIATE", NULL, NULL, NULL);
            while (sqlite3_step(select_stmt) == SQLITE_ROW) {
               int64_t cid = sqlite3_column_int64(select_stmt, 0);
               const unsigned char *body = sqlite3_column_text(select_stmt, 1);
               const unsigned char *label = sqlite3_column_text(select_stmt, 2);
               char label_stems[MEMORY_FACT_STEMS_MAX];
               char body_stems[MEMORY_FACT_STEMS_MAX];
               (void)memory_stem_string((const char *)(label ? label : (const unsigned char *)""),
                                        label_stems, sizeof(label_stems));
               (void)memory_stem_string((const char *)(body ? body : (const unsigned char *)""),
                                        body_stems, sizeof(body_stems));
               sqlite3_reset(insert_stmt);
               sqlite3_bind_int64(insert_stmt, 1, cid);
               sqlite3_bind_text(insert_stmt, 2, label_stems, -1, SQLITE_TRANSIENT);
               sqlite3_bind_text(insert_stmt, 3, body_stems, -1, SQLITE_TRANSIENT);
               if (sqlite3_step(insert_stmt) != SQLITE_DONE) {
                  backfill_errors++;
               } else {
                  backfill_count++;
               }
            }
            commit_rc = sqlite3_exec(s_db.db, "COMMIT", NULL, NULL, NULL);
            if (commit_rc != SQLITE_OK) {
               /* COMMIT failed (e.g. SQLITE_BUSY / IO) — roll back so the
                * connection returns to autocommit instead of leaving an open
                * transaction that would hold locks and taint later startup SQL.
                * schema_version stays unbumped below, so the next boot retries. */
               (void)sqlite3_exec(s_db.db, "ROLLBACK", NULL, NULL, NULL);
            }
         }
         if (select_stmt)
            sqlite3_finalize(select_stmt);
         if (insert_stmt)
            sqlite3_finalize(insert_stmt);
         if (backfill_errors > 0) {
            OLOG_WARNING("auth_db: v61 document FTS backfill PARTIAL: %d indexed, %d failed — "
                         "some chunks won't surface via lexical search until a manual rebuild",
                         backfill_count, backfill_errors);
         } else {
            OLOG_INFO("auth_db: v61 document FTS backfill complete: %d chunks indexed",
                      backfill_count);
         }
         if (prep_rc == SQLITE_OK && commit_rc == SQLITE_OK) {
            fts_ok = true;
         } else {
            OLOG_ERROR("auth_db: v61 migration COMMIT or statement prep failed — "
                       "leaving schema_version at %d so next boot retries",
                       current_version);
         }
      }

      v61_ok = alter_ok && fts_ok;
   }

   /* v62 migration: document_versions — soft-archive of pre-mutation content for
    * undo/restore.  Plain CREATE (idempotent), no backfill (snapshots accrue
    * going forward).  Fresh installs get it from SCHEMA_SQL.  No FK to documents
    * by design (a version must outlive a deleted document). */
   bool v62_ok = (current_version >= 62) || (current_version == 0);
   if (current_version >= 1 && current_version < 62) {
      rc = sqlite3_exec(s_db.db,
                        "CREATE TABLE IF NOT EXISTS document_versions ("
                        "  id INTEGER PRIMARY KEY,"
                        "  document_id INTEGER NOT NULL,"
                        "  user_id INTEGER NOT NULL,"
                        "  filename TEXT NOT NULL,"
                        "  text TEXT NOT NULL,"
                        "  archived_at INTEGER NOT NULL,"
                        "  FOREIGN KEY(user_id) REFERENCES users(id) ON DELETE CASCADE"
                        ")",
                        NULL, NULL, &errmsg);
      if (rc == SQLITE_OK) {
         v62_ok = true;
         OLOG_INFO("auth_db: created document_versions table (v62)");
      } else {
         OLOG_ERROR("auth_db: v62 document_versions migration failed: %s — "
                    "leaving schema_version at %d so next boot retries",
                    errmsg ? errmsg : "unknown", current_version);
      }
      sqlite3_free(errmsg);
      errmsg = NULL;
   }

   /* v63 migration: document_full_text — canonical un-chunked text for multi-chunk
    * document editing.  Plain CREATE (idempotent), NO backfill: existing
    * multi-chunk docs have no stored full text and can't be cleanly reconstructed
    * from overlapping chunks, so editing them prompts a re-save (which populates
    * full_text going forward).  Fresh installs get it from SCHEMA_SQL. */
   bool v63_ok = (current_version >= 63) || (current_version == 0);
   if (current_version >= 1 && current_version < 63) {
      rc = sqlite3_exec(s_db.db,
                        "CREATE TABLE IF NOT EXISTS document_full_text ("
                        "  document_id INTEGER PRIMARY KEY,"
                        "  text TEXT NOT NULL,"
                        "  FOREIGN KEY(document_id) REFERENCES documents(id) ON DELETE CASCADE"
                        ")",
                        NULL, NULL, &errmsg);
      if (rc == SQLITE_OK) {
         v63_ok = true;
         OLOG_INFO("auth_db: created document_full_text table (v63)");
      } else {
         OLOG_ERROR("auth_db: v63 document_full_text migration failed: %s — "
                    "leaving schema_version at %d so next boot retries",
                    errmsg ? errmsg : "unknown", current_version);
      }
      sqlite3_free(errmsg);
      errmsg = NULL;
   }

   /* Create indexes that depend on migration-added columns.
    * Runs for both fresh installs and migrations — must come after all migrations. */
   rc = sqlite3_exec(s_db.db,
                     "CREATE INDEX IF NOT EXISTS idx_conversations_continued "
                     "ON conversations(continued_from)",
                     NULL, NULL, &errmsg);
   if (rc != SQLITE_OK) {
      OLOG_WARNING("auth_db: could not create continuation index: %s", errmsg ? errmsg : "ok");
      sqlite3_free(errmsg);
      errmsg = NULL;
   }

   rc = sqlite3_exec(s_db.db,
                     "CREATE INDEX IF NOT EXISTS idx_summary_nodes_conv "
                     "ON summary_nodes(conversation_id)",
                     NULL, NULL, &errmsg);
   if (rc != SQLITE_OK) {
      OLOG_WARNING("auth_db: could not create summary_nodes index: %s", errmsg ? errmsg : "ok");
      sqlite3_free(errmsg);
      errmsg = NULL;
   }

   /* v47 post-migration index: idx_memory_facts_subject supports the
    * fact-to-entity reverse lookup that graph traversal will use ("give me
    * every fact whose subject is entity X").  Created here because on an
    * existing pre-v47 DB the column doesn't exist until the ALTER TABLE
    * above runs — same pattern as v34's category index. */
   rc = sqlite3_exec(s_db.db,
                     "CREATE INDEX IF NOT EXISTS idx_memory_facts_subject "
                     "ON memory_facts(user_id, subject_entity_id) "
                     "WHERE subject_entity_id IS NOT NULL",
                     NULL, NULL, &errmsg);
   if (rc != SQLITE_OK) {
      OLOG_WARNING("auth_db: could not create memory_facts subject index: %s",
                   errmsg ? errmsg : "ok");
      sqlite3_free(errmsg);
      errmsg = NULL;
   }

   /* The foreign key's own index: an entity delete looks up the facts naming
    * it (ON DELETE SET NULL) by subject_entity_id alone, which the index above
    * can't serve, so without this each one scans every user's facts.  Only a
    * database made at v47 or later has the foreign key (an older one got the
    * column by ALTER TABLE, without it); the index is made on every database
    * all the same, one shape for all. */
   rc = sqlite3_exec(s_db.db,
                     "CREATE INDEX IF NOT EXISTS idx_memory_facts_subject_fk "
                     "ON memory_facts(subject_entity_id) "
                     "WHERE subject_entity_id IS NOT NULL",
                     NULL, NULL, &errmsg);
   if (rc != SQLITE_OK) {
      OLOG_WARNING("auth_db: could not create memory_facts subject_fk index: %s",
                   errmsg ? errmsg : "ok");
      sqlite3_free(errmsg);
      errmsg = NULL;
   }

   /* v58 post-migration index: idx_memory_facts_expires keeps both the nightly
    * prune_expired scan and the retrieval guard's expiry predicate cheap.
    * Partial (WHERE expires_at IS NOT NULL) because the transient set is a
    * minority — the index stays tiny and durable (NULL) rows never enter it. */
   rc = sqlite3_exec(s_db.db,
                     "CREATE INDEX IF NOT EXISTS idx_memory_facts_expires "
                     "ON memory_facts(user_id, expires_at) "
                     "WHERE expires_at IS NOT NULL",
                     NULL, NULL, &errmsg);
   if (rc != SQLITE_OK) {
      OLOG_WARNING("auth_db: could not create memory_facts expires index: %s",
                   errmsg ? errmsg : "ok");
      sqlite3_free(errmsg);
      errmsg = NULL;
   }

   rc = sqlite3_exec(s_db.db,
                     "CREATE INDEX IF NOT EXISTS idx_images_retention "
                     "ON images(retention_policy)",
                     NULL, NULL, &errmsg);
   if (rc != SQLITE_OK) {
      OLOG_WARNING("auth_db: could not create retention index: %s", errmsg ? errmsg : "ok");
      sqlite3_free(errmsg);
      errmsg = NULL;
   }

   /* v62 post-migration index: document_versions lookups are always by
    * document_id, newest-first (list a doc's history, enforce the per-doc cap,
    * sweep by age).  Created here so upgraded DBs get it (the v62 migration
    * CREATE TABLE doesn't include it; SCHEMA_SQL does for fresh installs). */
   rc = sqlite3_exec(s_db.db,
                     "CREATE INDEX IF NOT EXISTS idx_doc_versions_doc "
                     "ON document_versions(document_id, archived_at DESC)",
                     NULL, NULL, &errmsg);
   if (rc != SQLITE_OK) {
      OLOG_WARNING("auth_db: could not create document_versions index: %s", errmsg ? errmsg : "ok");
      sqlite3_free(errmsg);
      errmsg = NULL;
   }

   /* Indexes on migration-added columns (v33/v43).  Must run here rather
    * than in SCHEMA_SQL because on an existing pre-migration DB, CREATE TABLE
    * IF NOT EXISTS is a no-op, so the new columns don't exist until migrations
    * run.  Migrations also create these indexes but only fire on DBs with
    * current_version >= 1 — fresh installs (version 0) skip all migrations
    * and reach this block instead. */
   rc = sqlite3_exec(s_db.db,
                     "CREATE INDEX IF NOT EXISTS idx_memory_relations_user_validity "
                     "ON memory_relations(user_id, valid_to);"
                     "CREATE INDEX IF NOT EXISTS idx_memory_relations_subject_open "
                     "ON memory_relations(subject_entity_id, relation) "
                     "WHERE valid_to IS NULL;"
                     /* v49: partial UNIQUE backing the upsert in
                      * stmt_memory_relation_create.  CREATE IF NOT EXISTS so the
                      * migration block above (which also creates it) and this
                      * fresh-install pass don't fight.  Required for the
                      * stmt_memory_relation_create prepare to succeed — without
                      * the index, ON CONFLICT(... COALESCE(...)) WHERE valid_to
                      * IS NULL has no matching uniqueness constraint to
                      * resolve against. */
                     "CREATE UNIQUE INDEX IF NOT EXISTS idx_memory_relations_unique_open "
                     "ON memory_relations(user_id, subject_entity_id, relation, "
                     "                    COALESCE(object_entity_id, 0), "
                     "                    COALESCE(object_value, '')) "
                     "WHERE valid_to IS NULL",
                     NULL, NULL, &errmsg);
   if (rc != SQLITE_OK) {
      OLOG_WARNING("auth_db: could not create memory v33/v34/v49 indexes: %s",
                   errmsg ? errmsg : "ok");
      sqlite3_free(errmsg);
      errmsg = NULL;
   }

   /* v43 indexes.  idx_memory_entities_user_self is a partial UNIQUE index
    * enforcing the one-self-per-user invariant — a second is_user_self=1 row
    * for the same user_id will fail the constraint.  The two partial indexes
    * on memory_entities both depend on v43 columns; the alias / proposal
    * indexes depend on the v43 tables.  All five are CREATE IF NOT EXISTS so
    * they're idempotent across fresh-install + migration paths.
    *
    * idx_contacts_field_lvalue (functional index on lower(value)) backs the
    * contacts self-join inside compute_contact_field_overlap.  Without it,
    * the alias scorer's inner contact-pair JOIN runs O(N²) over a user's
    * contacts on every score_pair call (Phase 2 will fire that on every
    * extraction).  With the index it's O(log N) per JOIN.  No schema
    * version bump needed — index creation is purely an optimization that
    * back-fills cleanly on the dev's existing DB at next boot. */
   rc = sqlite3_exec(s_db.db,
                     "CREATE INDEX IF NOT EXISTS idx_memory_entities_canonical "
                     "ON memory_entities(canonical_id) WHERE canonical_id IS NOT NULL;"
                     "CREATE UNIQUE INDEX IF NOT EXISTS idx_memory_entities_user_self "
                     "ON memory_entities(user_id) WHERE is_user_self = 1;"
                     "CREATE INDEX IF NOT EXISTS idx_memory_entity_aliases_user_target "
                     "ON memory_entity_aliases(user_id, target_entity_id) "
                     "WHERE unlinked_at IS NULL;"
                     "CREATE INDEX IF NOT EXISTS idx_merge_proposals_pending "
                     "ON memory_entity_merge_proposals(user_id, proposed_at) "
                     "WHERE resolved_at IS NULL;"
                     "CREATE INDEX IF NOT EXISTS idx_contacts_field_lvalue "
                     "ON contacts(user_id, field_type, lower(value))",
                     NULL, NULL, &errmsg);
   if (rc != SQLITE_OK) {
      OLOG_WARNING("auth_db: could not create memory v43 indexes: %s", errmsg ? errmsg : "ok");
      sqlite3_free(errmsg);
      errmsg = NULL;
   }

   /* v64 — mcp_user_access (coding-harness MCP bridge per-user allowlist).
    * Idempotent table creation via a split helper (keeps the migration ladder
    * DDL-free).  NOT gated on DAWN_ENABLE_MCP_BRIDGE_TOOL: schema versioning is
    * global and must advance uniformly across build configs. */
   bool v64_ok = (current_version >= 64);
   if (current_version < 64) {
      if (auth_db_migrations_v64(s_db.db) == AUTH_DB_SUCCESS) {
         v64_ok = true;
      } else {
         OLOG_ERROR("auth_db: v64 migration (mcp_user_access) failed");
      }
   }

   /* v65 — code_projects (coding-harness imported repositories).  Idempotent
    * table creation via a split helper; NOT gated on DAWN_ENABLE_CODE_PROJECTS
    * (schema versioning is global). */
   bool v65_ok = (current_version >= 65);
   if (current_version < 65) {
      if (auth_db_migrations_v65(s_db.db) == AUTH_DB_SUCCESS) {
         v65_ok = true;
      } else {
         OLOG_ERROR("auth_db: v65 migration (code_projects) failed");
      }
   }

   /* v66 — code_projects branch/kind/graph_name columns (branch tracking,
    * link-local repos, persisted cbm graph slug).  Idempotent ALTERs (probe
    * PRAGMA table_info); NOT gated on DAWN_ENABLE_CODE_PROJECTS. */
   bool v66_ok = (current_version >= 66);
   if (current_version < 66) {
      if (auth_db_migrations_v66(s_db.db) == AUTH_DB_SUCCESS) {
         v66_ok = true;
      } else {
         OLOG_ERROR("auth_db: v66 migration (code_projects columns) failed");
      }
   }

   /* v67 — conversations.context_watermark_msg_id (compaction watermark, replaces
    * fork-on-compaction) + one-time unlock of legacy split-archived conversations.
    * Idempotent ALTER (probes PRAGMA table_info). */
   bool v67_ok = (current_version >= 67);
   if (current_version < 67) {
      if (auth_db_migrations_v67(s_db.db) == AUTH_DB_SUCCESS) {
         v67_ok = true;
      } else {
         OLOG_ERROR("auth_db: v67 migration (compaction watermark) failed");
      }
   }

   /* v68: generic blobs table (original-file storage) + documents.original_blob_id.
    * Idempotent (IF NOT EXISTS + probe-guarded ALTER). */
   bool v68_ok = (current_version >= 68);
   if (current_version < 68) {
      if (auth_db_migrations_v68(s_db.db) == AUTH_DB_SUCCESS) {
         v68_ok = true;
      } else {
         OLOG_ERROR("auth_db: v68 migration (blobs table + original_blob_id) failed");
      }
   }

   /* v69: conversations.is_pinned + idx_conversations_pinned (pinned-conversations
    * WebUI list section). Idempotent (probe-guarded ALTER + IF NOT EXISTS index). */
   bool v69_ok = (current_version >= 69);
   if (current_version < 69) {
      if (auth_db_migrations_v69(s_db.db) == AUTH_DB_SUCCESS) {
         v69_ok = true;
      } else {
         OLOG_ERROR("auth_db: v69 migration (conversations.is_pinned) failed");
      }
   }

   /* v70: authoritative case-insensitive uniqueness for code_projects.name
    * (UNIQUE INDEX ... COLLATE NOCASE), matching the NOCASE application lookups.
    * Idempotent; a legacy case-variant collision is logged and skipped, not fatal. */
   bool v70_ok = (current_version >= 70);
   if (current_version < 70) {
      if (auth_db_migrations_v70(s_db.db) == AUTH_DB_SUCCESS) {
         v70_ok = true;
      } else {
         OLOG_ERROR("auth_db: v70 migration (code_projects NOCASE unique index) failed");
      }
   }

   /* v71: SAGE proactive-attention tables (attention_rules + attention_log).
    * Idempotent (IF NOT EXISTS + indexes in-migration). */
   bool v71_ok = (current_version >= 71);
   if (current_version < 71) {
      if (auth_db_migrations_v71(s_db.db) == AUTH_DB_SUCCESS) {
         v71_ok = true;
      } else {
         OLOG_ERROR("auth_db: v71 migration (attention_rules/attention_log) failed");
      }
   }

   /* v72: background-jobs foundation (conversations job columns + conversation_events).
    * Idempotent (column-exists probe + IF NOT EXISTS). */
   bool v72_ok = (current_version >= 72);
   if (current_version < 72) {
      if (auth_db_migrations_v72(s_db.db) == AUTH_DB_SUCCESS) {
         v72_ok = true;
      } else {
         OLOG_ERROR("auth_db: v72 migration (background-jobs schema) failed");
      }
   }

   /* v73: background-jobs Phase 1 (deliver_to column + completion-monitor index).
    * Idempotent (column-exists probe + IF NOT EXISTS index). */
   bool v73_ok = (current_version >= 73);
   if (current_version < 73) {
      if (auth_db_migrations_v73(s_db.db) == AUTH_DB_SUCCESS) {
         v73_ok = true;
      } else {
         OLOG_ERROR("auth_db: v73 migration (background-jobs lifecycle) failed");
      }
   }

   /* v74: durable job goal (job_goal column + backfill from the first user
    * message).  Idempotent (column-exists probe short-circuits). */
   bool v74_ok = (current_version >= 74);
   if (current_version < 74) {
      if (auth_db_migrations_v74(s_db.db) == AUTH_DB_SUCCESS) {
         v74_ok = true;
      } else {
         OLOG_ERROR("auth_db: v74 migration (durable job goal) failed");
      }
   }

   /* v75: deep-research foundation (job_kind discriminator + research_* tables +
    * idx_conv_jobs_user).  Idempotent (column-exists probe + IF NOT EXISTS). */
   bool v75_ok = (current_version >= 75);
   if (current_version < 75) {
      if (auth_db_migrations_v75(s_db.db) == AUTH_DB_SUCCESS) {
         v75_ok = true;
      } else {
         OLOG_ERROR("auth_db: v75 migration (deep-research foundation) failed");
      }
   }

   /* v76: resolution_reason on research_questions — persists WHY a question reached
    * its terminal state (stale-retired vs agent-marked unanswerable) so a reader (the
    * P1 completeness critic) gets it from the row, not by joining the observe-event
    * stream.  Base SCHEMA_SQL already carries the column; this ALTER back-fills an
    * existing v75 DB.  Gated `< 76` so it runs on fresh installs too, where base
    * already added it and the duplicate-column error is expected + tolerated. */
   bool v76_ok = (current_version >= 76);
   if (current_version < 76) {
      rc = sqlite3_exec(s_db.db, "ALTER TABLE research_questions ADD COLUMN resolution_reason TEXT",
                        NULL, NULL, &errmsg);
      /* Tolerate ONLY the expected duplicate-column result (fresh installs already
       * have the column from base SCHEMA_SQL); a real error (I/O, read-only DB,
       * missing table) must hold v76_ok false so the version bump is gated and the
       * migration retries next boot — otherwise the schema advertises v76 while
       * resolution_reason is absent, and every query on it fails.  Mirrors the
       * SQLITE_OK && !duplicate-column pattern every other ALTER migration uses. */
      bool duplicate = (errmsg && strstr(errmsg, "duplicate column"));
      if (rc != SQLITE_OK && !duplicate) {
         OLOG_ERROR("auth_db: v76 migration (resolution_reason) failed: %s",
                    errmsg ? errmsg : "unknown");
         v76_ok = false;
      } else {
         v76_ok = true;
      }
      sqlite3_free(errmsg);
      errmsg = NULL;
   }

   /* v77: memory_citation_audit table (memory citation signal).  A NEW table, so
    * CREATE IF NOT EXISTS is idempotent — base SCHEMA_SQL adds it on fresh
    * installs, this adds it on existing DBs.  Gated `< 77`; on failure v77_ok
    * stays false so the version bump is deferred and the migration retries. */
   bool v77_ok = (current_version >= 77);
   if (current_version < 77) {
      rc = sqlite3_exec(s_db.db,
                        "CREATE TABLE IF NOT EXISTS memory_citation_audit ("
                        "   id INTEGER PRIMARY KEY AUTOINCREMENT,"
                        "   conversation_id INTEGER DEFAULT 0,"
                        "   message_id INTEGER DEFAULT 0,"
                        "   user_id INTEGER NOT NULL,"
                        "   ts INTEGER NOT NULL DEFAULT (strftime('%s','now')),"
                        "   injected_ids TEXT,"
                        "   cited_ids TEXT,"
                        "   dropped_count INTEGER DEFAULT 0"
                        ");"
                        "CREATE INDEX IF NOT EXISTS idx_memory_citation_audit_user_ts ON "
                        "memory_citation_audit(user_id, ts);",
                        NULL, NULL, &errmsg);
      if (rc != SQLITE_OK) {
         OLOG_ERROR("auth_db: v77 migration (memory_citation_audit) failed: %s",
                    errmsg ? errmsg : "unknown");
         v77_ok = false;
      } else {
         v77_ok = true;
      }
      sqlite3_free(errmsg);
      errmsg = NULL;
   }

   /* v78: injected_scores on memory_citation_audit — per-item retrieval final_score,
    * CSV-aligned 1:1 with injected_ids, so the audit can measure the score distribution
    * of used (cited) vs unused (uncited) injected memories and inform a data-driven
    * focus-injection score floor.  Base SCHEMA_SQL already carries the column; this ALTER
    * back-fills an existing v77 DB.  Gated `< 78` so it runs on fresh installs too, where
    * base already added it and the duplicate-column error is expected + tolerated (mirrors
    * the v76 resolution_reason pattern). */
   bool v78_ok = (current_version >= 78);
   if (current_version < 78) {
      rc = sqlite3_exec(s_db.db,
                        "ALTER TABLE memory_citation_audit ADD COLUMN injected_scores TEXT", NULL,
                        NULL, &errmsg);
      /* Tolerate ONLY the expected duplicate-column result (fresh installs already have the
       * column from base SCHEMA_SQL); a real error must hold v78_ok false so the version
       * bump is gated and the migration retries next boot. */
      bool duplicate = (errmsg && strstr(errmsg, "duplicate column"));
      if (rc != SQLITE_OK && !duplicate) {
         OLOG_ERROR("auth_db: v78 migration (injected_scores) failed: %s",
                    errmsg ? errmsg : "unknown");
         v78_ok = false;
      } else {
         v78_ok = true;
      }
      sqlite3_free(errmsg);
      errmsg = NULL;
   }

   /* v79: tool-sourced citation (Option B) — two columns on memory_citation_audit.
    * tool_surfaced_ids = the facts shown via a memory tool this turn (canonical
    * "fact:x"); dropped_tool_count = cited ID:x not in that set.  Base SCHEMA_SQL
    * carries both; these ALTERs back-fill an existing v78 DB.  Gated `< 79`; each
    * ALTER tolerates ONLY the expected duplicate-column result (fresh installs
    * already have the columns), same pattern as v78. */
   bool v79_ok = (current_version >= 79);
   if (current_version < 79) {
      v79_ok = true;
      const char *const v79_sql[] = {
         "ALTER TABLE memory_citation_audit ADD COLUMN tool_surfaced_ids TEXT",
         "ALTER TABLE memory_citation_audit ADD COLUMN dropped_tool_count INTEGER DEFAULT 0",
      };
      for (size_t i = 0; i < sizeof(v79_sql) / sizeof(v79_sql[0]); i++) {
         rc = sqlite3_exec(s_db.db, v79_sql[i], NULL, NULL, &errmsg);
         bool duplicate = (errmsg && strstr(errmsg, "duplicate column"));
         if (rc != SQLITE_OK && !duplicate) {
            OLOG_ERROR("auth_db: v79 migration (%s) failed: %s", v79_sql[i],
                       errmsg ? errmsg : "unknown");
            v79_ok = false;
         }
         sqlite3_free(errmsg);
         errmsg = NULL;
      }
   }

   /* v80: named flag on attention_rules — distinguishes a user-chosen watch name
    * (spoken in alerts, system won't regenerate it) from a system-owned auto-name.
    * attention_rules is created by the v71 migration (now carrying the column for
    * fresh installs); this ALTER back-fills an existing DB.  Gated `< 80`; tolerates
    * ONLY the expected duplicate-column result (same pattern as v78/v79). */
   bool v80_ok = (current_version >= 80);
   if (current_version < 80) {
      rc = sqlite3_exec(s_db.db,
                        "ALTER TABLE attention_rules ADD COLUMN named INTEGER NOT NULL DEFAULT 0",
                        NULL, NULL, &errmsg);
      bool duplicate = (errmsg && strstr(errmsg, "duplicate column"));
      if (rc != SQLITE_OK && !duplicate) {
         OLOG_ERROR("auth_db: v80 migration (named) failed: %s", errmsg ? errmsg : "unknown");
         v80_ok = false;
      } else {
         v80_ok = true;
      }
      sqlite3_free(errmsg);
      errmsg = NULL;
   }

   /* v81: per-message failure flag (messages.is_error) so a reloaded conversation reds a
    * failed tool pill, matching the live tool_step signal (red-on-failure pills). Only
    * role='tool' rows ever set it; DEFAULT 0 = neutral for every existing + non-tool row. */
   bool v81_ok = (current_version >= 81);
   if (current_version < 81) {
      rc = sqlite3_exec(s_db.db,
                        "ALTER TABLE messages ADD COLUMN is_error INTEGER NOT NULL DEFAULT 0", NULL,
                        NULL, &errmsg);
      bool duplicate = (errmsg && strstr(errmsg, "duplicate column"));
      if (rc != SQLITE_OK && !duplicate) {
         OLOG_ERROR("auth_db: v81 migration (is_error) failed: %s", errmsg ? errmsg : "unknown");
         v81_ok = false;
      } else {
         v81_ok = true;
      }
      sqlite3_free(errmsg);
      errmsg = NULL;
   }

   /* v82: RFC 6578 sync-collection support — calendar_events.href (the removal key:
    * a deleted resource reports its href with a 404 status but no UID) and
    * calendar_calendars.sync_token (the WebDAV sync baseline).  Base SCHEMA_SQL
    * already carries both columns; these ALTERs back-fill an existing DB.  Gated
    * `< 82` so both run on fresh installs too (base added the columns, so the
    * duplicate-column error is expected + tolerated — mirrors the v76 pattern).
    * The href index goes ONLY here (never in SCHEMA_SQL, which runs before this
    * ALTER on an existing DB → would fail "no such column: href"); the `< 82` gate
    * makes it reachable by both fresh (column from base) and migrated (column from
    * the ALTER above) paths. */
   bool v82_ok = (current_version >= 82);
   if (current_version < 82) {
      v82_ok = true;
      static const char *const v82_alters[] = {
         "ALTER TABLE calendar_events ADD COLUMN href TEXT DEFAULT ''",
         "ALTER TABLE calendar_calendars ADD COLUMN sync_token TEXT DEFAULT ''",
      };
      for (size_t i = 0; i < sizeof(v82_alters) / sizeof(v82_alters[0]); i++) {
         rc = sqlite3_exec(s_db.db, v82_alters[i], NULL, NULL, &errmsg);
         bool duplicate = (errmsg && strstr(errmsg, "duplicate column"));
         if (rc != SQLITE_OK && !duplicate) {
            OLOG_ERROR("auth_db: v82 migration (sync-collection) failed: %s",
                       errmsg ? errmsg : "unknown");
            v82_ok = false;
         }
         sqlite3_free(errmsg);
         errmsg = NULL;
      }
      if (v82_ok) {
         rc = sqlite3_exec(s_db.db,
                           "CREATE INDEX IF NOT EXISTS idx_cal_events_href "
                           "ON calendar_events(calendar_id, href)",
                           NULL, NULL, &errmsg);
         if (rc != SQLITE_OK) {
            OLOG_ERROR("auth_db: v82 migration (href index) failed: %s",
                       errmsg ? errmsg : "unknown");
            v82_ok = false;
         }
         sqlite3_free(errmsg);
         errmsg = NULL;
      }
   }

   /* v83: memory_facts.last_cited — cooldown timestamp for citation-driven
    * confidence reinforcement (Memory Citation Phase 2).  Base SCHEMA_SQL carries
    * the column; this ALTER back-fills an existing DB.  Gated `< 83` so it also
    * runs on fresh installs (base added it → duplicate-column expected + tolerated,
    * mirroring the v81/v82 pattern).  NULL default = never cited; first cite bumps. */
   bool v83_ok = (current_version >= 83);
   if (current_version < 83) {
      rc = sqlite3_exec(s_db.db,
                        "ALTER TABLE memory_facts ADD COLUMN last_cited INTEGER DEFAULT NULL", NULL,
                        NULL, &errmsg);
      bool duplicate = (errmsg && strstr(errmsg, "duplicate column"));
      if (rc != SQLITE_OK && !duplicate) {
         OLOG_ERROR("auth_db: v83 migration (last_cited) failed: %s", errmsg ? errmsg : "unknown");
         v83_ok = false;
      } else {
         v83_ok = true;
      }
      sqlite3_free(errmsg);
      errmsg = NULL;
   }

   /* v84: scheduled_events.briefing_instructions — optional per-briefing text that
    * steers the summarization prompt.  Base SCHEMA_SQL carries the column; this
    * ALTER back-fills an existing DB.  Gated `< 84` so it also runs on fresh
    * installs (base added it → duplicate-column expected + tolerated, mirroring the
    * v83 pattern).  NULL = no instructions → legacy summarization prompt. */
   bool v84_ok = (current_version >= 84);
   if (current_version < 84) {
      rc = sqlite3_exec(s_db.db,
                        "ALTER TABLE scheduled_events ADD COLUMN briefing_instructions TEXT", NULL,
                        NULL, &errmsg);
      bool duplicate = (errmsg && strstr(errmsg, "duplicate column"));
      if (rc != SQLITE_OK && !duplicate) {
         OLOG_ERROR("auth_db: v84 migration (briefing_instructions) failed: %s",
                    errmsg ? errmsg : "unknown");
         v84_ok = false;
      } else {
         v84_ok = true;
      }
      sqlite3_free(errmsg);
      errmsg = NULL;
   }

   /* v85: sessions.keepalive_enabled — session-keepalive (always-on) flag; 1 =
    * slide expires_at forward on heartbeat. Base SCHEMA_SQL carries the column
    * (literal DEFAULT 0 keeps SQLite's fast ADD COLUMN path); this ALTER back-fills
    * an existing DB. Gated `< 85` so it also runs on fresh installs (base added it →
    * duplicate-column expected + tolerated, mirroring the v84 pattern). */
   bool v85_ok = (current_version >= 85);
   if (current_version < 85) {
      rc = sqlite3_exec(
          s_db.db, "ALTER TABLE sessions ADD COLUMN keepalive_enabled INTEGER NOT NULL DEFAULT 0",
          NULL, NULL, &errmsg);
      bool duplicate = (errmsg && strstr(errmsg, "duplicate column"));
      if (rc != SQLITE_OK && !duplicate) {
         OLOG_ERROR("auth_db: v85 migration (keepalive_enabled) failed: %s",
                    errmsg ? errmsg : "unknown");
         v85_ok = false;
      } else {
         v85_ok = true;
      }
      sqlite3_free(errmsg);
      errmsg = NULL;
   }

   /* v86: stocks_watchlist — per-user WebUI stocks watchlist (arbitrary not-held
    * tickers). Base SCHEMA_SQL carries the table; this CREATE back-fills an existing
    * DB. CREATE TABLE IF NOT EXISTS is idempotent, so (unlike the ALTER steps above)
    * it also runs harmlessly on a fresh install. Gated `< 86`. */
   bool v86_ok = (current_version >= 86);
   if (current_version < 86) {
      rc = sqlite3_exec(s_db.db,
                        "CREATE TABLE IF NOT EXISTS stocks_watchlist ("
                        "  user_id INTEGER NOT NULL,"
                        "  symbol TEXT NOT NULL,"
                        "  position INTEGER NOT NULL DEFAULT 0,"
                        "  added_at INTEGER NOT NULL,"
                        "  PRIMARY KEY(user_id, symbol))",
                        NULL, NULL, &errmsg);
      if (rc != SQLITE_OK) {
         OLOG_ERROR("auth_db: v86 migration (stocks_watchlist) failed: %s",
                    errmsg ? errmsg : "unknown");
         v86_ok = false;
      } else {
         v86_ok = true;
      }
      sqlite3_free(errmsg);
      errmsg = NULL;
   }

   /* v87: email_accounts.digest_depth — per-account cap on how many of an inbox's
    * newest messages the daily digest may scan (reached by paging).  Base SCHEMA_SQL
    * carries the column; this ALTER back-fills an existing DB with the default
    * (a literal DEFAULT keeps SQLite's fast ADD COLUMN path).  Gated `< 87` so it
    * also runs on fresh installs (duplicate-column expected + tolerated, as v85). */
   bool v87_ok = (current_version >= 87);
   if (current_version < 87) {
      rc = sqlite3_exec(s_db.db,
                        "ALTER TABLE email_accounts ADD COLUMN digest_depth INTEGER NOT NULL "
                        "DEFAULT " STRINGIFY(EMAIL_DEFAULT_DIGEST_DEPTH),
                        NULL, NULL, &errmsg);
      bool duplicate = (errmsg && strstr(errmsg, "duplicate column"));
      if (rc != SQLITE_OK && !duplicate) {
         OLOG_ERROR("auth_db: v87 migration (email digest_depth) failed: %s",
                    errmsg ? errmsg : "unknown");
         v87_ok = false;
      } else {
         v87_ok = true;
      }
      sqlite3_free(errmsg);
      errmsg = NULL;
   }

   /* v88: cleared users.categories_backfilled_at so the one-shot fact-category
    * pass would run again (its UPDATE had bound only (category, id), so it never
    * wrote).  That pass is retired; the column is kept, unread, and clearing it
    * now has no effect. */
   bool v88_ok = (current_version >= 88);
   if (current_version < 88) {
      rc = sqlite3_exec(s_db.db, "UPDATE users SET categories_backfilled_at = 0", NULL, NULL,
                        &errmsg);
      if (rc != SQLITE_OK) {
         OLOG_ERROR("auth_db: v88 migration (re-run fact categories) failed: %s",
                    errmsg ? errmsg : "unknown");
         v88_ok = false;
      } else {
         v88_ok = true;
      }
      sqlite3_free(errmsg);
      errmsg = NULL;
   }

   /* v89: (1) index memory rows by the conversation they were learned from, for
    * the per-conversation count and forget offered when a conversation is marked
    * private (otherwise each is a scan of the user's whole memory).  Migration-only:
    * source_conversation_id is itself migration-added on older databases.
    * (2) doc_chunk_generation: a counter the database bumps on every change to
    * which chunk embeddings a user can see (chunk insert/delete/re-embed, document
    * delete or sharing change), so the in-memory chunk-embedding cache
    * (document_embed_cache.c) is invalidated by every writer, including ones
    * added later, without each having to remember to.
    * Every statement is idempotent (IF NOT EXISTS / OR IGNORE), so a partial run
    * is simply redone on the next start.
    * (3) memory_{fact,relation,preference}_sources: every conversation a fact or
    * relation was learned or reinforced from (for a preference: every one that
    * gave its current value).  The rows' source_conversation_id keeps only the
    * latest, so forgetting a conversation would otherwise delete what other
    * conversations also taught; seeded from that column (older history is not
    * recoverable).  Deleting a conversation deletes its source rows (FK cascade),
    * so a forget never counts a deleted conversation as "another source". */
   bool v89_ok = (current_version >= 89);
   if (current_version < 89) {
      /* (4) origin_unsourced: the row was also learned outside any conversation
       * (the memory tool's "remember", an import, or before provenance was
       * kept), so no forget of a conversation removes it.  One statement each,
       * tolerating a column a partial earlier run already added. */
      static const char *const V89_COLUMNS[] = {
         "ALTER TABLE memory_facts ADD COLUMN origin_unsourced INTEGER NOT NULL DEFAULT 0",
         "ALTER TABLE memory_preferences ADD COLUMN origin_unsourced INTEGER NOT NULL DEFAULT 0",
         "ALTER TABLE memory_relations ADD COLUMN origin_unsourced INTEGER NOT NULL DEFAULT 0",
      };
      bool columns_ok = true;
      for (size_t c = 0; c < sizeof(V89_COLUMNS) / sizeof(V89_COLUMNS[0]); c++) {
         rc = sqlite3_exec(s_db.db, V89_COLUMNS[c], NULL, NULL, &errmsg);
         if (rc != SQLITE_OK && !(errmsg && strstr(errmsg, "duplicate column"))) {
            OLOG_ERROR("auth_db: v89 migration (%s) failed: %s", V89_COLUMNS[c],
                       errmsg ? errmsg : "unknown");
            columns_ok = false;
         }
         sqlite3_free(errmsg);
         errmsg = NULL;
      }
      rc = !columns_ok
               ? SQLITE_ERROR
               : sqlite3_exec(
                     s_db.db,
                     "CREATE INDEX IF NOT EXISTS idx_memory_facts_source_conv ON "
                     "memory_facts(user_id, source_conversation_id);"
                     "CREATE INDEX IF NOT EXISTS idx_memory_summaries_source_conv ON "
                     "memory_summaries(user_id, source_conversation_id);"
                     "CREATE INDEX IF NOT EXISTS idx_memory_relations_source_conv ON "
                     "memory_relations(user_id, source_conversation_id);"
                     "CREATE INDEX IF NOT EXISTS idx_memory_preferences_source_conv ON "
                     "memory_preferences(user_id, source_conversation_id);"
                     /* Foreign-key children of memory_facts.id: without these every
                      * fact delete scans both tables for rows to null out. */
                     "CREATE INDEX IF NOT EXISTS idx_memory_facts_superseded_by ON "
                     "memory_facts(superseded_by) WHERE superseded_by IS NOT NULL;"
                     "CREATE INDEX IF NOT EXISTS idx_memory_relations_fact ON "
                     "memory_relations(fact_id) WHERE fact_id IS NOT NULL;"
                     /* Chunk-visibility generation per owner (a user id; 0 = shared
                      * documents), bumped by the database on every change, so one
                      * user's upload doesn't invalidate every user's cache. */
                     "CREATE TABLE IF NOT EXISTS doc_chunk_generation ("
                     "  owner INTEGER PRIMARY KEY,"
                     "  gen INTEGER NOT NULL DEFAULT 0);" DOC_CHUNK_GENERATION_TRIGGERS_SQL
                     "CREATE TRIGGER IF NOT EXISTS trg_documents_gen_vis AFTER UPDATE OF "
                     "user_id, is_global ON documents BEGIN "
                     "INSERT INTO doc_chunk_generation (owner, gen) VALUES "
                     "(COALESCE(CASE WHEN OLD.is_global THEN 0 ELSE OLD.user_id END, 0), 1) "
                     "ON CONFLICT(owner) DO UPDATE SET gen = gen + 1; "
                     "INSERT INTO doc_chunk_generation (owner, gen) VALUES "
                     "(COALESCE(CASE WHEN NEW.is_global THEN 0 ELSE NEW.user_id END, 0), 1) "
                     "ON CONFLICT(owner) DO UPDATE SET gen = gen + 1; END;"
                     "CREATE TRIGGER IF NOT EXISTS trg_documents_gen_del AFTER DELETE ON "
                     "documents BEGIN INSERT INTO doc_chunk_generation (owner, gen) VALUES "
                     "(COALESCE(CASE WHEN OLD.is_global THEN 0 ELSE OLD.user_id END, 0), 1) "
                     "ON CONFLICT(owner) DO UPDATE SET gen = gen + 1; END;"
                     "CREATE TABLE IF NOT EXISTS memory_fact_sources ("
                     "  fact_id INTEGER NOT NULL,"
                     "  conversation_id INTEGER NOT NULL,"
                     "  PRIMARY KEY (fact_id, conversation_id),"
                     "  FOREIGN KEY (fact_id) REFERENCES memory_facts(id) ON DELETE CASCADE,"
                     "  FOREIGN KEY (conversation_id) REFERENCES conversations(id) ON DELETE "
                     "CASCADE"
                     ") WITHOUT ROWID;"
                     "CREATE INDEX IF NOT EXISTS idx_memory_fact_sources_conv ON "
                     "memory_fact_sources(conversation_id);"
                     "UPDATE memory_facts SET origin_unsourced = 1 WHERE "
                     "source_conversation_id IS NULL;"
                     "UPDATE memory_preferences SET origin_unsourced = 1 WHERE "
                     "source_conversation_id IS NULL;"
                     "UPDATE memory_relations SET origin_unsourced = 1 WHERE "
                     "source_conversation_id IS NULL;"
                     "INSERT OR IGNORE INTO memory_fact_sources (fact_id, conversation_id) "
                     "SELECT id, source_conversation_id FROM memory_facts WHERE "
                     "source_conversation_id IN (SELECT id FROM conversations);"
                     "CREATE TABLE IF NOT EXISTS memory_relation_sources ("
                     "  relation_id INTEGER NOT NULL,"
                     "  conversation_id INTEGER NOT NULL,"
                     "  PRIMARY KEY (relation_id, conversation_id),"
                     "  FOREIGN KEY (relation_id) REFERENCES memory_relations(id) ON DELETE "
                     "CASCADE,"
                     "  FOREIGN KEY (conversation_id) REFERENCES conversations(id) ON DELETE "
                     "CASCADE"
                     ") WITHOUT ROWID;"
                     "CREATE INDEX IF NOT EXISTS idx_memory_relation_sources_conv ON "
                     "memory_relation_sources(conversation_id);"
                     "INSERT OR IGNORE INTO memory_relation_sources (relation_id, "
                     "conversation_id) SELECT id, source_conversation_id FROM "
                     "memory_relations WHERE source_conversation_id IN (SELECT id FROM "
                     "conversations);"
                     "CREATE TABLE IF NOT EXISTS memory_preference_sources ("
                     "  preference_id INTEGER NOT NULL,"
                     "  conversation_id INTEGER NOT NULL,"
                     "  PRIMARY KEY (preference_id, conversation_id),"
                     "  FOREIGN KEY (preference_id) REFERENCES memory_preferences(id) ON DELETE "
                     "CASCADE,"
                     "  FOREIGN KEY (conversation_id) REFERENCES conversations(id) ON DELETE "
                     "CASCADE"
                     ") WITHOUT ROWID;"
                     "CREATE INDEX IF NOT EXISTS idx_memory_preference_sources_conv ON "
                     "memory_preference_sources(conversation_id);"
                     "INSERT OR IGNORE INTO memory_preference_sources (preference_id, "
                     "conversation_id) SELECT id, source_conversation_id FROM "
                     "memory_preferences WHERE source_conversation_id IN (SELECT id FROM "
                     "conversations);",
                     NULL, NULL, &errmsg);
      if (rc != SQLITE_OK) {
         OLOG_ERROR("auth_db: v89 migration (memory sources, chunk generation) failed: %s",
                    errmsg ? errmsg : "unknown");
         v89_ok = false;
      } else {
         v89_ok = true;
      }
      sqlite3_free(errmsg);
      errmsg = NULL;
   }

   /* v90: llm_usage_log, one row per LLM call.  The base schema creates it on
    * every start; repeated here (idempotent) so the bump is gated on it. */
   bool v90_ok = (current_version >= 90);
   if (current_version < 90) {
      rc = sqlite3_exec(s_db.db, LLM_USAGE_LOG_SCHEMA_SQL, NULL, NULL, &errmsg);
      if (rc != SQLITE_OK) {
         OLOG_ERROR("auth_db: v90 migration (llm_usage_log) failed: %s",
                    errmsg ? errmsg : "unknown");
      } else {
         v90_ok = true;
      }
      sqlite3_free(errmsg);
      errmsg = NULL;
   }

   /* v91: llm_usage_log.binding_* — what Anthropic's thinking binding controls
    * reported dropping (input_transformations).  Base SCHEMA_SQL carries the
    * columns; these ALTERs back-fill a v90 table.  Gated `< 91` so they also run
    * on fresh installs (duplicate-column expected + tolerated, as v87). */
   bool v91_ok = (current_version >= 91);
   if (current_version < 91) {
      static const char *const v91_sql[] = {
         "ALTER TABLE llm_usage_log ADD COLUMN binding_reported INTEGER NOT NULL DEFAULT 0",
         "ALTER TABLE llm_usage_log ADD COLUMN binding_prefix_drops INTEGER NOT NULL DEFAULT 0",
         "ALTER TABLE llm_usage_log ADD COLUMN binding_model_drops INTEGER NOT NULL DEFAULT 0",
         "ALTER TABLE llm_usage_log ADD COLUMN binding_other_drops INTEGER NOT NULL DEFAULT 0",
      };
      v91_ok = true;
      for (size_t i = 0; i < sizeof(v91_sql) / sizeof(v91_sql[0]); i++) {
         rc = sqlite3_exec(s_db.db, v91_sql[i], NULL, NULL, &errmsg);
         const bool duplicate = (errmsg && strstr(errmsg, "duplicate column"));
         if (rc != SQLITE_OK && !duplicate) {
            OLOG_ERROR("auth_db: v91 migration (llm_usage_log binding) failed: %s",
                       errmsg ? errmsg : "unknown");
            v91_ok = false;
         }
         sqlite3_free(errmsg);
         errmsg = NULL;
      }
   }

   /* v92: messages.llm_blocks (an assistant turn's stored blocks, read only to
    * rebuild an LLM context), the trigger that drops them when a row's text
    * changes, and a re-render of voice rows saved as raw Claude block arrays.
    * Idempotent (probe-guarded ALTER, IF NOT EXISTS trigger, a scrub that
    * finds nothing once run). */
   bool v92_ok = (current_version >= 92);
   if (current_version < 92) {
      if (auth_db_migrations_v92(s_db.db) == AUTH_DB_SUCCESS) {
         v92_ok = true;
      } else {
         OLOG_ERROR("auth_db: v92 migration (message turn blocks) failed");
      }
   }

   /* v93: voice rows whose tool calls the old voice save dropped (an empty
    * assistant turn, results without a call id) become text notes.  After v92,
    * whose columns it reads.  Idempotent. */
   bool v93_ok = (current_version >= 93);
   if (current_version < 93) {
      if (auth_db_migrations_v93(s_db.db) == AUTH_DB_SUCCESS) {
         v93_ok = true;
      } else {
         OLOG_ERROR("auth_db: v93 migration (voice rows without tool calls) failed");
      }
   }

   /* v94: messages.kind, the frozen request prefix (prompt_blobs + conversation
    * columns) and stable memory citation handles.  Idempotent (probe-guarded
    * ALTERs, IF NOT EXISTS indexes); no data changes. */
   bool v94_ok = (current_version >= 94);
   if (current_version < 94) {
      if (auth_db_migrations_v94(s_db.db) == AUTH_DB_SUCCESS) {
         v94_ok = true;
      } else {
         OLOG_ERROR("auth_db: v94 migration (message kinds, frozen prefix) failed");
      }
   }

   /* v95: memory_facts.superseded_at, so a merged fact is pruned a window
    * after its merge, not its creation.  Idempotent (probe-guarded ALTER; the
    * stamp only fills NULLs). */
   bool v95_ok = (current_version >= 95);
   if (current_version < 95) {
      if (auth_db_migrations_v95(s_db.db) == AUTH_DB_SUCCESS) {
         v95_ok = true;
      } else {
         OLOG_ERROR("auth_db: v95 migration (memory_facts.superseded_at) failed");
      }
   }

   /* v96: a compacted conversation's summary moved into its first kept
    * question, so the reasoning its kept turns recorded is left behind once. */
   bool v96_ok = (current_version >= 96);
   if (current_version < 96) {
      if (auth_db_migrations_v96(s_db.db) == AUTH_DB_SUCCESS) {
         v96_ok = true;
      } else {
         OLOG_ERROR("auth_db: v96 migration (compacted conversations' reasoning floor) failed");
      }
   }

   /* v97: tool_results, a tool result kept whole behind the view the model is
    * shown.  Idempotent (IF NOT EXISTS; the base schema runs the same DDL). */
   bool v97_ok = (current_version >= 97);
   if (current_version < 97) {
      if (auth_db_migrations_v97(s_db.db) == AUTH_DB_SUCCESS) {
         v97_ok = true;
      } else {
         OLOG_ERROR("auth_db: v97 migration (tool_results) failed");
      }
   }

   /* v98: messages rebuilt once (same rows, ids and sequence) with
    * messages.images, and kinds checked by triggers instead of a CHECK (kind
    * tool_change).  Needs room for a copy of the table; held otherwise. */
   bool v98_ok = (current_version >= 98);
   if (!v98_ok) {
      if (auth_db_migrations_v98(s_db.db, db_path) == AUTH_DB_SUCCESS) {
         v98_ok = true;
      } else {
         /* Fatal: every message read and write needs the v98 table, so there
          * is no degraded mode to run in.  The step logged why (and, when it
          * is room, how much to free); the next start tries again. */
         OLOG_ERROR("auth_db: v98 migration (messages rebuild: images, kind triggers) failed; "
                    "the database stays at v%d and DAWN cannot start until it succeeds",
                    current_version);
         return AUTH_DB_FAILURE;
      }
   }

   /* v99: memory_citation_audit.referenced_ids (the items a turn named again
    * rather than sent).  Idempotent (probe-guarded ALTER). */
   bool v99_ok = (current_version >= 99);
   if (current_version < 99) {
      if (auth_db_migrations_v99(s_db.db) == AUTH_DB_SUCCESS) {
         v99_ok = true;
      } else {
         OLOG_ERROR("auth_db: v99 migration (memory_citation_audit.referenced_ids) failed");
      }
   }

   /* v100: compaction summaries stored as they are sent (neutralized once,
    * replayed verbatim); one whose rendering that changes is a declared
    * boundary for its conversation. */
   bool v100_ok = (current_version >= 100);
   if (current_version < 100) {
      if (auth_db_migrations_v100(s_db.db) == AUTH_DB_SUCCESS) {
         v100_ok = true;
      } else {
         OLOG_ERROR("auth_db: v100 migration (compaction summaries stored as sent) failed");
      }
   }

   /* v101: messaging channels bound to the person who linked them, and SMS
    * links verified by a code texted to the number. */
   bool v101_ok = (current_version >= 101);
   if (current_version < 101) {
      if (auth_db_migrations_v101(s_db.db) == AUTH_DB_SUCCESS) {
         v101_ok = true;
      } else {
         OLOG_ERROR("auth_db: v101 migration (messaging channel owners) failed");
      }
   }

   /* v102: messages.email_ref (the email a question was asked about). */
   bool v102_ok = (current_version >= 102);
   if (current_version < 102) {
      if (auth_db_migrations_v102(s_db.db) == AUTH_DB_SUCCESS) {
         v102_ok = true;
      } else {
         OLOG_ERROR("auth_db: v102 migration (messages.email_ref) failed");
      }
   }

   /* v103: memory_relations.closed_by_fact_id (what a restore reopens). */
   bool v103_ok = (current_version >= 103);
   if (current_version < 103) {
      if (auth_db_migrations_v103(s_db.db) == AUTH_DB_SUCCESS) {
         v103_ok = true;
      } else {
         OLOG_ERROR("auth_db: v103 migration (memory_relations.closed_by_fact_id) failed");
      }
   }

   /* v104: memory_facts.superseded_kind; index on closed_by_fact_id. */
   bool v104_ok = (current_version >= 104);
   if (current_version < 104) {
      if (auth_db_migrations_v104(s_db.db) == AUTH_DB_SUCCESS) {
         v104_ok = true;
      } else {
         OLOG_ERROR("auth_db: v104 migration (memory_facts.superseded_kind) failed");
      }
   }

   /* v105 and v106: calendars fetched and stored again once (no schema change):
    * repeats in the event's own zone (v105), then cancelled and moved instances
    * applied (v106).  One refetch covers both. */
   bool v106_ok = (current_version >= 106);
   if (current_version < 106) {
      if (auth_db_migrations_calendar_refetch(s_db.db) == AUTH_DB_SUCCESS) {
         v106_ok = true;
      } else {
         OLOG_ERROR("auth_db: v106 migration (calendar re-fetch) failed");
      }
   }

   /* v107: a user's time zone setting: unset or a real zone. */
   bool v107_ok = (current_version >= 107);
   if (current_version < 107) {
      if (auth_db_migrations_v107(s_db.db) == AUTH_DB_SUCCESS) {
         v107_ok = true;
      } else {
         OLOG_ERROR("auth_db: v107 migration (time zone settings) failed");
      }
   }

   /* v108: a repeating event's time of day on its owner's clock.  Only once
    * v107 has run, so owners who never chose a zone read as the daemon's and
    * stay put (v108 converts once: it marks itself done). */
   bool v108_ok = (current_version >= 108);
   if (current_version < 108 && v107_ok) {
      if (auth_db_migrations_v108(s_db.db) == AUTH_DB_SUCCESS) {
         v108_ok = true;
      } else {
         OLOG_ERROR("auth_db: v108 migration (scheduled times of day) failed");
      }
   }

   /* v109: message_unprompted. */
   bool v109_ok = (current_version >= 109);
   if (current_version < 109) {
      if (auth_db_migrations_v109(s_db.db) == AUTH_DB_SUCCESS) {
         v109_ok = true;
      } else {
         OLOG_ERROR("auth_db: v109 migration (message_unprompted) failed");
      }
   }

   /* v110: forgotten memories (records and extraction floors). */
   bool v110_ok = (current_version >= 110);
   if (current_version < 110) {
      if (auth_db_migrations_v110(s_db.db) == AUTH_DB_SUCCESS) {
         v110_ok = true;
      } else {
         OLOG_ERROR("auth_db: v110 migration (forgotten memories) failed");
      }
   }

   /* v111: the zone each scheduled event was placed in. */
   bool v111_ok = (current_version >= 111);
   if (current_version < 111)
      v111_ok = auth_db_migrations_v111(s_db.db) == AUTH_DB_SUCCESS;

   /* v112: a user's persona in two halves (values, voice). */
   bool v112_ok = (current_version >= 112);
   if (current_version < 112) {
      v112_ok = auth_db_migrations_v112(s_db.db) == AUTH_DB_SUCCESS;
   }

   /* v113: memory_facts.origin, the outside kind on facts, relations and
    * summaries, and the consolidation record tables. */
   bool v113_ok = (current_version >= 113);
   if (current_version < 113) {
      v113_ok = auth_db_migrations_v113(s_db.db) == AUTH_DB_SUCCESS;
   }
   /* Indexes added to the v113 tables after v113 shipped: a database already
    * there gets them here (no new version; IF NOT EXISTS makes it a no-op). */
   if (v113_ok) {
      char *err = NULL;
      if (!auth_db_column_exists(s_db.db, "memory_consolidation_ops", "source_conversation_id") &&
          sqlite3_exec(s_db.db,
                       "ALTER TABLE memory_consolidation_ops ADD "
                       "COLUMN " MEMORY_CONSOLIDATION_OPS_SOURCE_COL,
                       NULL, NULL, &err) != SQLITE_OK) {
         OLOG_WARNING("auth_db: consolidation record column: %s", err ? err : "?");
      }
      sqlite3_free(err);
      err = NULL;
      if (!auth_db_column_exists(s_db.db, "memory_consolidation_ops", "reason_by") &&
          sqlite3_exec(s_db.db,
                       "ALTER TABLE memory_consolidation_ops ADD "
                       "COLUMN " MEMORY_CONSOLIDATION_OPS_REASON_BY_COL,
                       NULL, NULL, &err) != SQLITE_OK) {
         OLOG_WARNING("auth_db: consolidation record column: %s", err ? err : "?");
      }
      sqlite3_free(err);
      err = NULL;
      if (sqlite3_exec(s_db.db,
                       MEMORY_CONSOLIDATION_LATER_INDEXES_SQL MEMORY_CONSOLIDATION_SOURCE_INDEX_SQL,
                       NULL, NULL, &err) != SQLITE_OK) {
         OLOG_WARNING("auth_db: consolidation record indexes: %s", err ? err : "?");
      }
      sqlite3_free(err);
   }

   /* v114: documents.outside, a note's outside kind, and documents.own.  Run
    * on its columns, not only the version: steps developed side by side can
    * reach a database out of order, so one stamped past 114 by a later step
    * may still lack them.  Such a database keeps its version (the bump below
    * never lowers it); a failure here retries on the next start. */
   bool v114_ok = true;
   if (current_version < 114 || auth_db_migrations_v114_pending(s_db.db)) {
      v114_ok = auth_db_migrations_v114(s_db.db) == AUTH_DB_SUCCESS;
   }

   /* v115: which of DAWN's posts still replay (those stored before it). */
   bool v115_ok = (current_version >= 115);
   if (current_version < 115) {
      v115_ok = auth_db_migrations_v115(s_db.db) == AUTH_DB_SUCCESS;
   }

   /* v116: reasoning left behind where its replay dropped it; the range
    * extraction record. */
   bool v116_ok = (current_version >= 116);
   if (current_version < 116) {
      v116_ok = auth_db_migrations_v116(s_db.db) == AUTH_DB_SUCCESS;
   }

   /* v117: message_stopped. */
   bool v117_ok = (current_version >= 117);
   if (current_version < 117) {
      v117_ok = auth_db_migrations_v117(s_db.db) == AUTH_DB_SUCCESS;
   }

   /* v118: briefings stored with a tool and no steps get it as step 0. */
   bool v118_ok = (current_version >= 118);
   if (current_version < 118) {
      v118_ok = auth_db_migrations_v118(s_db.db) == AUTH_DB_SUCCESS;
   }

   /* v119: every fact's normalized_hash recomputed from its stored text. */
   bool v119_ok = (current_version >= 119);
   if (current_version < 119) {
      v119_ok = auth_db_migrations_v119(s_db.db) == AUTH_DB_SUCCESS;
   }

   /* v120: message_failed. */
   bool v120_ok = (current_version >= 120);
   if (current_version < 120) {
      v120_ok = auth_db_migrations_v120(s_db.db) == AUTH_DB_SUCCESS;
   }

   /* v121: summary_nodes.superseded_by; each compacted conversation's stack. */
   bool v121_ok = (current_version >= 121);
   if (current_version < 121) {
      v121_ok = auth_db_migrations_v121(s_db.db) == AUTH_DB_SUCCESS;
   }

   /* Log migration if upgrading from an older version */
   if (current_version > 0 && current_version < AUTH_DB_SCHEMA_VERSION) {
      OLOG_INFO("auth_db: migrated schema from v%d to v%d", current_version,
                AUTH_DB_SCHEMA_VERSION);
   } else if (current_version == 0) {
      OLOG_INFO("auth_db: created schema v%d", AUTH_DB_SCHEMA_VERSION);
   }

   /* Only update schema_version if we actually migrated or created fresh,
    * AND every per-version migration step that gates a bump succeeded.
    * `v48_ok` is the tracking flag for the v48 (FTS5 / BM25) migration —
    * extend the conjunction below as future migrations add their own
    * success gates.  Without this, a transient CREATE / backfill failure
    * would leave the DB advertised as v48 with no FTS5 table, and the
    * next boot's prepare_statements pass would fail (hard) on the BM25
    * statement prep, with no operator-visible recovery path.
    *
    * Never downgrade — prevents old code from corrupting a newer DB. */
   const bool ready_to_bump = v48_ok && v49_ok && v50_ok && v51_ok && v52_ok && v53_ok && v54_ok &&
                              v55_ok && v56_ok && v57_ok && v58_ok && v59_ok && v60_ok && v61_ok &&
                              v62_ok && v63_ok && v64_ok && v65_ok && v66_ok && v67_ok && v68_ok &&
                              v69_ok && v70_ok && v71_ok && v72_ok && v73_ok && v74_ok && v75_ok &&
                              v76_ok && v77_ok && v78_ok && v79_ok && v80_ok && v81_ok && v82_ok &&
                              v83_ok && v84_ok && v85_ok && v86_ok && v87_ok && v88_ok && v89_ok &&
                              v90_ok && v91_ok && v92_ok && v93_ok && v94_ok && v95_ok && v96_ok &&
                              v97_ok && v98_ok && v99_ok && v100_ok && v101_ok && v102_ok &&
                              v103_ok && v104_ok && v106_ok && v107_ok && v108_ok && v109_ok &&
                              v110_ok && v111_ok && v112_ok && v113_ok && v114_ok && v115_ok &&
                              v116_ok && v117_ok && v118_ok && v119_ok && v120_ok && v121_ok;
   if (current_version < AUTH_DB_SCHEMA_VERSION && ready_to_bump) {
      rc = sqlite3_exec(s_db.db, "DELETE FROM schema_version", NULL, NULL, &errmsg);
      if (rc != SQLITE_OK) {
         OLOG_WARNING("auth_db: failed to clear schema_version: %s", errmsg ? errmsg : "unknown");
         sqlite3_free(errmsg);
         errmsg = NULL;
      }
      rc = sqlite3_exec(s_db.db,
                        "INSERT INTO schema_version (version) VALUES (" STRINGIFY(
                            AUTH_DB_SCHEMA_VERSION) ")",
                        NULL, NULL, &errmsg);
      if (rc != SQLITE_OK) {
         OLOG_ERROR("auth_db: failed to set schema version: %s", errmsg ? errmsg : "unknown");
         sqlite3_free(errmsg);
         return AUTH_DB_FAILURE;
      }
   } else if (current_version > AUTH_DB_SCHEMA_VERSION) {
      OLOG_WARNING("auth_db: database is newer (v%d) than code (v%d) — not downgrading",
                   current_version, AUTH_DB_SCHEMA_VERSION);
   } else if (current_version < AUTH_DB_SCHEMA_VERSION && !ready_to_bump) {
      OLOG_WARNING("auth_db: schema_version held at v%d (target v%d) — one or more migration "
                   "steps failed; daemon will retry on next boot",
                   current_version, AUTH_DB_SCHEMA_VERSION);
   }

   return AUTH_DB_SUCCESS;
}

/* Whether @p table has column @p col (auth_db_internal.h). */
bool auth_db_column_exists(sqlite3 *db, const char *table, const char *col) {
   char sql[128];
   snprintf(sql, sizeof(sql), "PRAGMA table_info(%s)", table);
   sqlite3_stmt *st = NULL;
   if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK) {
      return false;
   }
   bool found = false;
   while (sqlite3_step(st) == SQLITE_ROW) {
      const unsigned char *name = sqlite3_column_text(st, 1);
      if (name && strcmp((const char *)name, col) == 0) {
         found = true;
         break;
      }
   }
   sqlite3_finalize(st);
   return found;
}
