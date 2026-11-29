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
 * Unit tests for schema migration v118: a briefing stored with a tool and no
 * steps gets the tool as step 0 and its row's tool fields cleared; other
 * briefings and tasks are left as they were.
 */

#define AUTH_DB_INTERNAL_ALLOWED

#include <sqlite3.h>
#include <stdint.h>

#include "auth/auth_db.h"
#include "auth/auth_db_internal.h"
#include "unity.h"

/* The two tables as v117 has them, with the columns the migration touches. */
static const char *const V117_DDL =
    "CREATE TABLE scheduled_events ("
    "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  event_type TEXT NOT NULL,"
    "  tool_name TEXT, tool_action TEXT, tool_value TEXT);"
    "CREATE TABLE briefing_steps ("
    "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  event_id INTEGER NOT NULL, seq INTEGER NOT NULL,"
    "  tool_name TEXT NOT NULL,"
    "  tool_action TEXT NOT NULL DEFAULT '',"
    "  tool_value TEXT NOT NULL DEFAULT '');"
    "INSERT INTO scheduled_events(id, event_type, tool_name, tool_action, tool_value) VALUES"
    "  (1, 'briefing', 'weather', 'forecast', 'Atlanta'),"
    "  (2, 'briefing', NULL, NULL, NULL),"
    "  (3, 'briefing', 'calendar', 'today', NULL),"
    "  (4, 'task', 'homeassistant', 'turn_on', 'porch light'),"
    "  (5, 'briefing', '', '', '');"
    "INSERT INTO briefing_steps(event_id, seq, tool_name, tool_action, tool_value) VALUES"
    "  (3, 0, 'news', 'headlines', ''),"
    "  (3, 1, 'calendar', 'today', '');";

static sqlite3 *s_mem;

void setUp(void) {
   TEST_ASSERT_EQUAL_INT(SQLITE_OK, sqlite3_open(":memory:", &s_mem));
   TEST_ASSERT_EQUAL_INT(SQLITE_OK, sqlite3_exec(s_mem, V117_DDL, NULL, NULL, NULL));
}

void tearDown(void) {
   sqlite3_close(s_mem);
   s_mem = NULL;
}

static int64_t q_int(const char *sql) {
   sqlite3_stmt *st = NULL;
   TEST_ASSERT_EQUAL_INT(SQLITE_OK, sqlite3_prepare_v2(s_mem, sql, -1, &st, NULL));
   int64_t v = -1;
   if (sqlite3_step(st) == SQLITE_ROW) {
      v = sqlite3_column_int64(st, 0);
   }
   sqlite3_finalize(st);
   return v;
}

static void check_migrated(void) {
   /* The step-less briefing with a tool: one step, its row cleared. */
   TEST_ASSERT_EQUAL_INT64(1, q_int("SELECT COUNT(*) FROM briefing_steps WHERE event_id = 1"));
   TEST_ASSERT_EQUAL_INT64(1, q_int("SELECT COUNT(*) FROM briefing_steps WHERE event_id = 1 AND "
                                    "seq = 0 AND tool_name = 'weather' AND tool_action = "
                                    "'forecast' AND tool_value = 'Atlanta'"));
   TEST_ASSERT_EQUAL_INT64(1, q_int("SELECT COUNT(*) FROM scheduled_events WHERE id = 1 AND "
                                    "tool_name IS NULL AND tool_action IS NULL AND "
                                    "tool_value IS NULL"));
   /* A step-less briefing with no tool: nothing to give it. */
   TEST_ASSERT_EQUAL_INT64(0, q_int("SELECT COUNT(*) FROM briefing_steps WHERE event_id = 2"));
   /* An empty tool name is no tool either. */
   TEST_ASSERT_EQUAL_INT64(0, q_int("SELECT COUNT(*) FROM briefing_steps WHERE event_id = 5"));
   TEST_ASSERT_EQUAL_INT64(1, q_int("SELECT COUNT(*) FROM scheduled_events WHERE id = 5 AND "
                                    "tool_name = ''"));
   /* A briefing with steps: steps and row as they were. */
   TEST_ASSERT_EQUAL_INT64(2, q_int("SELECT COUNT(*) FROM briefing_steps WHERE event_id = 3"));
   TEST_ASSERT_EQUAL_INT64(1, q_int("SELECT COUNT(*) FROM scheduled_events WHERE id = 3 AND "
                                    "tool_name = 'calendar' AND tool_action = 'today'"));
   /* A task keeps its tool on the row and gets no steps. */
   TEST_ASSERT_EQUAL_INT64(0, q_int("SELECT COUNT(*) FROM briefing_steps WHERE event_id = 4"));
   TEST_ASSERT_EQUAL_INT64(1, q_int("SELECT COUNT(*) FROM scheduled_events WHERE id = 4 AND "
                                    "tool_name = 'homeassistant' AND tool_action = 'turn_on' "
                                    "AND tool_value = 'porch light'"));
   TEST_ASSERT_EQUAL_INT64(3, q_int("SELECT COUNT(*) FROM briefing_steps"));
}

static void test_v118_moves_a_lone_tool_into_step_0(void) {
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_migrations_v118(s_mem));
   check_migrated();
}

static void test_v118_runs_twice_unchanged(void) {
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_migrations_v118(s_mem));
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_migrations_v118(s_mem));
   check_migrated();
}

int main(void) {
   UNITY_BEGIN();
   RUN_TEST(test_v118_moves_a_lone_tool_into_step_0);
   RUN_TEST(test_v118_runs_twice_unchanged);
   return UNITY_END();
}
