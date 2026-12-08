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
 * Deleting what memory learned from a set of conversations, in one transaction.
 */

#define AUTH_DB_INTERNAL_ALLOWED
#include <float.h>
#include <sqlite3.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "auth/auth_db.h"
#include "auth/auth_db_internal.h"
#include "dawn_error.h"
#include "logging.h"
#include "memory/memory_db.h"
#include "memory/memory_db_consolidation.h"
#include "memory/memory_db_internal.h"
#include "memory/memory_db_provenance.h"
#include "memory/memory_embeddings.h"
#include "memory/memory_embeddings_internal.h"
#include "memory/memory_forgotten.h"
#include "memory/memory_similarity.h"
#include "memory/memory_stem.h"
#include "memory/memory_types.h"
#include "utils/string_utils.h"

/* One fact going, with the stems its keyword-index entry was written with. */
typedef struct {
   int64_t id;
   bool copy; /* a single fact's forget: the top of another fact's tree in its words */
   char stems[MEMORY_FACT_STEMS_MAX];
} forget_fact_t;

/* The set of facts to forget is decided again inside the delete transaction;
 * if a fact joined it after its text was collected, collect again. */
#define FORGET_ATTEMPTS 3

/* A forget transaction's outcome beyond MEMORY_DB_SUCCESS / _FAILURE /
 * _NOT_FOUND (0-2): the set changed since it was collected, collect again. */
#define FORGET_SET_CHANGED 3

/* Run one forget statement bound as ?1 = user_id, ?2 = the conversation ids
 * (statements that don't use ?2 reference it as "?2 IS NOT NULL" so every
 * statement binds the same way).  Caller holds the lock inside the transaction.
 * Rows changed into @p changed_out.  SUCCESS or FAILURE. */
static int run_forget_sql_locked(const char *sql, int user_id, const char *ids, int *changed_out) {
   *changed_out = 0;
   sqlite3_stmt *stmt = NULL;
   if (sqlite3_prepare_v2(s_db.db, sql, -1, &stmt, NULL) != SQLITE_OK) {
      OLOG_WARNING("memory_db: prepare forget statement failed: %s", sqlite3_errmsg(s_db.db));
      return FAILURE;
   }
   sqlite3_bind_int(stmt, 1, user_id);
   sqlite3_bind_text(stmt, 2, ids, -1, SQLITE_STATIC);
   int rc = sqlite3_step(stmt);
   *changed_out = sqlite3_changes(s_db.db);
   sqlite3_finalize(stmt);
   return (rc == SQLITE_DONE) ? SUCCESS : FAILURE;
}

/* One-row integer query, bound like run_forget_sql_locked(), into @p out.
 * SUCCESS or FAILURE. */
static int query_int_locked(const char *sql, int user_id, const char *ids, int *out) {
   *out = 0;
   sqlite3_stmt *stmt = NULL;
   if (sqlite3_prepare_v2(s_db.db, sql, -1, &stmt, NULL) != SQLITE_OK) {
      OLOG_WARNING("memory_db: prepare forget query failed: %s", sqlite3_errmsg(s_db.db));
      return FAILURE;
   }
   sqlite3_bind_int(stmt, 1, user_id);
   sqlite3_bind_text(stmt, 2, ids, -1, SQLITE_STATIC);
   const bool row = sqlite3_step(stmt) == SQLITE_ROW;
   if (row) {
      *out = sqlite3_column_int(stmt, 0);
   }
   sqlite3_finalize(stmt);
   return row ? SUCCESS : FAILURE;
}

/* Collect the facts that go with their full text, then stem it outside the lock
 * (the stemmer mutex is a leaf lock) exactly as the insert did: the whole text,
 * so a contentless FTS5 delete removes the tokens it was indexed with. */
static int collect_facts(int user_id, const char *ids, forget_fact_t **out, int *n_out) {
   *out = NULL;
   *n_out = 0;
   forget_fact_t *facts = NULL;
   char **texts = NULL;
   int n = 0;
   int cap = 0;
   bool failed = false;

   AUTH_DB_LOCK_OR_RETURN(MEMORY_DB_FAILURE);
   sqlite3_stmt *stmt = NULL;
   int rc = sqlite3_prepare_v2(s_db.db,
                               "SELECT id, fact_text FROM memory_facts WHERE user_id = ?1 AND "
                               "id IN (" MEMORY_FORGET_FACT_IDS ")",
                               -1, &stmt, NULL);
   if (rc != SQLITE_OK) {
      OLOG_WARNING("memory_db: prepare forget list failed: %s", sqlite3_errmsg(s_db.db));
      AUTH_DB_UNLOCK();
      return MEMORY_DB_FAILURE;
   }
   sqlite3_bind_int(stmt, 1, user_id);
   sqlite3_bind_text(stmt, 2, ids, -1, SQLITE_STATIC);
   while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
      if (n == cap) {
         int ncap = cap ? cap * 2 : 64;
         forget_fact_t *gf = realloc(facts, (size_t)ncap * sizeof(*facts));
         if (gf) {
            facts = gf;
         }
         char **gt = gf ? realloc(texts, (size_t)ncap * sizeof(*texts)) : NULL;
         if (!gf || !gt) {
            failed = true;
            break;
         }
         texts = gt;
         cap = ncap;
      }
      const unsigned char *t = sqlite3_column_text(stmt, 1);
      texts[n] = strdup(t ? (const char *)t : "");
      if (!texts[n]) {
         failed = true;
         break;
      }
      facts[n].id = sqlite3_column_int64(stmt, 0);
      facts[n].copy = false;
      n++;
   }
   if (!failed && rc != SQLITE_DONE) {
      failed = true;
   }
   sqlite3_finalize(stmt);
   AUTH_DB_UNLOCK();

   for (int i = 0; i < n; i++) {
      if (!failed) {
         (void)memory_stem_string(texts[i], facts[i].stems, sizeof(facts[i].stems));
      }
      free(texts[i]);
   }
   free(texts);
   if (failed) {
      free(facts);
      return MEMORY_DB_FAILURE;
   }
   *out = facts;
   *n_out = n;
   return MEMORY_DB_SUCCESS;
}

#define FORGET_IN_CONVS " WHERE user_id = ?1 AND source_conversation_id IN " MEMORY_FORGET_IN_SET

/* Delete everything in one transaction.  What goes is decided again inside it
 * (forget_facts / forget_relations): a source another conversation added since
 * the facts were collected keeps its row, and a fact that joined the set since
 * makes this return FORGET_SET_CHANGED (rolled back) so the caller collects
 * again.  Caller holds the lock. */
static int forget_in_tx_locked(int user_id,
                               const char *ids,
                               const forget_fact_t *facts,
                               int n_facts,
                               memory_conv_learned_t *d,
                               memory_consolidation_touched_t *touched) {
   memset(d, 0, sizeof(*d));
   bool ok = auth_db_txn_begin_locked("memory_db: forget") == AUTH_DB_SUCCESS;
   ok = ok && sqlite3_exec(s_db.db,
                           "CREATE TEMP TABLE IF NOT EXISTS forget_collected(id INTEGER PRIMARY "
                           "KEY);"
                           "CREATE TEMP TABLE IF NOT EXISTS forget_facts(id INTEGER PRIMARY KEY);"
                           "CREATE TEMP TABLE IF NOT EXISTS forget_relations(id INTEGER "
                           "PRIMARY KEY);"
                           "CREATE TEMP TABLE IF NOT EXISTS forget_entities(id INTEGER "
                           "PRIMARY KEY);"
                           "DELETE FROM forget_collected; DELETE FROM forget_facts; "
                           "DELETE FROM forget_relations; DELETE FROM forget_entities;",
                           NULL, NULL, NULL) == SQLITE_OK;

   sqlite3_stmt *add = NULL;
   ok = ok && sqlite3_prepare_v2(s_db.db, "INSERT OR IGNORE INTO forget_collected VALUES (?)", -1,
                                 &add, NULL) == SQLITE_OK;
   for (int i = 0; ok && i < n_facts; i++) {
      sqlite3_reset(add);
      sqlite3_bind_int64(add, 1, facts[i].id);
      ok = sqlite3_step(add) == SQLITE_DONE;
   }
   sqlite3_finalize(add);

   int n = 0;
   ok = ok && run_forget_sql_locked("INSERT INTO forget_facts " MEMORY_FORGET_FACT_IDS, user_id,
                                    ids, &n) == SUCCESS;
   int joined = 0;
   ok = ok && query_int_locked("SELECT EXISTS (SELECT 1 FROM forget_facts WHERE ?2 IS "
                               "NOT NULL AND ?1 > 0 AND id NOT IN (SELECT id FROM "
                               "forget_collected))",
                               user_id, ids, &joined) == SUCCESS;
   if (ok && joined) {
      return auth_db_txn_end_locked(FORGET_SET_CHANGED, "memory_db: forget");
   }
   /* What the going facts replaced, or what stays under them: settled before
    * the deletes clear the links. */
   ok = ok && memory_db_internal_going_reset_locked() == MEMORY_DB_SUCCESS &&
        run_forget_sql_locked("INSERT INTO fact_going SELECT id FROM forget_facts WHERE ?1 > 0 "
                              "AND ?2 IS NOT NULL",
                              user_id, ids, &n) == SUCCESS &&
        memory_db_internal_settle_going_locked(user_id) == MEMORY_DB_SUCCESS;

   /* Relations are decided before their facts go (that clears their fact_id). */
   ok = ok && run_forget_sql_locked(
                  "INSERT OR IGNORE INTO forget_relations " MEMORY_FORGET_RELATION_IDS_IN(
                      "SELECT id FROM forget_facts"),
                  user_id, ids, &n) == SUCCESS;
   /* The consolidation record holds the text of what goes: its rows naming a
    * going fact, and the conversations' own batches. */
   ok = ok && memory_db_consolidation_scrub_facts_locked(user_id, "SELECT id FROM forget_facts",
                                                         touched) == MEMORY_DB_SUCCESS;
   ok = ok && memory_db_consolidation_drop_conversations_locked(user_id, ids, touched) ==
                  MEMORY_DB_SUCCESS;
   /* Entities the forgotten rows point at: removed below if nothing else does. */
   ok = ok && run_forget_sql_locked(
                  "INSERT OR IGNORE INTO forget_entities "
                  "SELECT subject_entity_id FROM memory_relations WHERE user_id = ?1 AND "
                  "?2 IS NOT NULL AND id IN (SELECT id FROM forget_relations) AND "
                  "subject_entity_id IS NOT NULL "
                  "UNION SELECT object_entity_id FROM memory_relations WHERE user_id = ?1 AND "
                  "id IN (SELECT id FROM forget_relations) AND object_entity_id IS NOT NULL "
                  "UNION SELECT subject_entity_id FROM memory_facts WHERE user_id = ?1 AND "
                  "id IN (SELECT id FROM forget_facts) AND subject_entity_id IS NOT NULL",
                  user_id, ids, &n) == SUCCESS;
   ok = ok && query_int_locked("SELECT COUNT(*) FROM memory_facts WHERE user_id = ?1 AND "
                               "?2 IS NOT NULL AND superseded_by IS NOT NULL AND id IN "
                               "(SELECT id FROM forget_facts)",
                               user_id, ids, &d->outdated) == SUCCESS;

   sqlite3_stmt *still = NULL;
   ok = ok && sqlite3_prepare_v2(s_db.db, "SELECT 1 FROM forget_facts WHERE id = ?", -1, &still,
                                 NULL) == SQLITE_OK;
   int deleted_facts = 0;
   for (int i = 0; ok && i < n_facts; i++) {
      sqlite3_reset(still);
      sqlite3_bind_int64(still, 1, facts[i].id);
      if (sqlite3_step(still) != SQLITE_ROW) {
         continue; /* another conversation taught it meanwhile */
      }
      /* A stale keyword-index entry would let the forgotten words match a later
       * fact that reuses the id, so a failed delete fails the forget. */
      if (memory_db_internal_fts5_delete_fact_locked(facts[i].id, facts[i].stems) != 0 &&
          s_db.stmt_memory_facts_fts_delete) {
         ok = false;
         break;
      }
      sqlite3_stmt *del = s_db.stmt_memory_fact_delete;
      sqlite3_reset(del);
      sqlite3_bind_int64(del, 1, facts[i].id);
      sqlite3_bind_int(del, 2, user_id);
      ok = sqlite3_step(del) == SQLITE_DONE;
      deleted_facts += ok ? sqlite3_changes(s_db.db) : 0;
      sqlite3_reset(del);
   }
   sqlite3_finalize(still);
   d->facts = deleted_facts - d->outdated;

#define FORGET_STEP(sql, field)                                            \
   do {                                                                    \
      if (ok && run_forget_sql_locked(sql, user_id, ids, &n) == SUCCESS) { \
         (field) += n;                                                     \
      } else {                                                             \
         ok = false;                                                       \
      }                                                                    \
   } while (0)
   int ignored = 0;
   FORGET_STEP("DELETE FROM memory_summaries" FORGET_IN_CONVS, d->summaries);
   FORGET_STEP("DELETE FROM memory_relations WHERE user_id = ?1 AND ?2 IS NOT NULL AND id IN "
               "(SELECT id FROM forget_relations)",
               d->relations);
   /* After the going relations (one still open would block a reopen), before
    * the entity sweep (a fact back keeps its entities). */
   ok = ok && memory_db_internal_restore_settled_locked(user_id, NULL, 0, &d->restored) ==
                  MEMORY_DB_SUCCESS;
   FORGET_STEP("DELETE FROM memory_preferences WHERE id IN (SELECT p.id FROM "
               "memory_preferences p WHERE " MEMORY_FORGET_PREF_WHERE ")",
               d->preferences);
   /* Rows that stay (other conversations taught them too) lose these sources
    * and point at a remaining one. */
   FORGET_STEP("DELETE FROM memory_fact_sources WHERE conversation_id IN " MEMORY_FORGET_IN_SET
               " AND EXISTS (SELECT 1 FROM memory_facts f WHERE f.id = fact_id AND "
               "f.user_id = ?1)",
               ignored);
   FORGET_STEP("DELETE FROM memory_relation_sources WHERE conversation_id IN " MEMORY_FORGET_IN_SET
               " AND EXISTS (SELECT 1 FROM memory_relations r WHERE r.id = relation_id AND "
               "r.user_id = ?1)",
               ignored);
   FORGET_STEP(
       "DELETE FROM memory_preference_sources WHERE conversation_id IN " MEMORY_FORGET_IN_SET
       " AND EXISTS (SELECT 1 FROM memory_preferences p WHERE p.id = preference_id AND "
       "p.user_id = ?1)",
       ignored);
   FORGET_STEP("UPDATE memory_facts SET source_conversation_id = (SELECT MAX(x.conversation_id) "
               "FROM memory_fact_sources x WHERE x.fact_id = memory_facts.id), "
               "source_msg_id_start = NULL, source_msg_id_end = NULL" FORGET_IN_CONVS,
               ignored);
   FORGET_STEP(
       "UPDATE memory_relations SET source_conversation_id = (SELECT "
       "MAX(x.conversation_id) FROM memory_relation_sources x WHERE x.relation_id = "
       "memory_relations.id), source_msg_id_start = NULL, source_msg_id_end = NULL" FORGET_IN_CONVS,
       ignored);
   FORGET_STEP("UPDATE memory_preferences SET source_conversation_id = (SELECT "
               "MAX(x.conversation_id) FROM memory_preference_sources x WHERE "
               "x.preference_id = memory_preferences.id), source_msg_id_start = NULL, "
               "source_msg_id_end = NULL" FORGET_IN_CONVS,
               ignored);
   FORGET_STEP("DELETE FROM memory_entities WHERE user_id = ?1 AND ?2 IS NOT NULL AND "
               "id IN (SELECT id FROM forget_entities) AND " MEMORY_ENTITY_UNREFERENCED,
               d->entities);
   ok = ok && memory_db_consolidation_scrub_entities_locked(user_id, touched) == MEMORY_DB_SUCCESS;
   /* Forgetting means what was learned so far: the conversations count as
    * extracted, so memory recovery (or a reextract) doesn't learn them again
    * (what is said in them from now on is extracted as usual). */
   FORGET_STEP("UPDATE conversations SET " CONV_MARK_EXTRACTED_SET_SQL
               " WHERE user_id = ?1 AND id IN " MEMORY_FORGET_IN_SET,
               ignored);
#undef FORGET_STEP
   (void)sqlite3_exec(s_db.db,
                      "DELETE FROM forget_collected; DELETE FROM forget_facts; "
                      "DELETE FROM forget_relations; DELETE FROM forget_entities; "
                      "DELETE FROM fact_going;",
                      NULL, NULL, NULL);
   if (!ok) {
      OLOG_ERROR("memory_db: forget for user %d failed: %s", user_id, sqlite3_errmsg(s_db.db));
   }
   if (auth_db_txn_end_locked(ok ? AUTH_DB_SUCCESS : AUTH_DB_FAILURE, "memory_db: forget") !=
       AUTH_DB_SUCCESS) {
      return MEMORY_DB_FAILURE;
   }
   return MEMORY_DB_SUCCESS;
}

int memory_db_conversations_forget(int user_id,
                                   const int64_t *conv_ids,
                                   int n_conv,
                                   memory_conv_learned_t *deleted_out) {
   if (deleted_out) {
      memset(deleted_out, 0, sizeof(*deleted_out));
   }
   char ids[AUTH_DB_IDS_JSON_SIZE(CONV_CHAIN_MAX)];
   if (user_id <= 0 || !conv_ids || n_conv <= 0 || n_conv > CONV_CHAIN_MAX ||
       !auth_db_internal_ids_json_into(conv_ids, n_conv, ids, sizeof(ids))) {
      return MEMORY_DB_FAILURE;
   }

   memory_conv_learned_t d;
   memory_consolidation_touched_t touched = { .n = 0 };
   int rc = FORGET_SET_CHANGED;
   for (int attempt = 0; attempt < FORGET_ATTEMPTS && rc == FORGET_SET_CHANGED; attempt++) {
      forget_fact_t *facts = NULL;
      int n_facts = 0;
      if (collect_facts(user_id, ids, &facts, &n_facts) != MEMORY_DB_SUCCESS) {
         return MEMORY_DB_FAILURE;
      }
      touched.n = 0;
      AUTH_DB_LOCK_OR_RETURN((free(facts), MEMORY_DB_FAILURE));
      rc = forget_in_tx_locked(user_id, ids, facts, n_facts, &d, &touched);
      AUTH_DB_UNLOCK();
      free(facts);
   }
   if (rc != MEMORY_DB_SUCCESS) {
      if (rc == FORGET_SET_CHANGED) {
         OLOG_WARNING("memory_db: forget for user %d gave up: memory kept changing", user_id);
      }
      return MEMORY_DB_FAILURE;
   }
   if (d.entities > 0) {
      memory_embeddings_invalidate_entity_cache_for_user(user_id);
   }
   if (d.facts + d.outdated + d.restored > 0) {
      memory_embeddings_invalidate_cache_for_user(user_id); /* another user's copy stays */
   }
   memory_consolidation_touched_notify(user_id, &touched, MEMORY_CONSOLIDATION_FORGOTTEN);
   if (deleted_out) {
      *deleted_out = d;
   }
   return MEMORY_DB_SUCCESS;
}

#undef FORGET_IN_CONVS

/* =============================================================================
 * One fact
 * ============================================================================= */

/* Facts one forget takes at most (the fact, the facts in its words, and what
 * was merged into each). */
#define FORGET_TREE_MAX 512

/* The close facts a forget weighs and reports: what one band scan returns. */
#define FORGET_NEAR_POOL MEMORY_BAND_NEIGHBORS_MAX
_Static_assert(MEMORY_FORGET_NEAR_MAX == FORGET_NEAR_POOL,
               "a forget reports at most what one band scan returns");

/* A close fact a forget may report, with its best cosine to the facts going. */
typedef struct {
   int64_t id;
   float score;
} forget_near_t;

/* @p fact_id and the facts merged into it, at any depth, deepest first and
 * @p fact_id last (a merge cycle can't put it earlier), into @p ids, how many
 * into *n_out (0: no such fact).  MEMORY_DB_FAILURE on error or when it holds
 * more than @p max.  Caller holds the lock. */
static int forget_tree_locked(int user_id, int64_t fact_id, int64_t *ids, int max, int *n_out) {
   *n_out = 0;
   sqlite3_stmt *st = NULL;
   int n = 0;
   int rc = SQLITE_ERROR;
   if (sqlite3_prepare_v2(s_db.db,
                          "WITH RECURSIVE tree(id, depth) AS ("
                          "  SELECT id, 0 FROM memory_facts WHERE id = ?2 AND user_id = ?1 "
                          "  UNION "
                          "  SELECT f.id, t.depth + 1 FROM memory_facts f JOIN tree t ON "
                          "  f.superseded_by = t.id WHERE +f.user_id = ?1 AND "
                          "  f.superseded_kind = " MEMORY_MERGED_SQL " AND t.depth < ?3) "
                          "SELECT id FROM tree GROUP BY id ORDER BY id = ?2, MAX(depth) DESC, id "
                          "LIMIT ?3",
                          -1, &st, NULL) == SQLITE_OK) {
      sqlite3_bind_int(st, 1, user_id);
      sqlite3_bind_int64(st, 2, fact_id);
      sqlite3_bind_int(st, 3, max + 1);
      while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
         if (n == max) {
            rc = SQLITE_FULL; /* more than a forget takes at once */
            break;
         }
         ids[n++] = sqlite3_column_int64(st, 0);
      }
   }
   sqlite3_finalize(st);
   if (rc != SQLITE_DONE) {
      return MEMORY_DB_FAILURE;
   }
   *n_out = n;
   return MEMORY_DB_SUCCESS;
}

/* Append @p id to @p ids unless there; false past FORGET_TREE_MAX. */
static bool id_add(int64_t *ids, int *n, int64_t id) {
   if (memory_ids_have(ids, *n, id)) {
      return true;
   }
   if (*n == FORGET_TREE_MAX) {
      return false;
   }
   ids[(*n)++] = id;
   return true;
}

/* The user's facts in the words of fact @p id (memory_text_fold, the
 * comparison memory_forgotten_names makes), current or not, into @p roots
 * (*n_roots), unless those words are among @p folds (*n_folds of them, owned;
 * looked up already, their facts in hand); otherwise they join @p folds.
 * @p text_st reads a fact's text, @p same_st the facts that
 * may share its words.  A note's gloss points at the note; it isn't a
 * statement of the user's.  Caller holds the lock.  MEMORY_DB_FAILURE on
 * error or past FORGET_TREE_MAX. */
static int same_words_locked(sqlite3_stmt *text_st,
                             sqlite3_stmt *same_st,
                             int user_id,
                             int64_t id,
                             char **folds,
                             int *n_folds,
                             int64_t *roots,
                             int *n_roots) {
   *n_roots = 0;
   sqlite3_reset(text_st);
   sqlite3_bind_int(text_st, 1, user_id);
   sqlite3_bind_int64(text_st, 2, id);
   int rc = sqlite3_step(text_st);
   if (rc != SQLITE_ROW) {
      return rc == SQLITE_DONE ? MEMORY_DB_SUCCESS : MEMORY_DB_FAILURE;
   }
   const char *text = (const char *)sqlite3_column_text(text_st, 0);
   char *fold = memory_text_fold(text ? text : "");
   if (!fold) {
      return MEMORY_DB_FAILURE;
   }
   for (int i = 0; i < *n_folds; i++) {
      if (strcmp(folds[i], fold) == 0) {
         free(fold);
         return MEMORY_DB_SUCCESS;
      }
   }
   /* The hash folds more than the words compared (stopwords, order), so it
    * only narrows the rows read; a row stored before the column has 0. */
   const uint32_t hash = memory_normalize_and_hash(text ? text : "");
   folds[(*n_folds)++] = fold;
   sqlite3_reset(same_st);
   sqlite3_bind_int(same_st, 1, user_id);
   sqlite3_bind_int64(same_st, 2, (int64_t)hash);
   bool ok = true;
   while (ok && (rc = sqlite3_step(same_st)) == SQLITE_ROW) {
      const int64_t other = sqlite3_column_int64(same_st, 0);
      const char *t = (const char *)sqlite3_column_text(same_st, 1);
      char *f = memory_text_fold(t ? t : "");
      ok = f != NULL;
      if (ok && strcmp(f, fold) == 0) {
         ok = id_add(roots, n_roots, other);
      }
      free(f);
   }
   return ok && rc == SQLITE_DONE ? MEMORY_DB_SUCCESS : MEMORY_DB_FAILURE;
}

/* What a forget of @p fact_id takes, into @p ids (how many into *n_out; 0: no
 * such fact): the fact's merge tree, then for every fact taken, each other
 * fact in its words, current or not (an older value or a duplicate still says
 * it, and comes back when what it sits under is forgotten), with what was
 * merged into it, until nothing new is found.  So a fact in the words of a
 * rewording merged into a copy goes too, and the set is the same in whatever
 * order its facts are reached.  Each tree deepest first, its top last, no id
 * twice.  @p copy marks a fact taken for its words that sits under none that
 * goes; the others outside the fact's own tree are merged duplicates of one
 * that goes.  Each wording is looked up once.  Caller holds the lock.  MEMORY_DB_FAILURE on
 * error or past FORGET_TREE_MAX. */
static int going_set_locked(int user_id, int64_t fact_id, int64_t *ids, bool *copy, int *n_out) {
   *n_out = 0;
   int n = 0;
   if (forget_tree_locked(user_id, fact_id, ids, FORGET_TREE_MAX, &n) != MEMORY_DB_SUCCESS) {
      return MEMORY_DB_FAILURE;
   }
   if (n == 0) {
      return MEMORY_DB_SUCCESS;
   }
   int64_t *roots = malloc(2 * FORGET_TREE_MAX * sizeof(*roots));
   char **folds = calloc(FORGET_TREE_MAX, sizeof(*folds));
   sqlite3_stmt *text_st = NULL;
   sqlite3_stmt *same_st = NULL;
   bool ok = roots && folds &&
             sqlite3_prepare_v2(s_db.db,
                                "SELECT fact_text FROM memory_facts WHERE id = ?2 AND user_id = ?1",
                                -1, &text_st, NULL) == SQLITE_OK &&
             sqlite3_prepare_v2(s_db.db,
                                "SELECT id, fact_text FROM memory_facts WHERE user_id = ?1 AND "
                                "normalized_hash IN (?2, 0) AND note_doc_id IS NULL",
                                -1, &same_st, NULL) == SQLITE_OK;
   int64_t *tree = roots ? roots + FORGET_TREE_MAX : NULL;
   int n_folds = 0;
   memset(copy, 0, (size_t)n * sizeof(*copy));
   for (int w = 0; ok && w < n; w++) {
      int n_roots = 0;
      ok = same_words_locked(text_st, same_st, user_id, ids[w], folds, &n_folds, roots, &n_roots) ==
           MEMORY_DB_SUCCESS;
      for (int r = 0; ok && r < n_roots; r++) {
         if (memory_ids_have(ids, n, roots[r])) {
            continue; /* taken already, with what was merged into it */
         }
         int m = 0;
         ok = forget_tree_locked(user_id, roots[r], tree, FORGET_TREE_MAX, &m) == MEMORY_DB_SUCCESS;
         for (int k = 0; ok && k < m; k++) {
            int at = 0;
            while (at < n && ids[at] != tree[k]) {
               at++;
            }
            if (at < n) {
               copy[at] = false; /* taken for its words, but it sits under one that goes */
               continue;
            }
            ok = n < FORGET_TREE_MAX;
            if (ok) {
               ids[n] = tree[k];
               copy[n++] = tree[k] == roots[r];
            }
         }
      }
   }
   sqlite3_finalize(text_st);
   sqlite3_finalize(same_st);
   for (int i = 0; i < n_folds; i++) {
      free(folds[i]);
   }
   free(folds);
   free(roots);
   if (!ok) {
      return MEMORY_DB_FAILURE;
   }
   *n_out = n;
   return MEMORY_DB_SUCCESS;
}

/* @p id with @p score into @p near (nearest first, at most FORGET_NEAR_POOL),
 * keeping each fact's best score; *dropped counts those that didn't fit. */
static void near_add(forget_near_t *near, int *n, int64_t id, float score, int *dropped) {
   for (int i = 0; i < *n; i++) {
      if (near[i].id == id) {
         if (score <= near[i].score) {
            return;
         }
         memmove(&near[i], &near[i + 1], (size_t)(*n - i - 1) * sizeof(*near));
         (*n)--;
         break;
      }
   }
   if (*n == FORGET_NEAR_POOL) {
      (*dropped)++;
      if (score <= near[*n - 1].score) {
         return;
      }
      (*n)--; /* the weakest makes room */
   }
   int pos = *n;
   while (pos > 0 && near[pos - 1].score < score) {
      near[pos] = near[pos - 1];
      pos--;
   }
   near[pos].id = id;
   near[pos].score = score;
   (*n)++;
}

/* The embeddings of the facts a forget weighs neighbors for: vecs[i]
 * (dims[i] floats) for the i-th of them, NULL for one it doesn't weigh or
 * stored without one. */
typedef struct {
   float **vecs;
   int *dims;
   int n;
} forget_vectors_t;

static void forget_vectors_free(forget_vectors_t *v) {
   for (int i = 0; v->vecs && i < v->n; i++) {
      free(v->vecs[i]);
   }
   free(v->vecs);
   free(v->dims);
   memset(v, 0, sizeof(*v));
}

/* The stored embeddings of the first @p n of @p ids, into @p v (none for a
 * fact stored without one), read under the lock.  false on a database error or out of memory
 * (nothing held then). */
static bool forget_vectors_read(int user_id, const int64_t *ids, int n, forget_vectors_t *v) {
   memset(v, 0, sizeof(*v));
   v->vecs = calloc((size_t)n, sizeof(*v->vecs));
   v->dims = calloc((size_t)n, sizeof(*v->dims));
   v->n = n;
   if (!v->vecs || !v->dims) {
      forget_vectors_free(v);
      return false;
   }
   AUTH_DB_LOCK_OR_RETURN((forget_vectors_free(v), false));
   sqlite3_stmt *st = NULL;
   bool ok = sqlite3_prepare_v2(s_db.db,
                                "SELECT embedding FROM memory_facts WHERE id = ?2 AND user_id = ?1",
                                -1, &st, NULL) == SQLITE_OK;
   for (int i = 0; ok && i < n; i++) {
      sqlite3_reset(st);
      sqlite3_bind_int(st, 1, user_id);
      sqlite3_bind_int64(st, 2, ids[i]);
      if (sqlite3_step(st) != SQLITE_ROW) {
         continue;
      }
      const void *blob = sqlite3_column_blob(st, 0);
      const int bytes = sqlite3_column_bytes(st, 0);
      if (!blob || bytes <= 0 || bytes % (int)sizeof(float) != 0 ||
          bytes / (int)sizeof(float) > MAX_EMBEDDING_DIMS) {
         continue; /* stored without one (or not one this build reads) */
      }
      v->vecs[i] = malloc((size_t)bytes);
      ok = v->vecs[i] != NULL;
      if (ok) {
         memcpy(v->vecs[i], blob, (size_t)bytes);
         v->dims[i] = bytes / (int)sizeof(float);
      }
   }
   sqlite3_finalize(st);
   AUTH_DB_UNLOCK();
   if (!ok) {
      forget_vectors_free(v);
   }
   return ok;
}

/* Whether an earlier fact of @p v carries fact @p i's embedding: its scan
 * would find the same neighbors. */
static bool vector_seen(const forget_vectors_t *v, int i) {
   for (int e = 0; e < i; e++) {
      if (v->vecs[e] && v->dims[e] == v->dims[i] &&
          memcmp(v->vecs[e], v->vecs[i], (size_t)v->dims[i] * sizeof(float)) == 0) {
         return true;
      }
   }
   return false;
}

/* The close facts for a forget that takes the first @p n of @p ids: the
 * current facts at MEMORY_FORGOTTEN_CANDIDATE cosine or closer to one of
 * them (facts in the same words carry the same embedding, and one embedding
 * is weighed once), nearest first, into @p near (*n_near), and
 * in *more about how many more the band held past those.  The facts in
 * @p skip (ascending: what goes, and what the caller forgets itself) and
 * notes' glosses are left out before a scan's window fills, so they never
 * crowd out a fact the user could judge.  The scans run with no lock held
 * (the cache takes its own, then the database's).  Best effort: without
 * embeddings, from facts stored without one, or on a failure, fewer or none,
 * and the forget goes ahead. */
static void forget_near_scan(int user_id,
                             const int64_t *ids,
                             int n,
                             const int64_t *skip,
                             int n_skip,
                             forget_near_t *near,
                             int *n_near,
                             int *more) {
   *n_near = 0;
   *more = 0;
   forget_vectors_t v;
   if (!memory_embeddings_available() || !forget_vectors_read(user_id, ids, n, &v)) {
      return;
   }
   int dropped = 0;
   int past = 0;
   for (int i = 0; i < v.n; i++) {
      if (!v.vecs[i] || vector_seen(&v, i)) {
         continue;
      }
      int64_t found[FORGET_NEAR_POOL];
      float scores[FORGET_NEAR_POOL];
      int k = 0;
      int in_band = 0;
      if (memory_embeddings_band_neighbors(user_id, v.vecs[i], v.dims[i],
                                           MEMORY_FORGOTTEN_CANDIDATE, FLT_MAX, skip, n_skip, found,
                                           scores, FORGET_NEAR_POOL, &k,
                                           &in_band) != MEMORY_DB_SUCCESS) {
         OLOG_WARNING("memory_db: forget of fact %lld for user %d: embedding scan failed; no "
                      "close facts reported",
                      (long long)ids[0], user_id);
         break;
      }
      for (int j = 0; j < k; j++) {
         near_add(near, n_near, found[j], scores[j], &dropped);
      }
      /* Each wording finds much the same neighbors: the most any one leaves
       * out stands for what the band holds past the window. */
      if (in_band - k > past) {
         past = in_band - k;
      }
   }
   *more = dropped + past;
   forget_vectors_free(&v);
}

/* What goes, with each fact's keyword-index stems, stemmed outside the lock
 * (the stemmer mutex is a leaf).  MEMORY_DB_FAILURE when the set is too big. */
static int forget_collect(int user_id,
                          int64_t fact_id,
                          int64_t *ids,
                          bool *copy,
                          forget_fact_t **facts_out,
                          int *n_out) {
   *facts_out = NULL;
   *n_out = 0;
   AUTH_DB_LOCK_OR_RETURN(MEMORY_DB_FAILURE);
   int n = 0;
   const int rc = going_set_locked(user_id, fact_id, ids, copy, &n);
   AUTH_DB_UNLOCK();
   if (rc != MEMORY_DB_SUCCESS || n == 0) {
      return rc;
   }
   forget_fact_t *facts = calloc((size_t)n, sizeof(*facts));
   if (!facts) {
      return MEMORY_DB_FAILURE;
   }
   for (int i = 0; i < n; i++) {
      facts[i].id = ids[i];
      facts[i].copy = copy[i];
      free(memory_db_internal_fact_stems(ids[i], user_id, facts[i].stems, sizeof(facts[i].stems)));
   }
   *facts_out = facts;
   *n_out = n;
   return MEMORY_DB_SUCCESS;
}

/* A record of each fact going (memory_forgotten), so a later extraction of a
 * conversation said before the forget doesn't learn it again: the latest
 * message so far marks the forget.  Caller holds the lock, in the transaction. */
static int record_forgotten_locked(int user_id, const forget_fact_t *facts, int n) {
   sqlite3_stmt *rec = NULL;
   bool ok = sqlite3_prepare_v2(s_db.db,
                                "INSERT INTO memory_forgotten (user_id, fact_text, "
                                "forget_msg_id, created_at) SELECT user_id, fact_text, (SELECT "
                                "COALESCE(MAX(id), 0) FROM messages WHERE kind IS NULL), "
                                "CAST(strftime('%s', 'now') AS INTEGER) FROM memory_facts WHERE id "
                                "= ?2 AND user_id = ?1",
                                -1, &rec, NULL) == SQLITE_OK;
   for (int i = 0; ok && i < n; i++) {
      sqlite3_reset(rec);
      sqlite3_bind_int(rec, 1, user_id);
      sqlite3_bind_int64(rec, 2, facts[i].id);
      ok = sqlite3_step(rec) == SQLITE_DONE;
   }
   sqlite3_finalize(rec);
   if (!ok) {
      OLOG_ERROR("memory_db: recording a forgotten fact for user %d failed: %s", user_id,
                 sqlite3_errmsg(s_db.db));
   }
   return ok ? MEMORY_DB_SUCCESS : MEMORY_DB_FAILURE;
}

/* What the forget takes (@p facts, as collect saw it), what it reports
 * (@p near, nearest first; near_more past it), and the facts the caller
 * forgets itself (@p named: counted as neither copy nor duplicate). */
typedef struct {
   const forget_fact_t *facts;
   int n;
   const forget_near_t *near;
   int n_near;
   int near_more;
   const int64_t *named;
   int n_named;
} forget_plan_t;

/* The close facts still current after the deletes and not a note's gloss,
 * nearest first, into @p out.  Caller holds the lock.  MEMORY_DB_FAILURE on a
 * database error. */
static int report_near_locked(int user_id, const forget_plan_t *p, memory_forget_result_t *out) {
   for (int i = 0; i < p->n_near; i++) {
      const int rc = memory_db_internal_exec_locked(
          "SELECT 1 FROM memory_facts WHERE id = ?2 AND user_id = ?1 AND superseded_by IS NULL "
          "AND note_doc_id IS NULL",
          user_id, p->near[i].id, 0);
      if (rc == SQLITE_ROW) {
         out->near_ids[out->near] = p->near[i].id;
         out->near_scores[out->near++] = p->near[i].score;
      } else if (rc != SQLITE_DONE) {
         return MEMORY_DB_FAILURE;
      }
   }
   out->near_more = p->near_more;
   return MEMORY_DB_SUCCESS;
}

/* The forget itself, in one transaction: what goes again (FORGET_SET_CHANGED
 * when it changed since it was stemmed), settle, the deletes, then bring back
 * what is current again.  Caller holds the lock. */
static int forget_fact_tx_locked(int user_id,
                                 int64_t fact_id,
                                 const forget_plan_t *p,
                                 int64_t *ids,
                                 bool *copy,
                                 memory_forget_result_t *out,
                                 int *entities_gone,
                                 memory_consolidation_touched_t *touched) {
   if (auth_db_txn_begin_locked("memory_db: forget fact") != AUTH_DB_SUCCESS) {
      return MEMORY_DB_FAILURE;
   }
   int now = 0;
   bool same = going_set_locked(user_id, fact_id, ids, copy, &now) == MEMORY_DB_SUCCESS &&
               now == p->n;
   for (int i = 0; same && i < p->n; i++) {
      same = ids[i] == p->facts[i].id;
   }
   if (!same) {
      return auth_db_txn_end_locked(FORGET_SET_CHANGED, "memory_db: forget fact");
   }
   const forget_fact_t *facts = p->facts;
   const int n = p->n;
   /* Recorded before the deletes take the facts' sources with them. */
   bool ok = record_forgotten_locked(user_id, facts, n) == MEMORY_DB_SUCCESS;
   ok = ok && memory_db_internal_going_reset_locked() == MEMORY_DB_SUCCESS;
   for (int i = 0; ok && i < n; i++) {
      ok = memory_db_internal_exec_locked("INSERT INTO fact_going VALUES (?2)", user_id,
                                          facts[i].id, 0) == SQLITE_DONE;
   }
   /* The consolidation record's rows that name what goes, and the candidates
    * its teaching batches set aside, while its sources are still there. */
   ok = ok && memory_db_consolidation_scrub_facts_locked(user_id, "SELECT id FROM fact_going",
                                                         touched) == MEMORY_DB_SUCCESS;
   ok = ok && memory_db_internal_settle_going_locked(user_id) == MEMORY_DB_SUCCESS;
   /* Each tree deepest first, its top last: a merged fact is never left
    * pointing at a deleted one.  The user is taking back what these facts
    * said, so their relations go even where another conversation taught them
    * too: left with no fact, an edge keeps saying it. */
   for (int i = 0; ok && i < n; i++) {
      int gone = 0;
      bool deleted = false;
      ok = memory_db_internal_fact_delete_locked(user_id, facts[i].id, facts[i].stems, true, &gone,
                                                 &deleted) == MEMORY_DB_SUCCESS;
      *entities_gone += gone;
      if (!ok || !deleted || !out || facts[i].id == fact_id ||
          memory_ids_have(p->named, p->n_named, facts[i].id)) {
         continue;
      }
      if (facts[i].copy) {
         if (out->copies < MEMORY_FORGET_COPY_IDS_MAX) {
            out->copy_ids[out->copies] = facts[i].id;
         }
         out->copies++;
      } else {
         out->merged++;
      }
   }
   int restored = 0;
   ok = ok && memory_db_internal_restore_settled_locked(user_id, out ? out->restored_ids : NULL,
                                                        out ? MEMORY_FORGET_RESTORED_MAX : 0,
                                                        &restored) == MEMORY_DB_SUCCESS;
   if (out) {
      out->restored = restored;
   }
   ok = ok && memory_db_consolidation_scrub_entities_locked(user_id, touched) == MEMORY_DB_SUCCESS;
   ok = ok && (!out || report_near_locked(user_id, p, out) == MEMORY_DB_SUCCESS);
   (void)sqlite3_exec(s_db.db, "DELETE FROM fact_going;", NULL, NULL, NULL);
   return auth_db_txn_end_locked(ok ? AUTH_DB_SUCCESS : AUTH_DB_FAILURE,
                                 "memory_db: forget fact") == AUTH_DB_SUCCESS
              ? MEMORY_DB_SUCCESS
              : MEMORY_DB_FAILURE;
}

static int id_cmp(const void *a, const void *b) {
   const int64_t x = *(const int64_t *)a;
   const int64_t y = *(const int64_t *)b;
   return (x > y) - (x < y);
}

int memory_db_fact_forget_named(int64_t fact_id,
                                const int64_t *named,
                                int n_named,
                                int user_id,
                                memory_forget_result_t *out) {
   if (out) {
      memset(out, 0, sizeof(*out));
   }
   if (!named) {
      n_named = 0;
   }
   if (user_id <= 0 || fact_id <= 0 || n_named < 0) {
      return MEMORY_DB_FAILURE;
   }
   int64_t *ids = malloc(FORGET_TREE_MAX * sizeof(*ids));
   bool *copy = malloc(FORGET_TREE_MAX * sizeof(*copy));
   int64_t *skip = malloc(((size_t)FORGET_TREE_MAX + (size_t)n_named) * sizeof(*skip));
   if (!ids || !copy || !skip) {
      free(ids);
      free(copy);
      free(skip);
      return MEMORY_DB_FAILURE;
   }
   forget_near_t near[FORGET_NEAR_POOL];
   forget_plan_t p = { .near = near, .named = named, .n_named = n_named };
   int rc = FORGET_SET_CHANGED;
   int entities_gone = 0;
   memory_consolidation_touched_t touched = { .n = 0 };
   for (int attempt = 0; attempt < FORGET_ATTEMPTS && rc == FORGET_SET_CHANGED; attempt++) {
      forget_fact_t *facts = NULL;
      if (forget_collect(user_id, fact_id, ids, copy, &facts, &p.n) != MEMORY_DB_SUCCESS) {
         OLOG_WARNING("memory_db: forget of fact %lld for user %d: what goes with it is "
                      "unreadable or over %d facts; fact kept",
                      (long long)fact_id, user_id, FORGET_TREE_MAX);
         rc = MEMORY_DB_FAILURE;
         break;
      }
      if (p.n == 0) {
         rc = MEMORY_DB_NOT_FOUND;
         break;
      }
      /* The close facts, weighed against the set just collected: the
       * transaction goes ahead only on that same set (otherwise this runs
       * again), and reports only those still current after it. */
      memcpy(skip, ids, (size_t)p.n * sizeof(*skip));
      if (n_named > 0) {
         memcpy(skip + p.n, named, (size_t)n_named * sizeof(*skip));
      }
      qsort(skip, (size_t)p.n + (size_t)n_named, sizeof(*skip), id_cmp);
      forget_near_scan(user_id, ids, p.n, skip, p.n + n_named, near, &p.n_near, &p.near_more);
      p.facts = facts;
      if (out) {
         memset(out, 0, sizeof(*out));
      }
      entities_gone = 0;
      touched.n = 0;
      AUTH_DB_LOCK_OR_RETURN((free(facts), free(ids), free(copy), free(skip), MEMORY_DB_FAILURE));
      rc = forget_fact_tx_locked(user_id, fact_id, &p, ids, copy, out, &entities_gone, &touched);
      AUTH_DB_UNLOCK();
      free(facts);
   }
   free(ids);
   free(copy);
   free(skip);
   if (rc == FORGET_SET_CHANGED) {
      OLOG_WARNING("memory_db: forget of fact %lld for user %d gave up: memory kept changing",
                   (long long)fact_id, user_id);
      rc = MEMORY_DB_FAILURE;
   }
   if (rc == MEMORY_DB_SUCCESS) {
      if (entities_gone > 0) {
         memory_embeddings_invalidate_entity_cache_for_user(user_id);
      }
      memory_embeddings_invalidate_cache_for_user(user_id);
      /* Off the lock: the batches whose record changed, to their tabs. */
      memory_consolidation_touched_notify(user_id, &touched, MEMORY_CONSOLIDATION_FORGOTTEN);
   } else if (out) {
      memset(out, 0, sizeof(*out));
   }
   return rc;
}

int memory_db_fact_forget(int64_t fact_id, int user_id, memory_forget_result_t *out) {
   return memory_db_fact_forget_named(fact_id, NULL, 0, user_id, out);
}

/* What forgetting @p ids together takes, into @p all (each once; *n_out of
 * them), @p copy marking a copy as going_set_locked does: the going sets of
 * each, joined (one merged under a fact another id takes is a duplicate).
 * Caller holds the lock.  MEMORY_DB_FAILURE on error or past FORGET_TREE_MAX. */
static int going_union_locked(int user_id,
                              const int64_t *ids,
                              int n_ids,
                              int64_t *all,
                              bool *copy,
                              int *n_out) {
   *n_out = 0;
   int64_t *one = malloc(FORGET_TREE_MAX * sizeof(*one));
   bool *one_copy = malloc(FORGET_TREE_MAX * sizeof(*one_copy));
   bool ok = one && one_copy;
   int n = 0;
   for (int i = 0; ok && i < n_ids; i++) {
      int m = 0;
      ok = going_set_locked(user_id, ids[i], one, one_copy, &m) == MEMORY_DB_SUCCESS;
      for (int k = 0; ok && k < m; k++) {
         int at = 0;
         while (at < n && all[at] != one[k]) {
            at++;
         }
         if (at == n) {
            ok = n < FORGET_TREE_MAX;
            if (ok) {
               all[n] = one[k];
               copy[n++] = one_copy[k];
            }
         } else {
            copy[at] = copy[at] && one_copy[k];
         }
      }
   }
   free(one);
   free(one_copy);
   *n_out = ok ? n : 0;
   return ok ? MEMORY_DB_SUCCESS : MEMORY_DB_FAILURE;
}

int memory_db_fact_forget_preview(const int64_t *ids,
                                  int n_ids,
                                  int user_id,
                                  int *merged,
                                  int *copies,
                                  int *restored,
                                  int64_t *first_restored) {
   *merged = 0;
   *copies = 0;
   *restored = 0;
   *first_restored = 0;
   if (user_id <= 0 || !ids || n_ids <= 0) {
      return MEMORY_DB_FAILURE;
   }
   int64_t *all = malloc(FORGET_TREE_MAX * sizeof(*all));
   bool *copy = malloc(FORGET_TREE_MAX * sizeof(*copy));
   if (!all || !copy) {
      free(all);
      free(copy);
      return MEMORY_DB_FAILURE;
   }
   AUTH_DB_LOCK_OR_RETURN((free(all), free(copy), MEMORY_DB_FAILURE));
   int n = 0;
   bool ok = going_union_locked(user_id, ids, n_ids, all, copy, &n) == MEMORY_DB_SUCCESS;
   ok = ok && memory_db_internal_going_reset_locked() == MEMORY_DB_SUCCESS;
   for (int i = 0; ok && i < n; i++) {
      ok = memory_db_internal_exec_locked("INSERT INTO fact_going VALUES (?2)", user_id, all[i],
                                          0) == SQLITE_DONE;
      if (!memory_ids_have(ids, n_ids, all[i])) {
         *copies += copy[i];
         *merged += !copy[i];
      }
   }
   ok = ok && memory_db_internal_settle_count_locked(user_id, restored, first_restored) ==
                  MEMORY_DB_SUCCESS;
   (void)sqlite3_exec(s_db.db, "DELETE FROM fact_going;", NULL, NULL, NULL);
   AUTH_DB_UNLOCK();
   free(all);
   free(copy);
   if (!ok || n == 0) {
      *merged = 0;
      *copies = 0;
      *restored = 0;
      *first_restored = 0;
      return ok ? MEMORY_DB_NOT_FOUND : MEMORY_DB_FAILURE;
   }
   return MEMORY_DB_SUCCESS;
}
