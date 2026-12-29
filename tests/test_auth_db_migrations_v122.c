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
 * The v122 migration: a conversation split before v67 takes the first tainted
 * outside kind up its continued_from chain (a parent raised to a kind after
 * its child was made, the child at 0), a grandchild too; one already tainted
 * keeps its kind; an untainted chain is left alone; and a second run changes
 * nothing.
 */

#define AUTH_DB_INTERNAL_ALLOWED

#include <sqlite3.h>
#include <stdio.h>
#include <unistd.h>

#include "auth/auth_db.h"
#include "auth/auth_db_internal.h"
#include "core/outside_kind.h"
#include "test_tmp.h"
#include "unity.h"

static char s_path[TEST_TMP_PATH_MAX];
static int s_user;

static void exec_ok(const char *sql) {
   char *err = NULL;
   if (sqlite3_exec(s_db.db, sql, NULL, NULL, &err) != SQLITE_OK) {
      TEST_FAIL_MESSAGE(err ? err : sql);
   }
   sqlite3_free(err);
}

/* A conversation with outside kind @p outside, split from @p parent (0: none). */
static int64_t conv(int64_t parent, int outside) {
   int64_t id = 0;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_create(s_user, "t", &id));
   char sql[160];
   snprintf(
       sql, sizeof(sql),
       "UPDATE conversations SET outside = %d, continued_from = NULLIF(%lld, 0) WHERE id = %lld",
       outside, (long long)parent, (long long)id);
   exec_ok(sql);
   return id;
}

static int outside_of(int64_t id) {
   int v = -1;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_get_outside(id, s_user, &v));
   return v;
}

void setUp(void) {
   unlink(s_path);
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_init(s_path));
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_create_user("alice", "h", true));
   auth_user_t u;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_get_user("alice", &u));
   s_user = u.id;
}

void tearDown(void) {
   auth_db_shutdown();
   unlink(s_path);
}

static void test_each_continuation_takes_its_chains_kind(void) {
   /* A parent raised to WEB after its child was made at 0, and the child's own
    * continuation (UNKNOWN). */
   const int64_t parent = conv(0, OUTSIDE_WEB);
   const int64_t child = conv(parent, OUTSIDE_NONE);
   const int64_t grandchild = conv(child, OUTSIDE_UNKNOWN);
   /* One tainted itself keeps its kind. */
   const int64_t own = conv(parent, OUTSIDE_EMAIL);
   /* A chain with nothing tainted. */
   const int64_t quiet = conv(0, OUTSIDE_UNKNOWN);
   const int64_t quiet_child = conv(quiet, OUTSIDE_NONE);
   /* Not split from anything. */
   const int64_t alone = conv(0, OUTSIDE_NONE);

   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_migrations_v122(s_db.db));

   TEST_ASSERT_EQUAL_INT(OUTSIDE_WEB, outside_of(parent));
   TEST_ASSERT_EQUAL_INT(OUTSIDE_WEB, outside_of(child));
   TEST_ASSERT_EQUAL_INT(OUTSIDE_WEB, outside_of(grandchild));
   TEST_ASSERT_EQUAL_INT(OUTSIDE_EMAIL, outside_of(own));
   TEST_ASSERT_EQUAL_INT(OUTSIDE_UNKNOWN, outside_of(quiet));
   TEST_ASSERT_EQUAL_INT(OUTSIDE_NONE, outside_of(quiet_child));
   TEST_ASSERT_EQUAL_INT(OUTSIDE_NONE, outside_of(alone));

   /* Once: a second run finds nothing to change. */
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_migrations_v122(s_db.db));
   TEST_ASSERT_EQUAL_INT(0, sqlite3_changes(s_db.db));
   TEST_ASSERT_EQUAL_INT(OUTSIDE_WEB, outside_of(grandchild));
}

int main(void) {
   test_tmp_path(s_path, sizeof(s_path), "dawn_test_v122.db");
   UNITY_BEGIN();
   RUN_TEST(test_each_continuation_takes_its_chains_kind);
   return UNITY_END();
}
