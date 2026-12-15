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
 * Which conversations a user may open by a link (auth_db_conv_refs.h).
 */

#define AUTH_DB_INTERNAL_ALLOWED

#include "auth/auth_db_conv_refs.h"

#include <sqlite3.h>
#include <stdio.h>
#include <string.h>

#include "auth/auth_db_internal.h"

/* The user's, existing, not private: what a link may open. */
static const char k_conv_sql[] =
    "SELECT title FROM conversations WHERE id = ? AND user_id = ? AND is_private = 0";
/* A shown row (no request-context kind) of the named conversation. */
static const char k_msg_sql[] =
    "SELECT 1 FROM messages WHERE id = ? AND conversation_id = ? AND kind IS NULL";

int conv_db_refs_lookup(int user_id,
                        int n,
                        const int64_t *conv_ids,
                        const int64_t *msg_ids,
                        bool *conv_ok,
                        char (*titles)[CONV_TITLE_MAX],
                        bool *msg_ok) {
   if (n <= 0 || conv_ids == NULL || conv_ok == NULL || titles == NULL ||
       (msg_ids != NULL) != (msg_ok != NULL)) {
      return AUTH_DB_FAILURE;
   }
   memset(conv_ok, 0, (size_t)n * sizeof(*conv_ok));
   memset(titles, 0, (size_t)n * sizeof(*titles));
   if (msg_ok != NULL) {
      memset(msg_ok, 0, (size_t)n * sizeof(*msg_ok));
   }
   if (user_id <= 0) {
      return AUTH_DB_SUCCESS;
   }

   AUTH_DB_LOCK_OR_FAIL();
   sqlite3_stmt *conv_st = NULL;
   sqlite3_stmt *msg_st = NULL;
   int rc = sqlite3_prepare_v2(s_db.db, k_conv_sql, -1, &conv_st, NULL) == SQLITE_OK
                ? AUTH_DB_SUCCESS
                : AUTH_DB_FAILURE;
   if (rc == AUTH_DB_SUCCESS && msg_ids != NULL &&
       sqlite3_prepare_v2(s_db.db, k_msg_sql, -1, &msg_st, NULL) != SQLITE_OK) {
      rc = AUTH_DB_FAILURE;
   }
   for (int i = 0; rc == AUTH_DB_SUCCESS && i < n; i++) {
      sqlite3_bind_int64(conv_st, 1, conv_ids[i]);
      sqlite3_bind_int(conv_st, 2, user_id);
      if (sqlite3_step(conv_st) == SQLITE_ROW) {
         const char *title = (const char *)sqlite3_column_text(conv_st, 0);
         conv_ok[i] = true;
         snprintf(titles[i], sizeof(titles[i]), "%s", title ? title : "");
      }
      sqlite3_reset(conv_st);
      if (conv_ok[i] && msg_st != NULL && msg_ids[i] > 0) {
         sqlite3_bind_int64(msg_st, 1, msg_ids[i]);
         sqlite3_bind_int64(msg_st, 2, conv_ids[i]);
         msg_ok[i] = sqlite3_step(msg_st) == SQLITE_ROW;
         sqlite3_reset(msg_st);
      }
   }
   sqlite3_finalize(conv_st);
   sqlite3_finalize(msg_st);
   AUTH_DB_UNLOCK();
   if (rc != AUTH_DB_SUCCESS) {
      memset(conv_ok, 0, (size_t)n * sizeof(*conv_ok));
      if (msg_ok != NULL) {
         memset(msg_ok, 0, (size_t)n * sizeof(*msg_ok));
      }
   }
   return rc;
}
