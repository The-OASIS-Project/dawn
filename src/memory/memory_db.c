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
 * Memory Database — core / shared helpers + per-user utility ops.
 *
 * Phase 6 source split: per-noun CRUD lives in sibling files —
 *   memory_db_facts.c       (24 fact functions + FTS5 maintenance)
 *   memory_db_summaries.c   (12 summary functions incl. semantic search)
 *   memory_db_prefs.c       (5 preference functions)
 *   memory_db_entities.c    (11 entity functions + memory_make_canonical_name)
 *   memory_db_relations.c   (relation functions + SPECIAL_RELATIONS /
 *                            CONTRADICTORY_PAIRS)
 *   memory_db_alias.c       (Phase 1/2 equivalence-class resolver cascade)
 *   memory_db_provenance.c  (Phase B provenance reads)
 *   memory_db_admin.c       (reextract: reset, cost estimate, worker)
 *
 * This TU keeps:
 *   - cross-domain helpers (bind_provenance / build_like_pattern) exposed via
 *     memory_db_internal.h
 *   - user-wide cleanup (memory_db_delete_user_memories)
 *   - aggregate stats (memory_db_get_stats / memory_db_get_all_user_ids)
 *   - extraction tracking (last_extracted_* / undo_extraction_attempt)
 *   - decay + maintenance worker entry points
 */

#define AUTH_DB_INTERNAL_ALLOWED
#include "memory/memory_db.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

#include "auth/auth_db_internal.h"
#include "logging.h"
#include "memory/memory_db_internal.h"
#include "memory/memory_embeddings.h"
#include "memory/memory_stem.h"

/* =============================================================================
 * Cross-domain helpers exposed to sibling memory_db_*.c TUs.
 *
 * These were `static` in the pre-split monolithic memory_db.c.  Promoted to
 * non-static + given a `memory_db_internal_` prefix so the new per-noun TUs
 * can share one canonical implementation per helper.  NOT a public API —
 * see memory_db_internal.h.
 * ============================================================================= */

/* Bind provenance columns to sequential params at positions (base), (base+1), (base+2).
 * Emits SQLITE_NULL for all three when prov is NULL or prov->conv_id <= 0. */
void memory_db_internal_bind_provenance(sqlite3_stmt *stmt,
                                        int base,
                                        const memory_provenance_t *prov) {
   if (prov && prov->conv_id > 0) {
      sqlite3_bind_int64(stmt, base, prov->conv_id);
      sqlite3_bind_int64(stmt, base + 1, prov->msg_id_start);
      sqlite3_bind_int64(stmt, base + 2, prov->msg_id_end);
   } else {
      sqlite3_bind_null(stmt, base);
      sqlite3_bind_null(stmt, base + 1);
      sqlite3_bind_null(stmt, base + 2);
   }
}

/* Build LIKE pattern with wildcards.  Escapes the LIKE metacharacters %, _, \\
 * with backslash; callers SHOULD pair this with `ESCAPE '\\'` on the SQL side
 * (most existing call sites omit ESCAPE because their queries don't expect a
 * literal %/_ in user input — defense-in-depth either way). */
void memory_db_internal_source_add_locked(memory_source_kind_t kind,
                                          int64_t row_id,
                                          int64_t conv_id) {
   sqlite3_stmt *stmt = kind == MEMORY_SOURCE_FACT       ? s_db.stmt_memory_fact_source_add
                        : kind == MEMORY_SOURCE_RELATION ? s_db.stmt_memory_relation_source_add
                                                         : s_db.stmt_memory_pref_source_add;
   if (row_id <= 0 || conv_id <= 0) {
      return;
   }
   if (!stmt) {
      /* The v89 tables are missing (a failed migration): a forget would then
       * see only the row's latest source.  Say so once. */
      static bool warned;
      if (!warned) {
         warned = true;
         OLOG_WARNING("memory_db: memory source tables unavailable; forgetting a conversation "
                      "can only see each memory's latest source");
      }
      return;
   }
   sqlite3_reset(stmt);
   sqlite3_bind_int64(stmt, 1, row_id);
   sqlite3_bind_int64(stmt, 2, conv_id);
   if (sqlite3_step(stmt) != SQLITE_DONE) {
      OLOG_WARNING("memory_db: recording source of memory row %lld (kind %d) failed: %s",
                   (long long)row_id, (int)kind, sqlite3_errmsg(s_db.db));
   }
   sqlite3_reset(stmt);
}

void memory_db_internal_build_like_pattern(const char *keywords,
                                           char *out_pattern,
                                           size_t max_len) {
   if (!keywords || !out_pattern || max_len < 4) {
      if (out_pattern && max_len > 0) {
         out_pattern[0] = '\0';
      }
      return;
   }

   /* Build pattern with escaped LIKE metacharacters (%, _, \) */
   size_t out_idx = 0;
   out_pattern[out_idx++] = '%';

   for (size_t i = 0; keywords[i] != '\0' && out_idx < max_len - 3; i++) {
      char c = keywords[i];
      /* Escape LIKE metacharacters with backslash */
      if (c == '%' || c == '_' || c == '\\') {
         if (out_idx < max_len - 4) {
            out_pattern[out_idx++] = '\\';
            out_pattern[out_idx++] = c;
         }
      } else {
         out_pattern[out_idx++] = c;
      }
   }

   out_pattern[out_idx++] = '%';
   out_pattern[out_idx] = '\0';
}

/* =============================================================================
 * Utility Operations
 * ============================================================================= */

/* Each of the user's facts' keyword-index (FTS5) rows removed, before the
 * facts go.  The index is contentless: a row can only be removed with the
 * stems it was made from, made here, under the lock, from the stored text, as
 * the per-pattern delete does (the stemmer's mutex is a leaf).  The index is
 * derived (search joins back to the facts, whose ids are never reused), so a
 * row that isn't there is skipped and one that won't go (stems made by an
 * older stemmer) is left behind and logged, not a reason to keep the user's
 * memory.  false only when the database ends the transaction.  Caller holds
 * the lock and the transaction. */
static bool delete_user_fact_fts_locked(int user_id) {
   if (!s_db.stmt_memory_facts_fts_delete) {
      return true; /* no keyword index on this database */
   }
   sqlite3_stmt *st = NULL;
   sqlite3_stmt *has = NULL;
   bool ok = sqlite3_prepare_v2(s_db.db,
                                "SELECT id, fact_text FROM memory_facts WHERE user_id = ?1", -1,
                                &st, NULL) == SQLITE_OK &&
             sqlite3_prepare_v2(s_db.db, "SELECT 1 FROM memory_facts_fts WHERE rowid = ?1", -1,
                                &has, NULL) == SQLITE_OK;
   if (ok) {
      sqlite3_bind_int(st, 1, user_id);
   }
   char stems[MEMORY_FACT_STEMS_MAX];
   int left = 0;
   int rc = SQLITE_DONE;
   while (ok && (rc = sqlite3_step(st)) == SQLITE_ROW) {
      const int64_t id = sqlite3_column_int64(st, 0);
      sqlite3_reset(has);
      sqlite3_bind_int64(has, 1, id);
      const bool indexed = sqlite3_step(has) == SQLITE_ROW;
      sqlite3_reset(has);
      if (!indexed) {
         continue;
      }
      const unsigned char *text = sqlite3_column_text(st, 1);
      stems[0] = '\0';
      (void)memory_stem_string(text ? (const char *)text : "", stems, sizeof(stems));
      if (memory_db_internal_fts5_delete_fact_locked(id, stems) != 0) {
         left++;
         ok = !sqlite3_get_autocommit(s_db.db); /* the transaction is still there */
      }
   }
   sqlite3_finalize(st);
   sqlite3_finalize(has);
   if (left > 0) {
      OLOG_WARNING("memory_db: user %d: %d keyword-index rows left behind", user_id, left);
   }
   return ok && rc == SQLITE_DONE;
}

int memory_db_internal_delete_user_memories_locked(int user_id, unsigned flags) {
   if (user_id <= 0) {
      return MEMORY_DB_FAILURE;
   }
   /* FK-safe order.  Facts before entities: each entity's delete looks up the
    * facts naming it (the foreign key's SET NULL), a lookup by
    * subject_entity_id alone that the (user_id, subject_entity_id) index can't
    * serve, so it scans memory_facts; with the user's facts gone first, only
    * other users' are left to scan. */
   static const struct {
      const char *sql;
      unsigned skip; /* the flag that keeps this step's rows */
   } k_steps[] = {
      { "DELETE FROM memory_consolidation_batches WHERE user_id = ?", 0 },
      { "DELETE FROM memory_consolidation_ops WHERE user_id = ?", 0 },
      { "DELETE FROM memory_relations WHERE user_id = ?", 0 },
      /* Before the entities: an alias record's target can't be NULL, which is
       * what deleting its entity would set it to. */
      { "DELETE FROM memory_entity_aliases WHERE user_id = ?", 0 },
      { "DELETE FROM memory_facts WHERE user_id = ?", 0 },
      /* Contacts and merge proposals go with their entities. */
      { "DELETE FROM memory_entities WHERE user_id = ?", 0 },
      { "DELETE FROM memory_preferences WHERE user_id = ?", 0 },
      { "DELETE FROM memory_summaries WHERE user_id = ?", 0 },
      { "DELETE FROM memory_forgotten WHERE user_id = ?", MEMORY_DELETE_KEEP_FORGOTTEN },
      // NOLINTNEXTLINE(bugprone-suspicious-missing-comma): one statement split across lines
      { "UPDATE conversations SET " CONV_MARK_EXTRACTED_SET_SQL " WHERE user_id = ?",
        MEMORY_DELETE_KEEP_MARKS },
   };
   bool ok = delete_user_fact_fts_locked(user_id);
   if (!ok) {
      OLOG_ERROR("memory_db: removing user %d's keyword index failed", user_id);
   }
   for (size_t i = 0; ok && i < sizeof(k_steps) / sizeof(k_steps[0]); i++) {
      if (flags & k_steps[i].skip) {
         continue;
      }
      sqlite3_stmt *stmt = NULL;
      ok = sqlite3_prepare_v2(s_db.db, k_steps[i].sql, -1, &stmt, NULL) == SQLITE_OK;
      if (ok) {
         sqlite3_bind_int(stmt, 1, user_id);
         ok = sqlite3_step(stmt) == SQLITE_DONE;
      }
      if (!ok) {
         OLOG_ERROR("memory_db: delete_user_memories step %zu failed: %s", i,
                    sqlite3_errmsg(s_db.db));
      }
      sqlite3_finalize(stmt);
   }
   return ok ? MEMORY_DB_SUCCESS : MEMORY_DB_FAILURE;
}

int memory_db_delete_user_memories_ex(int user_id, unsigned flags) {
   if (user_id <= 0) {
      return MEMORY_DB_FAILURE;
   }
   AUTH_DB_LOCK_OR_RETURN(MEMORY_DB_FAILURE);
   bool ok = auth_db_txn_begin_locked("memory_db: delete_user_memories") == AUTH_DB_SUCCESS;
   ok = ok && memory_db_internal_delete_user_memories_locked(user_id, flags) == MEMORY_DB_SUCCESS;
   const bool committed = auth_db_txn_end_locked(ok ? AUTH_DB_SUCCESS : AUTH_DB_FAILURE,
                                                 "memory_db: delete_user_memories") ==
                          AUTH_DB_SUCCESS;
   AUTH_DB_UNLOCK();
   if (!ok || !committed) {
      return MEMORY_DB_FAILURE;
   }

   /* Drop in-memory embedding caches.  Without this, hybrid_search keeps
    * returning the deleted facts/entities until another invalidation fires
    * (e.g., a fresh embed_and_store).  Acquired *after* releasing the auth_db
    * lock — embedding_cache mutex is a leaf lock per ARCHITECTURE.md. */
   memory_embeddings_invalidate_all();

   OLOG_INFO("memory_db: deleted all memories for user %d", user_id);
   return MEMORY_DB_SUCCESS;
}

int memory_db_delete_user_memories(int user_id) {
   /* "Delete all" forgets what was learned so far: every conversation counts
    * as extracted, so memory recovery doesn't learn it all again (what is said
    * from now on is extracted as usual), not even by a reextract; the
    * forgotten-fact records go with the rest.  One transaction: all of it, or
    * none (a delete whose marks failed would come back). */
   return memory_db_delete_user_memories_ex(user_id, 0);
}

int memory_db_get_stats(int user_id, memory_stats_t *out_stats) {
   if (!out_stats) {
      return MEMORY_DB_FAILURE;
   }

   memset(out_stats, 0, sizeof(memory_stats_t));

   AUTH_DB_LOCK_OR_RETURN(MEMORY_DB_FAILURE);

   /* Combined stats query — single round-trip for all counts + date range */
   sqlite3_stmt *stmt = NULL;
   int rc = sqlite3_prepare_v2(
       s_db.db,
       "SELECT "
       "(SELECT COUNT(*) FROM memory_facts WHERE user_id = ?1 AND superseded_by IS NULL), "
       "(SELECT MIN(created_at) FROM memory_facts WHERE user_id = ?1 AND superseded_by IS NULL), "
       "(SELECT MAX(created_at) FROM memory_facts WHERE user_id = ?1 AND superseded_by IS NULL), "
       "(SELECT COUNT(*) FROM memory_preferences WHERE user_id = ?1), "
       "(SELECT COUNT(*) FROM memory_summaries WHERE user_id = ?1), "
       "(SELECT COUNT(*) FROM memory_entities WHERE user_id = ?1)",
       -1, &stmt, NULL);

   bool ok = false;
   if (rc == SQLITE_OK) {
      sqlite3_bind_int(stmt, 1, user_id);
      if (sqlite3_step(stmt) == SQLITE_ROW) {
         ok = true;
         out_stats->fact_count = sqlite3_column_int(stmt, 0);
         out_stats->oldest_fact = (time_t)sqlite3_column_int64(stmt, 1);
         out_stats->newest_fact = (time_t)sqlite3_column_int64(stmt, 2);
         out_stats->pref_count = sqlite3_column_int(stmt, 3);
         out_stats->summary_count = sqlite3_column_int(stmt, 4);
         out_stats->entity_count = sqlite3_column_int(stmt, 5);
      }
      sqlite3_finalize(stmt);
   }

   AUTH_DB_UNLOCK();
   return ok ? MEMORY_DB_SUCCESS : MEMORY_DB_FAILURE;
}

/* =============================================================================
 * Extraction Tracking
 * ============================================================================= */

int memory_db_get_last_extracted(int64_t conversation_id, int *count_out) {
   if (count_out)
      *count_out = 0;

   AUTH_DB_LOCK_OR_FAIL();

   sqlite3_stmt *stmt = s_db.stmt_conv_get_last_extracted;
   sqlite3_reset(stmt);
   sqlite3_bind_int64(stmt, 1, conversation_id);

   int result = 0;
   if (sqlite3_step(stmt) == SQLITE_ROW) {
      result = sqlite3_column_int(stmt, 0);
   }

   sqlite3_reset(stmt);
   AUTH_DB_UNLOCK();
   if (count_out)
      *count_out = result;
   return MEMORY_DB_SUCCESS;
}

int memory_db_set_last_extracted(int64_t conversation_id,
                                 int message_count,
                                 int64_t last_msg_id,
                                 int outside) {
   AUTH_DB_LOCK_OR_RETURN(MEMORY_DB_FAILURE);

   sqlite3_stmt *stmt = s_db.stmt_conv_set_last_extracted;
   sqlite3_reset(stmt);
   sqlite3_bind_int(stmt, 1, message_count);
   sqlite3_bind_int64(stmt, 2, last_msg_id);
   sqlite3_bind_int64(stmt, 3, conversation_id);
   sqlite3_bind_int(stmt, 4, outside);

   int rc = sqlite3_step(stmt);
   sqlite3_reset(stmt);

   AUTH_DB_UNLOCK();
   return (rc == SQLITE_DONE) ? MEMORY_DB_SUCCESS : MEMORY_DB_FAILURE;
}

int memory_db_undo_extraction_attempt(int64_t conversation_id) {
   if (conversation_id <= 0) {
      return MEMORY_DB_FAILURE;
   }
   AUTH_DB_LOCK_OR_RETURN(MEMORY_DB_FAILURE);

   /* Roll back the attempt stamp written by record_attempt in
    * memory_recovery.c.  Decrement to MAX(0, attempts - 1) so a transient
    * failure on the very first attempt drops the counter back to 0; reset
    * last_attempt_at to 0 so the recovery scan's
    * `extraction_last_attempt_at < updated_at` re-eligibility rule treats
    * the conv as never-attempted (it isn't dependent on `updated_at`
    * advancing). */
   sqlite3_stmt *stmt = NULL;
   if (sqlite3_prepare_v2(s_db.db,
                          "UPDATE conversations "
                          "SET extraction_attempts = MAX(0, extraction_attempts - 1), "
                          "    extraction_last_attempt_at = 0 "
                          "WHERE id = ?",
                          -1, &stmt, NULL) != SQLITE_OK) {
      AUTH_DB_UNLOCK();
      return MEMORY_DB_FAILURE;
   }
   sqlite3_bind_int64(stmt, 1, conversation_id);
   int rc = sqlite3_step(stmt);
   sqlite3_finalize(stmt);

   AUTH_DB_UNLOCK();
   return (rc == SQLITE_DONE) ? MEMORY_DB_SUCCESS : MEMORY_DB_FAILURE;
}

/* memory_db_facts_get_sources moved to memory_db_provenance.c (Phase B). */

int memory_db_get_last_extracted_msg_id(int64_t conversation_id, int64_t *msg_id_out) {
   if (!msg_id_out)
      return MEMORY_DB_FAILURE;
   *msg_id_out = 0;

   AUTH_DB_LOCK_OR_FAIL();

   sqlite3_stmt *stmt = NULL;
   int rc = sqlite3_prepare_v2(s_db.db,
                               "SELECT last_extracted_msg_id FROM conversations WHERE id = ?", -1,
                               &stmt, NULL);
   if (rc != SQLITE_OK) {
      AUTH_DB_UNLOCK();
      return MEMORY_DB_FAILURE;
   }
   sqlite3_bind_int64(stmt, 1, conversation_id);
   if (sqlite3_step(stmt) == SQLITE_ROW) {
      *msg_id_out = sqlite3_column_int64(stmt, 0);
   }
   sqlite3_finalize(stmt);
   AUTH_DB_UNLOCK();
   return MEMORY_DB_SUCCESS;
}

/* memory_db_fact_get_source moved to memory_db_provenance.c (Phase B). */

/* =============================================================================
 * Decay and Maintenance Operations (Phase 5)
 *
 * These use ad-hoc prepared statements (acceptable for once-daily execution).
 * ============================================================================= */

int memory_db_apply_fact_decay(int user_id,
                               float inferred_rate,
                               float explicit_rate,
                               float inferred_floor,
                               float explicit_floor,
                               int *count_out) {
   if (count_out)
      *count_out = 0;

   AUTH_DB_LOCK_OR_FAIL();

   sqlite3_stmt *stmt = NULL;
   int rc = sqlite3_prepare_v2(
       s_db.db,
       "UPDATE memory_facts SET confidence ="
       "  CASE WHEN source = 'explicit'"
       "    THEN MAX(?, confidence * powf(?, "
       "         (CAST(strftime('%s','now') AS REAL) - last_accessed) / 604800.0))"
       "    ELSE MAX(?, confidence * powf(?, "
       "         (CAST(strftime('%s','now') AS REAL) - last_accessed) / 604800.0))"
       "  END "
       /* note_doc_id IS NULL: bridge glosses (v61) must not decay — a rarely-read
        * note pointer would otherwise sink to the floor and rank poorly. */
       "WHERE user_id = ? AND superseded_by IS NULL AND last_accessed IS NOT NULL "
       "AND note_doc_id IS NULL",
       -1, &stmt, NULL);
   if (rc != SQLITE_OK) {
      OLOG_ERROR("memory_db: apply_fact_decay prepare failed: %s", sqlite3_errmsg(s_db.db));
      AUTH_DB_UNLOCK();
      return MEMORY_DB_FAILURE;
   }
   sqlite3_bind_double(stmt, 1, (double)explicit_floor);
   sqlite3_bind_double(stmt, 2, (double)explicit_rate);
   sqlite3_bind_double(stmt, 3, (double)inferred_floor);
   sqlite3_bind_double(stmt, 4, (double)inferred_rate);
   sqlite3_bind_int(stmt, 5, user_id);

   rc = sqlite3_step(stmt);
   int affected = sqlite3_changes(s_db.db);
   sqlite3_finalize(stmt);

   AUTH_DB_UNLOCK();

   if (rc != SQLITE_DONE) {
      OLOG_ERROR("memory_db: apply_fact_decay failed: %s", sqlite3_errmsg(s_db.db));
      return MEMORY_DB_FAILURE;
   }

   if (count_out)
      *count_out = affected;
   return MEMORY_DB_SUCCESS;
}

int memory_db_apply_pref_decay(int user_id, float pref_rate, float pref_floor, int *count_out) {
   if (count_out)
      *count_out = 0;

   AUTH_DB_LOCK_OR_FAIL();

   sqlite3_stmt *stmt = NULL;
   int rc = sqlite3_prepare_v2(
       s_db.db,
       "UPDATE memory_preferences SET confidence ="
       "  MAX(?, confidence * powf(?, "
       "      (CAST(strftime('%s','now') AS REAL) - updated_at) / 604800.0))"
       " WHERE user_id = ?",
       -1, &stmt, NULL);
   if (rc != SQLITE_OK) {
      OLOG_ERROR("memory_db: apply_pref_decay prepare failed: %s", sqlite3_errmsg(s_db.db));
      AUTH_DB_UNLOCK();
      return MEMORY_DB_FAILURE;
   }

   sqlite3_bind_double(stmt, 1, (double)pref_floor);
   sqlite3_bind_double(stmt, 2, (double)pref_rate);
   sqlite3_bind_int(stmt, 3, user_id);

   rc = sqlite3_step(stmt);
   int affected = sqlite3_changes(s_db.db);
   sqlite3_finalize(stmt);

   AUTH_DB_UNLOCK();

   if (rc != SQLITE_DONE) {
      OLOG_ERROR("memory_db: apply_pref_decay failed: %s", sqlite3_errmsg(s_db.db));
      return MEMORY_DB_FAILURE;
   }

   if (count_out)
      *count_out = affected;
   return MEMORY_DB_SUCCESS;
}

int memory_db_prune_low_confidence(int user_id, float threshold, int *count_out) {
   if (count_out)
      *count_out = 0;

   /* Log facts that will be pruned (audit trail for an irreversible operation). */
   AUTH_DB_LOCK_OR_FAIL();
   sqlite3_stmt *log_stmt = NULL;
   if (sqlite3_prepare_v2(s_db.db,
                          "SELECT id, fact_text, confidence, source FROM memory_facts "
                          "WHERE user_id = ? AND confidence < ? AND superseded_by IS NULL",
                          -1, &log_stmt, NULL) == SQLITE_OK) {
      sqlite3_bind_int(log_stmt, 1, user_id);
      sqlite3_bind_double(log_stmt, 2, (double)threshold);
      while (sqlite3_step(log_stmt) == SQLITE_ROW) {
         OLOG_INFO("memory_decay: pruning fact %ld (%.2f, %s): %.60s",
                   (long)sqlite3_column_int64(log_stmt, 0), sqlite3_column_double(log_stmt, 2),
                   (const char *)sqlite3_column_text(log_stmt, 3),
                   (const char *)sqlite3_column_text(log_stmt, 1));
      }
   }
   sqlite3_finalize(log_stmt);
   AUTH_DB_UNLOCK();

   /* With their history; note_doc_id IS NULL: never prune memory→note bridge
    * glosses (v61) — they are removed with their note, not by confidence. */
   return memory_db_internal_prune_with_history(
       user_id,
       "SELECT id, 0 FROM memory_facts WHERE user_id = ?1 AND confidence < ?3 AND superseded_by "
       "IS NULL AND note_doc_id IS NULL",
       0, (double)threshold, "low-confidence", count_out);
}

int memory_db_prune_old_summaries(int user_id, int retention_days, int *count_out) {
   if (count_out)
      *count_out = 0;

   AUTH_DB_LOCK_OR_FAIL();

   time_t cutoff = time(NULL) - ((time_t)retention_days * 24 * 60 * 60);

   sqlite3_stmt *stmt = NULL;
   int rc = sqlite3_prepare_v2(s_db.db,
                               "DELETE FROM memory_summaries WHERE user_id = ? AND created_at < ?",
                               -1, &stmt, NULL);
   if (rc != SQLITE_OK) {
      OLOG_ERROR("memory_db: prune_old_summaries prepare failed: %s", sqlite3_errmsg(s_db.db));
      AUTH_DB_UNLOCK();
      return MEMORY_DB_FAILURE;
   }

   sqlite3_bind_int(stmt, 1, user_id);
   sqlite3_bind_int64(stmt, 2, (int64_t)cutoff);

   rc = sqlite3_step(stmt);
   int deleted = sqlite3_changes(s_db.db);
   sqlite3_finalize(stmt);

   AUTH_DB_UNLOCK();

   if (rc != SQLITE_DONE) {
      OLOG_ERROR("memory_db: prune_old_summaries failed: %s", sqlite3_errmsg(s_db.db));
      return MEMORY_DB_FAILURE;
   }

   if (count_out)
      *count_out = deleted;
   if (deleted > 0) {
      OLOG_INFO("memory_db: pruned %d old summaries for user %d", deleted, user_id);
   }
   return MEMORY_DB_SUCCESS;
}

int memory_db_get_all_user_ids(int *out_ids, int max_ids, int *count_out) {
   if (count_out)
      *count_out = 0;
   if (!out_ids || max_ids <= 0) {
      return MEMORY_DB_FAILURE;
   }

   AUTH_DB_LOCK_OR_FAIL();

   sqlite3_stmt *stmt = NULL;
   int rc = sqlite3_prepare_v2(s_db.db,
                               "SELECT user_id FROM memory_facts "
                               "UNION SELECT user_id FROM memory_preferences "
                               "UNION SELECT user_id FROM memory_entities",
                               -1, &stmt, NULL);
   if (rc != SQLITE_OK) {
      OLOG_ERROR("memory_db: get_all_user_ids prepare failed: %s", sqlite3_errmsg(s_db.db));
      AUTH_DB_UNLOCK();
      return MEMORY_DB_FAILURE;
   }

   int count = 0;
   while (count < max_ids && sqlite3_step(stmt) == SQLITE_ROW) {
      out_ids[count++] = sqlite3_column_int(stmt, 0);
   }

   sqlite3_finalize(stmt);
   AUTH_DB_UNLOCK();
   if (count_out)
      *count_out = count;
   return MEMORY_DB_SUCCESS;
}
