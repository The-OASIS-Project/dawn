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
 * Schema migration v122: each conversation split from another before v67
 * (continued_from set) takes the outside kind of the conversations it
 * continues.  It opened with their summary, so it read what they read; with
 * the continuation walk gone from the code, the marker has to be on the
 * conversation itself.  A conversation already tainted keeps its kind;
 * otherwise it gets the first tainted kind up its chain, nearest first (as
 * outside_combine() merges them).  A chain with no tainted conversation is
 * left as it is.  This also covers a parent an earlier migration raised
 * after its continuation was made (v114 raised conversations, not their
 * continuations).  Running it again changes nothing.
 */

#define AUTH_DB_INTERNAL_ALLOWED

#include <sqlite3.h>

#include "auth/auth_db.h"
#include "auth/auth_db_internal.h"
#include "core/outside_kind.h"
#include "logging.h"

/* The first tainted kind up a conversation's chain, nearest first; a cycle
 * the schema doesn't forbid stops at the walk's depth limit. */
/* clang-format off */
#define V122_CHAIN_SQL                                                                   \
   "WITH RECURSIVE chain(id, anc, d) AS (SELECT id, continued_from, 1 FROM conversations " \
   "WHERE continued_from IS NOT NULL UNION ALL SELECT chain.id, c.continued_from, "        \
   "chain.d + 1 FROM chain JOIN conversations c ON c.id = chain.anc WHERE "                \
   "c.continued_from IS NOT NULL AND chain.d < " CONV_CONTINUATION_DEPTH_MAX_SQL ") "

#define V122_FIRST_TAINTED_SQL                                                          \
   "(SELECT a.outside FROM chain JOIN conversations a ON a.id = chain.anc WHERE "        \
   "chain.id = conversations.id AND a.outside NOT IN (" OUTSIDE_UNTAINTED_SQL ") ORDER " \
   "BY chain.d LIMIT 1)"

static const char k_fold_sql[] =
    V122_CHAIN_SQL
    "UPDATE conversations SET outside = " V122_FIRST_TAINTED_SQL " "
    "WHERE continued_from IS NOT NULL AND outside IN (" OUTSIDE_UNTAINTED_SQL ") AND "
    V122_FIRST_TAINTED_SQL " IS NOT NULL";
/* clang-format on */

int auth_db_migrations_v122(sqlite3 *db) {
   if (!auth_db_column_exists(db, "conversations", "continued_from") ||
       !auth_db_column_exists(db, "conversations", "outside")) {
      return AUTH_DB_SUCCESS; /* no chains, or no kinds to fold */
   }
   char *errmsg = NULL;
   int rc = sqlite3_exec(db, "BEGIN IMMEDIATE", NULL, NULL, &errmsg);
   int changed = 0;
   if (rc == SQLITE_OK) {
      rc = sqlite3_exec(db, k_fold_sql, NULL, NULL, &errmsg);
      changed = sqlite3_changes(db);
   }
   if (rc == SQLITE_OK) {
      rc = sqlite3_exec(db, "COMMIT", NULL, NULL, &errmsg);
   }
   if (rc != SQLITE_OK) {
      OLOG_ERROR("auth_db: v122 (continuation outside kinds) failed: %s",
                 errmsg ? errmsg : "unknown");
      sqlite3_free(errmsg);
      sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
      return AUTH_DB_FAILURE;
   }
   if (changed > 0) {
      OLOG_INFO("auth_db: v122 marked %d conversation(s) split before v67 with the outside text "
                "the conversations they continue read",
                changed);
   }
   return AUTH_DB_SUCCESS;
}
