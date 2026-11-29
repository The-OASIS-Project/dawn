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
 * Schema migration v118: a briefing runs only from its steps.  One created
 * with a single tool and no steps (the create path stored those on the event
 * row) gets that tool as its step 0, and the row's tool fields are cleared, as
 * a briefing created now leaves them.
 */

#define AUTH_DB_INTERNAL_ALLOWED

#include <sqlite3.h>

#include "auth/auth_db.h"
#include "auth/auth_db_internal.h"
#include "logging.h"

int auth_db_migrations_v118(sqlite3 *db) {
   static const char *const sql =
       "CREATE TEMP TABLE v118_briefings AS "
       "SELECT id FROM scheduled_events e "
       " WHERE event_type = 'briefing' AND tool_name IS NOT NULL AND tool_name != '' "
       "   AND NOT EXISTS (SELECT 1 FROM briefing_steps s WHERE s.event_id = e.id);"
       "INSERT INTO briefing_steps(event_id, seq, tool_name, tool_action, tool_value) "
       "SELECT id, 0, tool_name, COALESCE(tool_action, ''), COALESCE(tool_value, '') "
       "  FROM scheduled_events WHERE id IN (SELECT id FROM v118_briefings);"
       "UPDATE scheduled_events SET tool_name = NULL, tool_action = NULL, tool_value = NULL "
       " WHERE id IN (SELECT id FROM v118_briefings);"
       "DROP TABLE v118_briefings;";
   char *errmsg = NULL;
   if (sqlite3_exec(db, "BEGIN IMMEDIATE", NULL, NULL, &errmsg) != SQLITE_OK) {
      OLOG_ERROR("auth_db: v118 BEGIN failed: %s", errmsg ? errmsg : "unknown");
      sqlite3_free(errmsg);
      return AUTH_DB_FAILURE;
   }
   if (sqlite3_exec(db, sql, NULL, NULL, &errmsg) != SQLITE_OK) {
      OLOG_ERROR("auth_db: v118 briefing steps failed: %s", errmsg ? errmsg : "unknown");
      sqlite3_free(errmsg);
      sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
      return AUTH_DB_FAILURE;
   }
   if (sqlite3_exec(db, "COMMIT", NULL, NULL, &errmsg) != SQLITE_OK) {
      OLOG_ERROR("auth_db: v118 COMMIT failed: %s", errmsg ? errmsg : "unknown");
      sqlite3_free(errmsg);
      sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
      return AUTH_DB_FAILURE;
   }
   return AUTH_DB_SUCCESS;
}
