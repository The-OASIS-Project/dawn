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
 * Schema migration v120: message_failed, the questions whose turn ended with
 * no reply the user didn't stop: why (the request failed, the model couldn't
 * be reached, or it ended without a word), and for a wordless ending its
 * thinking, shown only.  A side table, like message_stopped (v117); a mark
 * goes with its message.
 */

#define AUTH_DB_INTERNAL_ALLOWED

#include <sqlite3.h>

#include "auth/auth_db.h"
#include "auth/auth_db_internal.h"
#include "logging.h"

int auth_db_migrations_v120(sqlite3 *db) {
   char *errmsg = NULL;
   if (sqlite3_exec(db,
                    "CREATE TABLE IF NOT EXISTS message_failed ("
                    "  message_id INTEGER PRIMARY KEY REFERENCES messages(id) ON DELETE CASCADE,"
                    "  reason TEXT NOT NULL CHECK(reason IN ('unavailable', 'error', 'no_reply')),"
                    "  reasoning TEXT DEFAULT NULL)",
                    NULL, NULL, &errmsg) != SQLITE_OK) {
      OLOG_ERROR("auth_db: v120 message_failed failed: %s", errmsg ? errmsg : "unknown");
      sqlite3_free(errmsg);
      return AUTH_DB_FAILURE;
   }
   return AUTH_DB_SUCCESS;
}
