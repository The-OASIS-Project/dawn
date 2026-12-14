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
 * The memory import's writer: each row of a chunk matched and inserted in one
 * hold of the database lock (facts, with their history, and preferences here;
 * the other kinds in memory_db_import_graph.c), and the merge links of facts
 * an import added.
 */

#define AUTH_DB_INTERNAL_ALLOWED
#define MEMORY_DB_IMPORT_INTERNAL_ALLOWED
#include "memory/memory_db_import.h"

#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "auth/auth_db_internal.h"
#include "logging.h"
#include "memory/memory_db.h"
#include "memory/memory_db_import_internal.h"
#include "memory/memory_db_internal.h"
#include "memory/memory_similarity.h"
#include "utils/string_utils.h"

/* First size of the export's fact list (it doubles as it fills). */
#define EXPORT_FACTS_INITIAL 256
/* First size of the import's forget-record list (likewise). */
#define FORGOTTEN_TEXTS_INITIAL 16

/* Closest existing facts a pasted line is compared with for a near-duplicate. */
#define IMPORT_SIMILAR_CANDIDATES 3

/* The user's facts with a hash: current first, then superseded, oldest first,
 * note glosses last (a note's words, never the user's: a row that is one is
 * known, and the gloss is never changed or a near match). */
static const char MATCH_SQL[] =
    "SELECT id, fact_text, superseded_by, note_doc_id IS NOT NULL FROM memory_facts "
    "WHERE user_id = ?1 AND normalized_hash = ?2 "
    "ORDER BY note_doc_id IS NOT NULL, superseded_by IS NOT NULL, id";
/* A fact (or gloss) the old export cut to 511 bytes: one of the user's facts,
 * longer than that, whose stored text starts with the row's (?2, ?3 bytes).
 * Byte-wise (CAST AS BLOB), as the cut was. */
static const char PREFIX_SQL[] =
    "SELECT id, superseded_by FROM memory_facts WHERE user_id = ?1 AND "
    "length(CAST(fact_text AS BLOB)) > ?4 AND "
    "substr(CAST(fact_text AS BLOB), 1, ?3) = CAST(?2 AS BLOB) "
    "ORDER BY superseded_by IS NOT NULL, id LIMIT 1";
static const char KEEPER_SQL[] = "SELECT superseded_by, fact_text FROM memory_facts "
                                 "WHERE id = ?1 AND user_id = ?2";
/* memory_db_internal_exec_locked: ?1 the user, ?2 the row. */
static const char MARK_UNSOURCED_SQL[] = "UPDATE memory_facts SET origin_unsourced = 1 "
                                         "WHERE user_id = ?1 AND id = ?2 AND origin_unsourced = 0";
static const char FORGET_DELETE_SQL[] =
    "DELETE FROM memory_forgotten WHERE user_id = ?1 AND id = ?2";
/* memory_db_internal_exec_locked: ?1 the user, ?2 the fact, ?3 the one it was
 * merged from (both this import's own rows). */
static const char FACT_LINK_SQL[] = "UPDATE memory_facts SET merged_from_id = ?3 "
                                    "WHERE user_id = ?1 AND id = ?2 AND merged_from_id IS NULL";

typedef struct {
   sqlite3_stmt *match;
   sqlite3_stmt *keeper;
   sqlite3_stmt *prefix; /* prepared on first use (a row at the old cut) */
} import_stmts_t;

/* What a fact row matched here. */
typedef struct {
   int64_t current_id; /* a current fact with its text */
   int64_t keeper_id;  /* else what superseded one with its text */
   int64_t matched_id; /* the row matched: current_id, or the superseded row itself */
   int64_t near_id;    /* pasted text: a current fact with only its hash */
   bool gloss;         /* current_id is a note gloss: known, never changed */
   /* History: a row with its text under the keeper looked for (0: none). */
   int64_t under_keeper;
   int64_t under_id;  /* that row */
   int64_t not_known; /* history: its chain's head, which is no match (0: none) */
} fact_match_t;

/* Set @p row's current value to a copy of @p text; false when out of memory
 * (the row is then failed: a value the user would be shown is missing). */
static bool set_current(memory_db_import_row_t *row, const unsigned char *text) {
   free(row->current);
   row->current = strdup(text ? (const char *)text : "");
   return row->current != NULL;
}

/* Into @p row's current value, the text of the fact at the head of
 * @p keeper_id's chain (the value that replaced the row's here); left empty
 * when the chain has no head (a cycle).  false when out of memory. */
static bool chain_head_text(import_stmts_t *st,
                            int user_id,
                            int64_t keeper_id,
                            memory_db_import_row_t *row) {
   bool ok = set_current(row, NULL);
   for (int depth = 0; ok && keeper_id > 0 && depth < MEMORY_CHAIN_DEPTH_MAX; depth++) {
      sqlite3_reset(st->keeper);
      sqlite3_bind_int64(st->keeper, 1, keeper_id);
      sqlite3_bind_int(st->keeper, 2, user_id);
      if (sqlite3_step(st->keeper) != SQLITE_ROW) {
         break;
      }
      ok = set_current(row, sqlite3_column_text(st->keeper, 1));
      keeper_id = sqlite3_column_int64(st->keeper, 0);
   }
   sqlite3_reset(st->keeper);
   if (ok && keeper_id > 0) { /* a cycle: no head */
      ok = set_current(row, NULL);
   }
   return ok;
}

/* One pass of match_fact over the facts with @p hash, compared as @p fold. */
static bool match_pass(import_stmts_t *st,
                       int user_id,
                       memory_db_import_row_t *row,
                       uint32_t hash,
                       const char *fold,
                       fact_match_t *m) {
   bool ok = true;
   sqlite3_reset(st->match);
   sqlite3_bind_int(st->match, 1, user_id);
   sqlite3_bind_int64(st->match, 2, (int64_t)hash);
   while (ok && m->current_id == 0 && sqlite3_step(st->match) == SQLITE_ROW) {
      const int64_t id = sqlite3_column_int64(st->match, 0);
      const bool superseded = sqlite3_column_type(st->match, 2) != SQLITE_NULL;
      const bool gloss = sqlite3_column_int(st->match, 3) != 0;
      char *stored = memory_text_fold((const char *)sqlite3_column_text(st->match, 1));
      ok = stored != NULL;
      const bool same = ok && strcmp(stored, fold) == 0;
      free(stored);
      if (same && (gloss || !superseded) && id != m->not_known) {
         m->current_id = id;
         m->matched_id = id;
         m->gloss = gloss;
      } else if (same && m->under_keeper != 0 && superseded &&
                 sqlite3_column_int64(st->match, 2) == m->under_keeper && m->under_id == 0) {
         m->under_id = id;
      } else if (same && m->keeper_id == 0) {
         m->keeper_id = sqlite3_column_int64(st->match, 2);
         m->matched_id = id;
      } else if (ok && !gloss && !superseded && m->near_id == 0 && row->fact.near_check) {
         m->near_id = id;
         ok = set_current(row, sqlite3_column_text(st->match, 1));
      }
   }
   sqlite3_reset(st->match);
   return ok;
}

/* A row at the old export's cut: the user's fact it was cut from.  The cut
 * was byte-wise, and the import's UTF-8 repair turned the bytes of a
 * character it split into '?' (at most 3), so those are left off the prefix.
 * Uses the user index: a range over the user's facts, for such rows only. */
static bool match_cut(import_stmts_t *st,
                      int user_id,
                      memory_db_import_row_t *row,
                      fact_match_t *m) {
   if (!st->prefix && sqlite3_prepare_v2(s_db.db, PREFIX_SQL, -1, &st->prefix, NULL) != SQLITE_OK) {
      return false;
   }
   const size_t len = memory_import_cut_prefix_len(row->fact.text);
   sqlite3_reset(st->prefix);
   sqlite3_bind_int(st->prefix, 1, user_id);
   sqlite3_bind_text(st->prefix, 2, row->fact.text, (int)len, SQLITE_STATIC);
   sqlite3_bind_int64(st->prefix, 3, (int64_t)len);
   sqlite3_bind_int(st->prefix, 4, MEMORY_FACT_TEXT_MAX - 1);
   if (sqlite3_step(st->prefix) == SQLITE_ROW) {
      m->matched_id = sqlite3_column_int64(st->prefix, 0);
      if (sqlite3_column_type(st->prefix, 1) == SQLITE_NULL) {
         m->current_id = m->matched_id;
      } else {
         m->keeper_id = sqlite3_column_int64(st->prefix, 1);
      }
   }
   sqlite3_reset(st->prefix);
   return true;
}

/* Match @p row against the user's facts (into @p m).  A row cut to fit is
 * matched as cut, then as it was given (a long fact a text export wrote
 * whole); a row at the old export's cut, by what it was cut from.  false when
 * out of memory or the database failed. */
static bool match_fact(import_stmts_t *st,
                       int user_id,
                       memory_db_import_row_t *row,
                       int64_t under_keeper,
                       int64_t not_known,
                       fact_match_t *m) {
   memset(m, 0, sizeof(*m));
   m->under_keeper = under_keeper;
   m->not_known = not_known;
   bool ok = match_pass(st, user_id, row, row->fact.hash, row->fact.fold, m);
   if (ok && m->current_id == 0 && m->keeper_id == 0 && row->fact.fold_full) {
      ok = match_pass(st, user_id, row, row->fact.hash_full, row->fact.fold_full, m);
   }
   if (ok && m->current_id == 0 && m->keeper_id == 0 && row->fact.old_cut) {
      ok = match_cut(st, user_id, row, m);
   }
   return ok;
}

/* A pasted line close to a current fact: one of the closest LIKE candidates at
 * the similarity threshold (*near_id, 0 for none; its text the row's current
 * value).  false when out of memory. */
static bool near_duplicate(int user_id, memory_db_import_row_t *row, int64_t *near_id) {
   memory_fact_t similar[IMPORT_SIMILAR_CANDIDATES];
   int n = 0;
   *near_id = 0;
   memory_db_internal_fact_find_similar_locked(user_id, row->fact.text, similar,
                                               IMPORT_SIMILAR_CANDIDATES, &n);
   for (int i = 0; i < n; i++) {
      if (memory_is_duplicate(row->fact.text, similar[i].fact_text, MEMORY_SIMILARITY_THRESHOLD)) {
         *near_id = similar[i].id;
         return set_current(row, (const unsigned char *)similar[i].fact_text);
      }
   }
   return true;
}

/* The keeper a history row comes in under: its local id, or 0 when it
 * didn't come in (or is a note gloss, which no history hangs from). */
static int64_t keeper_local_id(const memory_db_import_row_t *row) {
   const memory_db_import_row_t *k = row->fact.keeper;
   const bool in = k->outcome == MEMORY_IMPORT_ADDED || k->outcome == MEMORY_IMPORT_KNOWN ||
                   k->outcome == MEMORY_IMPORT_KEPT_CURRENT;
   return in && !k->fact.gloss ? k->local_id : 0;
}

/* Insert @p row (a fact this import adds): its subject and keeper are this
 * import's own rows.  false when the database refused it. */
static bool insert_fact(int user_id, memory_db_import_row_t *row, int64_t keeper) {
   const memory_provenance_t imported = { .origin = row->fact.origin, .outside = row->outside };
   const memory_db_import_row_t *subject = row->fact.subject;
   const int64_t now = (int64_t)time(NULL);
   const int64_t at = row->fact.superseded_at;
   const memory_db_fact_insert_t insert = {
      .text = row->fact.text,
      .confidence = row->confidence,
      .source = row->source,
      .created_at = row->created_at,
      .expires_at = row->fact.expires_at,
      .prov = &imported,
      .stems = row->fact.stems,
      .subject_entity_id = subject && subject->local_id > 0 ? subject->local_id : 0,
      .superseded_by = keeper > 0 ? keeper : 0,
      .superseded_kind = row->fact.superseded_kind,
      .superseded_at = at > 0 && at <= now ? at : row->created_at,
   };
   int64_t id = 0;
   if (memory_db_internal_fact_insert_locked(user_id, &insert, &id) != MEMORY_DB_SUCCESS) {
      return false;
   }
   row->local_id = id;
   return true;
}

/* A history row: known when its text is current here or already under its
 * keeper, else (unless forgotten) added under the keeper. */
static void decide_history(import_stmts_t *st,
                           int user_id,
                           const memory_db_import_opts_t *o,
                           memory_db_import_row_t *row,
                           int index) {
   const int64_t keeper = keeper_local_id(row);
   if (keeper == 0) {
      row->outcome = MEMORY_IMPORT_DETACHED;
      return;
   }
   const memory_db_import_row_t *twin = row->fact.twin;
   if (twin && !twin->fact.gloss &&
       (twin->outcome == MEMORY_IMPORT_ADDED || twin->outcome == MEMORY_IMPORT_KNOWN)) {
      /* The file's current fact with its text: stored before this row in a
       * commit (found there below), to be stored in a preview. */
      row->local_id = twin->local_id;
      row->outcome = MEMORY_IMPORT_KNOWN;
      return;
   }
   /* Its chain's head with its text is no match: the row is an earlier step of
    * that same fact (a value changed and changed back), stored under its keeper. */
   const int64_t head = memory_import_fact_root(row)->local_id;
   fact_match_t m;
   if (!match_fact(st, user_id, row, keeper, head > 0 ? head : 0, &m)) {
      row->outcome = MEMORY_IMPORT_FAILED;
      return;
   }
   if (m.current_id > 0 || m.under_id > 0) {
      row->local_id = m.current_id > 0 ? m.current_id : m.under_id;
      row->fact.gloss = m.current_id > 0 && m.gloss; /* nothing hangs from a gloss */
      row->outcome = MEMORY_IMPORT_KNOWN;
      return;
   }
   if (row->fact.n_forget_ids > 0 && !o->restore_forgotten) {
      row->outcome = MEMORY_IMPORT_FORGOTTEN;
      return;
   }
   if (!o->commit) {
      row->local_id = -((int64_t)index + 1);
      row->outcome = MEMORY_IMPORT_ADDED;
      return;
   }
   if (!insert_fact(user_id, row, keeper)) {
      row->outcome = MEMORY_IMPORT_FAILED;
      return;
   }
   row->outcome = MEMORY_IMPORT_ADDED;
   for (int i = 0; i < row->fact.n_forget_ids; i++) {
      (void)memory_db_internal_exec_locked(FORGET_DELETE_SQL, user_id, row->fact.forget_ids[i], 0);
   }
}

static void decide_fact(import_stmts_t *st,
                        int user_id,
                        const memory_db_import_opts_t *o,
                        memory_db_import_row_t *row,
                        int index) {
   const bool commit = o->commit;
   const bool restore_forgotten = o->restore_forgotten;
   fact_match_t m;
   if (!match_fact(st, user_id, row, 0, 0, &m)) {
      row->outcome = MEMORY_IMPORT_FAILED;
      return;
   }
   const int64_t current_id = m.current_id;
   const int64_t keeper_id = m.keeper_id;
   int64_t near_id = m.near_id;
   if (current_id == 0 && keeper_id > 0) {
      row->local_id = m.matched_id; /* the superseded row itself: its history hangs from it */
      row->outcome = chain_head_text(st, user_id, keeper_id, row) ? MEMORY_IMPORT_KEPT_CURRENT
                                                                  : MEMORY_IMPORT_FAILED;
      return;
   }
   if (current_id > 0) {
      row->local_id = current_id;
      row->fact.gloss = m.gloss;
      free(row->current); /* a hash-only candidate seen before the exact one */
      row->current = NULL;
      if (commit && row->fact.near_check && !m.gloss) {
         /* The user is stating it now, whichever conversation also did.  An
          * exact match only: a near one is listed, never changed. */
         (void)memory_db_internal_exec_locked(MARK_UNSOURCED_SQL, user_id, current_id, 0);
      }
      row->outcome = MEMORY_IMPORT_KNOWN;
      return;
   }
   if (near_id == 0 && row->fact.first_near && row->first->outcome == MEMORY_IMPORT_ADDED) {
      /* A near-duplicate of an earlier line of the paste that was added:
       * known, as it is in a commit once that one is stored, and in a
       * preview, which stored nothing. */
      row->fact.near = true;
      row->outcome = set_current(row, (const unsigned char *)row->first->fact.text)
                         ? MEMORY_IMPORT_KNOWN
                         : MEMORY_IMPORT_FAILED;
      return;
   }
   if (row->fact.near_check && near_id == 0 && !near_duplicate(user_id, row, &near_id)) {
      row->outcome = MEMORY_IMPORT_FAILED;
      return;
   }
   if (near_id > 0) {
      row->fact.near = true;
      row->outcome = MEMORY_IMPORT_KNOWN;
      return;
   }
   if (row->fact.n_forget_ids > 0 && !restore_forgotten) {
      row->outcome = MEMORY_IMPORT_FORGOTTEN;
      return;
   }
   if (!commit) {
      row->local_id = -((int64_t)index + 1);
      row->outcome = MEMORY_IMPORT_ADDED;
      return;
   }
   if (!insert_fact(user_id, row, 0)) {
      row->outcome = MEMORY_IMPORT_FAILED;
      return;
   }
   row->outcome = MEMORY_IMPORT_ADDED;
   for (int i = 0; i < row->fact.n_forget_ids; i++) {
      (void)memory_db_internal_exec_locked(FORGET_DELETE_SQL, user_id, row->fact.forget_ids[i], 0);
   }
}

static void decide_preference(int user_id, bool commit, memory_db_import_row_t *row) {
   const unsigned char *current = NULL;
   if (row->first && row->first->outcome == MEMORY_IMPORT_ADDED) {
      current = (const unsigned char *)row->first->pref.value; /* what the file's first one set */
   }
   sqlite3_stmt *cur = s_db.stmt_memory_pref_current;
   sqlite3_reset(cur);
   sqlite3_bind_int(cur, 1, user_id);
   sqlite3_bind_text(cur, 2, row->pref.category, -1, SQLITE_STATIC);
   if (!current && sqlite3_step(cur) == SQLITE_ROW) {
      current = sqlite3_column_text(cur, 1);
      current = current ? current : (const unsigned char *)"";
   }
   if (current) {
      const bool same = strcmp((const char *)current, row->pref.value) == 0;
      row->outcome = same                        ? MEMORY_IMPORT_KNOWN
                     : set_current(row, current) ? MEMORY_IMPORT_KEPT_CURRENT
                                                 : MEMORY_IMPORT_FAILED;
      sqlite3_reset(cur);
      return;
   }
   sqlite3_reset(cur);
   if (!commit) {
      row->outcome = MEMORY_IMPORT_ADDED;
      return;
   }
   bool conflict = false;
   const memory_db_pref_insert_t insert = {
      .category = row->pref.category,
      .value = row->pref.value,
      .confidence = row->confidence,
      .source = row->source,
      .created_at = row->created_at,
      .updated_at = row->pref.updated_at > 0 ? row->pref.updated_at : row->created_at,
      .reinforcement_count = row->pref.reinforcement_count > 0 ? row->pref.reinforcement_count : 1,
      .outside = row->outside,
   };
   const int rc = memory_db_internal_pref_insert_locked(user_id, &insert, &conflict);
   row->outcome = rc != MEMORY_DB_SUCCESS ? MEMORY_IMPORT_FAILED
                  : conflict              ? MEMORY_IMPORT_KNOWN
                                          : MEMORY_IMPORT_ADDED;
}

/* A repeat of an earlier row of the file decided by it: known when the first
 * was added, else what the first came to.  false when it must be matched
 * itself (a preference, or a first that wasn't decided). */
static bool decide_repeat(memory_db_import_row_t *row) {
   if (row->kind == MEMORY_IMPORT_ROW_PREFERENCE || !row->first ||
       row->first->outcome == MEMORY_IMPORT_PENDING) {
      return false;
   }
   if (row->kind == MEMORY_IMPORT_ROW_FACT && row->fact.first_near) {
      return false; /* matched itself first (decide_fact) */
   }
   const memory_db_import_row_t *first = row->first;
   row->repeat = true;
   row->outcome = first->outcome == MEMORY_IMPORT_ADDED ? MEMORY_IMPORT_KNOWN : first->outcome;
   row->local_id = first->local_id;
   if (row->kind == MEMORY_IMPORT_ROW_FACT) {
      row->fact.gloss = first->fact.gloss;
   } else if (row->kind == MEMORY_IMPORT_ROW_ENTITY) {
      row->entity.root_id = first->entity.root_id;
   }
   return true;
}

static void finalize_stmts(import_stmts_t *st) {
   sqlite3_finalize(st->match);
   sqlite3_finalize(st->keeper);
   sqlite3_finalize(st->prefix);
}

int memory_db_import_rows(int user_id,
                          const memory_db_import_opts_t *opts,
                          memory_db_import_row_t *rows,
                          int n) {
   if (user_id <= 0 || !opts || !rows || n < 0) {
      return MEMORY_DB_FAILURE;
   }
   const bool commit = opts->commit;
   AUTH_DB_LOCK_OR_FAIL();
   import_stmts_t st = { 0 };
   if (sqlite3_prepare_v2(s_db.db, MATCH_SQL, -1, &st.match, NULL) != SQLITE_OK ||
       sqlite3_prepare_v2(s_db.db, KEEPER_SQL, -1, &st.keeper, NULL) != SQLITE_OK ||
       (commit && sqlite3_exec(s_db.db, "BEGIN IMMEDIATE", NULL, NULL, NULL) != SQLITE_OK)) {
      OLOG_ERROR("memory_import: chunk not started: %s", sqlite3_errmsg(s_db.db));
      finalize_stmts(&st);
      AUTH_DB_UNLOCK();
      return MEMORY_DB_FAILURE;
   }

   memory_db_import_graph_t *graph = NULL;
   for (int i = 0; i < n; i++) {
      memory_db_import_row_t *row = &rows[i];
      if (row->outcome != MEMORY_IMPORT_PENDING || decide_repeat(row)) {
         continue;
      }
      const int index = opts->first_index + i;
      if (row->kind == MEMORY_IMPORT_ROW_FACT && row->fact.keeper) {
         decide_history(&st, user_id, opts, row, index);
      } else if (row->kind == MEMORY_IMPORT_ROW_FACT) {
         decide_fact(&st, user_id, opts, row, index);
      } else if (row->kind == MEMORY_IMPORT_ROW_PREFERENCE) {
         decide_preference(user_id, commit, row);
      } else {
         memory_db_import_graph_row(&graph, user_id, opts, row, index);
      }
   }
   memory_db_import_graph_free(graph);

   int rc = MEMORY_DB_SUCCESS;
   if (commit && sqlite3_exec(s_db.db, "COMMIT", NULL, NULL, NULL) != SQLITE_OK) {
      OLOG_ERROR("memory_import: chunk not committed: %s", sqlite3_errmsg(s_db.db));
      sqlite3_exec(s_db.db, "ROLLBACK", NULL, NULL, NULL);
      rc = MEMORY_DB_FAILURE;
   }
   finalize_stmts(&st);
   AUTH_DB_UNLOCK();

   if (rc != MEMORY_DB_SUCCESS) {
      /* Nothing of the chunk was written: undo what this call decided (the
       * caller's own verdicts, expired and invalid, stand). */
      for (int i = 0; i < n; i++) {
         const memory_import_outcome_t was = rows[i].outcome;
         /* Detached here (not by the plan): a history row or a contact. */
         const bool detached_here = (rows[i].kind == MEMORY_IMPORT_ROW_FACT &&
                                     rows[i].fact.keeper) ||
                                    (rows[i].kind == MEMORY_IMPORT_ROW_CONTACT &&
                                     rows[i].contact.entity);
         if (was == MEMORY_IMPORT_EXPIRED || was == MEMORY_IMPORT_INVALID ||
             was == MEMORY_IMPORT_TOO_OLD || (was == MEMORY_IMPORT_DETACHED && !detached_here)) {
            continue;
         }
         rows[i].outcome = MEMORY_IMPORT_PENDING;
         rows[i].repeat = false;
         rows[i].local_id = 0;
         if (rows[i].kind == MEMORY_IMPORT_ROW_FACT) {
            rows[i].fact.near = false;
            rows[i].fact.gloss = false;
         } else if (rows[i].kind == MEMORY_IMPORT_ROW_ENTITY) {
            rows[i].entity.root_id = 0;
            rows[i].entity.self_mapped = false;
            rows[i].entity.self_promoted = false;
         }
         free(rows[i].current);
         rows[i].current = NULL;
      }
   }
   return rc;
}

int memory_db_import_fact_links(int user_id, const int64_t (*pairs)[2], int n) {
   if (user_id <= 0 || !pairs || n <= 0) {
      return n == 0 ? MEMORY_DB_SUCCESS : MEMORY_DB_FAILURE;
   }
   AUTH_DB_LOCK_OR_FAIL();
   if (auth_db_txn_begin_locked("memory_import: fact links") != AUTH_DB_SUCCESS) {
      AUTH_DB_UNLOCK();
      return MEMORY_DB_FAILURE;
   }
   int rc = MEMORY_DB_SUCCESS;
   for (int i = 0; i < n && rc == MEMORY_DB_SUCCESS; i++) {
      if (pairs[i][0] > 0 && pairs[i][1] > 0 &&
          memory_db_internal_exec_locked(FACT_LINK_SQL, user_id, pairs[i][0], pairs[i][1]) !=
              SQLITE_DONE) {
         rc = MEMORY_DB_FAILURE;
      }
   }
   if (auth_db_txn_end_locked(rc == MEMORY_DB_SUCCESS ? AUTH_DB_SUCCESS : AUTH_DB_FAILURE,
                              "memory_import: fact links") != AUTH_DB_SUCCESS) {
      rc = MEMORY_DB_FAILURE;
   }
   AUTH_DB_UNLOCK();
   return rc == MEMORY_DB_SUCCESS ? MEMORY_DB_SUCCESS : MEMORY_DB_FAILURE;
}

/* What a memory export holds of a fact: the current facts the store treats as
 * current (its expiry guard, as the list and retrieval use: with expiry
 * switched off a fact past its expires_at is still current, and is carried
 * with it), not note glosses (their notes make them), each with its whole
 * text. */
static const char EXPORT_FACTS_SQL[] =
    "SELECT fact_text, confidence, source, created_at, COALESCE(expires_at, 0), origin, outside "
    "FROM memory_facts WHERE user_id = ?1 AND note_doc_id IS NULL AND " MEMORY_FACT_LISTED_SQL(
        "",
        "?2") " ORDER BY confidence DESC, id";

void memory_db_fact_export_free(memory_export_fact_t *facts, int count) {
   for (int i = 0; facts && i < count; i++) {
      free(facts[i].text);
   }
   free(facts);
}

int memory_db_fact_export_list(int user_id, memory_export_fact_t **out, int *count_out) {
   *out = NULL;
   *count_out = 0;
   if (user_id <= 0) {
      return MEMORY_DB_FAILURE;
   }
   memory_export_fact_t *facts = NULL;
   int n = 0;
   int cap = 0;
   bool ok = true;
   AUTH_DB_LOCK_OR_FAIL();
   sqlite3_stmt *st = NULL;
   int rc = sqlite3_prepare_v2(s_db.db, EXPORT_FACTS_SQL, -1, &st, NULL);
   if (rc == SQLITE_OK) {
      sqlite3_bind_int(st, 1, user_id);
      sqlite3_bind_int64(st, 2, memory_db_fact_expiry_cutoff());
   }
   while (ok && rc == SQLITE_OK && (rc = sqlite3_step(st)) == SQLITE_ROW) {
      if (n == cap) {
         const int grown = cap ? cap * 2 : EXPORT_FACTS_INITIAL;
         memory_export_fact_t *more = realloc(facts, (size_t)grown * sizeof(*more));
         ok = more != NULL;
         if (!ok) {
            break;
         }
         facts = more;
         cap = grown;
      }
      memory_export_fact_t *f = &facts[n];
      memset(f, 0, sizeof(*f));
      const char *text = (const char *)sqlite3_column_text(st, 0);
      f->text = strdup(text ? text : "");
      ok = f->text != NULL;
      n += ok;
      f->confidence = (float)sqlite3_column_double(st, 1);
      const char *source = (const char *)sqlite3_column_text(st, 2);
      safe_strscpy(f->source, source ? source : "");
      f->created_at = sqlite3_column_int64(st, 3);
      f->expires_at = sqlite3_column_int64(st, 4);
      f->origin = sqlite3_column_int(st, 5);
      f->outside = sqlite3_column_int(st, 6);
      rc = SQLITE_OK;
   }
   sqlite3_finalize(st);
   AUTH_DB_UNLOCK();
   if (!ok || rc != SQLITE_DONE) {
      OLOG_ERROR("memory_db: reading facts to export for user %d failed", user_id);
      memory_db_fact_export_free(facts, n);
      return MEMORY_DB_FAILURE;
   }
   *out = facts;
   *count_out = n;
   return MEMORY_DB_SUCCESS;
}

void memory_db_forgotten_texts_free(memory_forgotten_text_t *items, int count) {
   for (int i = 0; items && i < count; i++) {
      free(items[i].text);
   }
   free(items);
}

int memory_db_forgotten_texts(int user_id,
                              int64_t since,
                              memory_forgotten_text_t **out,
                              int *count_out) {
   *out = NULL;
   *count_out = 0;
   if (user_id <= 0) {
      return MEMORY_DB_FAILURE;
   }
   memory_forgotten_text_t *items = NULL;
   int n = 0;
   int cap = 0;
   bool ok = true;
   AUTH_DB_LOCK_OR_FAIL();
   sqlite3_stmt *st = NULL;
   int rc = sqlite3_prepare_v2(s_db.db,
                               "SELECT id, fact_text FROM memory_forgotten WHERE user_id = ?1 AND "
                               "created_at >= ?2",
                               -1, &st, NULL);
   if (rc == SQLITE_OK) {
      sqlite3_bind_int(st, 1, user_id);
      sqlite3_bind_int64(st, 2, since);
   }
   while (ok && rc == SQLITE_OK && (rc = sqlite3_step(st)) == SQLITE_ROW) {
      if (n == cap) {
         const int grown = cap ? cap * 2 : FORGOTTEN_TEXTS_INITIAL;
         memory_forgotten_text_t *more = realloc(items, (size_t)grown * sizeof(*more));
         ok = more != NULL;
         if (!ok) {
            break;
         }
         items = more;
         cap = grown;
      }
      const char *text = (const char *)sqlite3_column_text(st, 1);
      items[n].id = sqlite3_column_int64(st, 0);
      items[n].text = strdup(text ? text : "");
      ok = items[n].text != NULL;
      n += ok;
      rc = SQLITE_OK;
   }
   sqlite3_finalize(st);
   AUTH_DB_UNLOCK();
   if (!ok || rc != SQLITE_DONE) {
      OLOG_ERROR("memory_db: reading forgotten facts for user %d failed", user_id);
      memory_db_forgotten_texts_free(items, n);
      return MEMORY_DB_FAILURE;
   }
   *out = items;
   *count_out = n;
   return MEMORY_DB_SUCCESS;
}
