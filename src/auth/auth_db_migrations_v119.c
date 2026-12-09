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
 * Schema migration v119: every fact's normalized_hash recomputed from its
 * stored text.  The exact-repeat checks (an import's match, find_exact, the
 * duplicate check of remember) seek by that hash, so a fact stored with a hash
 * its text no longer gives was invisible to them and could be stored twice.
 * Every row, of every user: current and superseded facts and note glosses.
 */

#define AUTH_DB_INTERNAL_ALLOWED

#include <sqlite3.h>
#include <stdint.h>
#include <stdlib.h>

#include "auth/auth_db.h"
#include "auth/auth_db_internal.h"
#include "logging.h"
#include "memory/memory_similarity.h"

/* The hash the create path stores (memory_similarity.c, a leaf with no
 * database code).  Weak: a binary built without the memory module (a test of
 * the auth tables alone) has none, and leaves the hashes as they are. */
#pragma weak memory_normalize_and_hash

typedef struct {
   int64_t id;
   int64_t hash;
} v119_fix_t;

/* The rows whose stored hash isn't their text's, into *fixes (heap). */
static int v119_find(sqlite3 *db, v119_fix_t **fixes, int *n_out) {
   sqlite3_stmt *st = NULL;
   int rc = sqlite3_prepare_v2(db, "SELECT id, fact_text, normalized_hash FROM memory_facts", -1,
                               &st, NULL);
   int n = 0;
   int cap = 0;
   while (rc == SQLITE_OK && (rc = sqlite3_step(st)) == SQLITE_ROW) {
      const char *text = (const char *)sqlite3_column_text(st, 1);
      const int64_t hash = (int64_t)memory_normalize_and_hash(text ? text : "");
      if (hash == sqlite3_column_int64(st, 2)) {
         rc = SQLITE_OK;
         continue;
      }
      if (n == cap) {
         const int grown = cap ? cap * 2 : 64;
         v119_fix_t *more = realloc(*fixes, (size_t)grown * sizeof(*more));
         if (!more) {
            rc = SQLITE_NOMEM;
            break;
         }
         *fixes = more;
         cap = grown;
      }
      (*fixes)[n].id = sqlite3_column_int64(st, 0);
      (*fixes)[n++].hash = hash;
      rc = SQLITE_OK;
   }
   sqlite3_finalize(st);
   *n_out = n;
   return rc == SQLITE_DONE ? AUTH_DB_SUCCESS : AUTH_DB_FAILURE;
}

static int v119_apply(sqlite3 *db, const v119_fix_t *fixes, int n) {
   sqlite3_stmt *st = NULL;
   int rc = sqlite3_prepare_v2(db, "UPDATE memory_facts SET normalized_hash = ?1 WHERE id = ?2", -1,
                               &st, NULL);
   for (int i = 0; rc == SQLITE_OK && i < n; i++) {
      sqlite3_reset(st);
      sqlite3_bind_int64(st, 1, fixes[i].hash);
      sqlite3_bind_int64(st, 2, fixes[i].id);
      rc = sqlite3_step(st) == SQLITE_DONE ? SQLITE_OK : SQLITE_ERROR;
   }
   sqlite3_finalize(st);
   return rc == SQLITE_OK ? AUTH_DB_SUCCESS : AUTH_DB_FAILURE;
}

int auth_db_migrations_v119(sqlite3 *db) {
   if (!memory_normalize_and_hash) {
      return AUTH_DB_SUCCESS; /* no memory module in this binary: nothing to hash with */
   }
   char *errmsg = NULL;
   if (sqlite3_exec(db, "BEGIN IMMEDIATE", NULL, NULL, &errmsg) != SQLITE_OK) {
      OLOG_ERROR("auth_db: v119 BEGIN failed: %s", errmsg ? errmsg : "unknown");
      sqlite3_free(errmsg);
      return AUTH_DB_FAILURE;
   }
   v119_fix_t *fixes = NULL;
   int n = 0;
   int rc = v119_find(db, &fixes, &n);
   if (rc == AUTH_DB_SUCCESS) {
      rc = v119_apply(db, fixes, n);
   }
   free(fixes);
   if (rc != AUTH_DB_SUCCESS || sqlite3_exec(db, "COMMIT", NULL, NULL, &errmsg) != SQLITE_OK) {
      OLOG_ERROR("auth_db: v119 fact hashes failed: %s", errmsg ? errmsg : sqlite3_errmsg(db));
      sqlite3_free(errmsg);
      sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
      return AUTH_DB_FAILURE;
   }
   OLOG_INFO("auth_db: v119 repaired the duplicate-check hash of %d fact(s)", n);
   return AUTH_DB_SUCCESS;
}
