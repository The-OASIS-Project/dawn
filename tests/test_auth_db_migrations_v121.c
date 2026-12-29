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
 * The v121 migration on a v120 database: each compacted conversation's stack
 * is its newest node ending at its watermark, holding what its requests
 * carried behind the label of everything its summaries cover, every other
 * node of it replaced by that one (ranges untouched), its reasoning floor
 * raised; one whose summary no node holds gets a node of it; one never
 * compacted is left as it was, until its first leaf replaces its nodes; and a
 * second run changes nothing.
 */

#define AUTH_DB_INTERNAL_ALLOWED

#include <sqlite3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "auth/auth_db.h"
#include "auth/auth_db_conv_prefix.h"
#include "auth/auth_db_internal.h"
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

static int64_t int_of(const char *sql) {
   sqlite3_stmt *st = NULL;
   TEST_ASSERT_EQUAL_INT(SQLITE_OK, sqlite3_prepare_v2(s_db.db, sql, -1, &st, NULL));
   const int64_t v = sqlite3_step(st) == SQLITE_ROW ? sqlite3_column_int64(st, 0) : -1;
   sqlite3_finalize(st);
   return v;
}

static char *node_text(int64_t id) {
   char sql[96];
   snprintf(sql, sizeof(sql), "SELECT summary_text FROM summary_nodes WHERE id = %lld",
            (long long)id);
   sqlite3_stmt *st = NULL;
   TEST_ASSERT_EQUAL_INT(SQLITE_OK, sqlite3_prepare_v2(s_db.db, sql, -1, &st, NULL));
   TEST_ASSERT_EQUAL_INT(SQLITE_ROW, sqlite3_step(st));
   char *text = strdup((const char *)sqlite3_column_text(st, 0));
   sqlite3_finalize(st);
   return text;
}

static int64_t add_msg(int64_t conv) {
   int64_t id = 0;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_add_message_ex(conv, s_user, "user", "m", &id));
   return id;
}

static void node(int64_t id, int64_t conv, int64_t start, int64_t end, const char *text) {
   char sql[256];
   snprintf(sql, sizeof(sql),
            "INSERT INTO summary_nodes (id, conversation_id, depth, msg_id_start, msg_id_end, "
            "summary_text, token_count, created_at) VALUES (%lld, %lld, %lld, %lld, %lld, '%s', "
            "1, 1)",
            (long long)id, (long long)conv, (long long)id, (long long)start, (long long)end, text);
   exec_ok(sql);
}

static void compacted(int64_t conv, int64_t watermark, const char *summary) {
   char sql[256];
   snprintf(sql, sizeof(sql),
            "UPDATE conversations SET context_watermark_msg_id = %lld, compaction_summary = '%s' "
            "WHERE id = %lld",
            (long long)watermark, summary, (long long)conv);
   exec_ok(sql);
}

/* summary_nodes as a v120 install has it: no superseded_by. */
static void back_to_v120(void) {
   exec_ok("PRAGMA foreign_keys=OFF;"
           "ALTER TABLE summary_nodes RENAME TO summary_nodes_v121;"
           "CREATE TABLE summary_nodes (id INTEGER PRIMARY KEY AUTOINCREMENT, "
           "conversation_id INTEGER NOT NULL, prior_node_id INTEGER, depth INTEGER NOT NULL "
           "DEFAULT 0, msg_id_start INTEGER NOT NULL, msg_id_end INTEGER NOT NULL, level INTEGER "
           "NOT NULL DEFAULT 0, summary_text TEXT NOT NULL, token_count INTEGER, created_at "
           "INTEGER, FOREIGN KEY (conversation_id) REFERENCES conversations(id) ON DELETE "
           "CASCADE, FOREIGN KEY (prior_node_id) REFERENCES summary_nodes(id) ON DELETE SET NULL);"
           "DROP TABLE summary_nodes_v121;"
           "PRAGMA foreign_keys=ON;");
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

/* "[Summary · messages <start>-<end> · <first> - <last>]\n<body>" */
static void assert_labelled(const char *text, int64_t start, int64_t end, const char *body) {
   char head[96];
   snprintf(head, sizeof(head), "[Summary \xC2\xB7 messages %lld-%lld \xC2\xB7 ", (long long)start,
            (long long)end);
   TEST_ASSERT_EQUAL_INT_MESSAGE(0, strncmp(text, head, strlen(head)), text);
   const char *nl = strchr(text, '\n');
   TEST_ASSERT_NOT_NULL(nl);
   TEST_ASSERT_EQUAL_CHAR(']', nl[-1]);
   TEST_ASSERT_EQUAL_STRING(body, nl + 1);
}

static void test_each_compacted_conversation_gets_its_stack(void) {
   int64_t chained = 0, missing = 0, never = 0, bare = 0;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_create(s_user, "chained", &chained));
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_create(s_user, "missing", &missing));
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_create(s_user, "never", &never));
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_create(s_user, "bare", &bare));
   int64_t c[6], m[3], n[2], b[3];
   for (int i = 0; i < 6; i++) {
      c[i] = add_msg(chained);
   }
   for (int i = 0; i < 3; i++) {
      m[i] = add_msg(missing);
   }
   for (int i = 0; i < 2; i++) {
      n[i] = add_msg(never);
   }
   for (int i = 0; i < 3; i++) {
      b[i] = add_msg(bare);
   }
   back_to_v120();
   /* Cumulative older nodes, ranges repeating; two end at the watermark. */
   node(1, chained, c[1], c[2], "first");
   node(2, chained, c[0], c[4], "second");
   node(3, chained, c[3], c[4], "third");
   node(4, chained, c[2], c[3], "later, ending earlier");
   compacted(chained, c[4], "what was sent");
   node(5, missing, m[0], m[0], "an end the watermark passed");
   compacted(missing, m[1], "sent without a node");
   node(6, never, n[0], n[0], "never sent");
   compacted(bare, b[1], "compacted before it had nodes");

   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_migrations_v121(s_db.db));

   /* The newest node ending at the watermark holds what was sent, labelled
    * from the first message any of its summaries covers. */
   char *t = node_text(3);
   assert_labelled(t, c[0], c[4], "what was sent");
   free(t);
   char sql[160];
   snprintf(sql, sizeof(sql),
            "SELECT COUNT(*) FROM summary_nodes WHERE conversation_id = %lld AND superseded_by = 3",
            (long long)chained);
   TEST_ASSERT_EQUAL_INT64(3, int_of(sql));
   TEST_ASSERT_EQUAL_INT64(1, int_of("SELECT depth FROM summary_nodes WHERE id = 3"));
   TEST_ASSERT_EQUAL_INT64(0, int_of("SELECT MAX(depth) FROM summary_nodes WHERE id IN (1, 2, 4)"));
   /* The active node covers what its label says; the others keep their ranges. */
   TEST_ASSERT_EQUAL_INT64(c[0], int_of("SELECT msg_id_start FROM summary_nodes WHERE id = 3"));
   t = node_text(2);
   TEST_ASSERT_EQUAL_STRING("second", t); /* kept for drill-down */
   free(t);
   snprintf(sql, sizeof(sql), "SELECT reasoning_floor_msg_id FROM conversations WHERE id = %lld",
            (long long)chained);
   TEST_ASSERT_EQUAL_INT64(c[5], int_of(sql));

   /* What a reload reads. */
   summary_node_t *stack = NULL;
   int count = 0;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, summary_node_active_stack(chained, &stack, &count));
   TEST_ASSERT_EQUAL_INT(1, count);
   TEST_ASSERT_EQUAL_INT64(3, stack[0].id);
   summary_nodes_free(stack, count);

   /* No node ending at the watermark: the summary it carried becomes one. */
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, summary_node_active_stack(missing, &stack, &count));
   TEST_ASSERT_EQUAL_INT(1, count);
   TEST_ASSERT_TRUE(stack[0].id != 5);
   assert_labelled(stack[0].summary_text, m[0], m[1], "sent without a node");
   TEST_ASSERT_EQUAL_INT64(m[1], stack[0].msg_id_end);
   const int64_t made = stack[0].id;
   summary_nodes_free(stack, count);
   snprintf(sql, sizeof(sql), "SELECT superseded_by FROM summary_nodes WHERE id = 5");
   TEST_ASSERT_EQUAL_INT64(made, int_of(sql));

   /* Compacted before it had any node: its summary covers it from its first
    * message. */
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, summary_node_active_stack(bare, &stack, &count));
   TEST_ASSERT_EQUAL_INT(1, count);
   assert_labelled(stack[0].summary_text, b[0], b[1], "compacted before it had nodes");
   TEST_ASSERT_EQUAL_INT64(b[0], stack[0].msg_id_start);
   TEST_ASSERT_EQUAL_INT64(b[1], stack[0].msg_id_end);
   summary_nodes_free(stack, count);

   /* Never compacted: as it was. */
   t = node_text(6);
   TEST_ASSERT_EQUAL_STRING("never sent", t);
   free(t);
   TEST_ASSERT_EQUAL_INT64(0,
                           int_of("SELECT COUNT(superseded_by) FROM summary_nodes WHERE id = 6"));
   snprintf(sql, sizeof(sql), "SELECT reasoning_floor_msg_id FROM conversations WHERE id = %lld",
            (long long)never);
   TEST_ASSERT_EQUAL_INT64(0, int_of(sql));

   /* Once. */
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_migrations_v121(s_db.db));
   t = node_text(3);
   assert_labelled(t, c[0], c[4], "what was sent");
   free(t);
   const int64_t nodes = int_of("SELECT COUNT(*) FROM summary_nodes");
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_migrations_v121(s_db.db));
   TEST_ASSERT_EQUAL_INT64(nodes, int_of("SELECT COUNT(*) FROM summary_nodes"));
}

/* Never compacted, with nodes its requests never carried: its first leaf
 * replaces them in the stack (they stay readable), a rebuild plans that leaf
 * alone over its range, and a later leaf joins it. */
static void test_first_leaf_replaces_nodes_never_sent(void) {
   int64_t conv = 0;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_create(s_user, "dormant", &conv));
   int64_t m[5];
   for (int i = 0; i < 5; i++) {
      m[i] = add_msg(conv);
   }
   back_to_v120();
   node(1, conv, m[1], m[1], "never sent");
   node(2, conv, m[2], m[2], "never sent either");
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_migrations_v121(s_db.db));
   TEST_ASSERT_EQUAL_INT64(0, int_of("SELECT COUNT(superseded_by) FROM summary_nodes"));

   const conv_compaction_save_t leaf = { .summary = "first leaf",
                                         .first_id = m[0],
                                         .last_id = m[3] };
   const conv_turn_save_t save = { .compactions = &leaf, .n_compactions = 1 };
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_save_turn(conv, s_user, &save, NULL));
   summary_node_t *stack = NULL;
   int count = 0;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, summary_node_active_stack(conv, &stack, &count));
   TEST_ASSERT_EQUAL_INT(1, count);
   const int64_t first = stack[0].id;
   TEST_ASSERT_EQUAL_STRING("first leaf", stack[0].summary_text);
   summary_nodes_free(stack, count);
   char sql[128];
   snprintf(sql, sizeof(sql),
            "SELECT COUNT(*) FROM summary_nodes WHERE id IN (1, 2) AND superseded_by = %lld",
            (long long)first);
   TEST_ASSERT_EQUAL_INT64(2, int_of(sql));
   char *t = node_text(1);
   TEST_ASSERT_EQUAL_STRING("never sent", t);
   free(t);

   /* Planned as itself, from its first row: not as the nodes it replaced. */
   summary_leaf_t leaves[4];
   int n = 0;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, summary_node_leaves(conv, leaves, 4, &n));
   TEST_ASSERT_EQUAL_INT(1, n);
   TEST_ASSERT_EQUAL_INT64(first, leaves[0].node_id);
   TEST_ASSERT_EQUAL_INT64(m[0], leaves[0].first);
   TEST_ASSERT_EQUAL_INT64(m[3], leaves[0].last);
   TEST_ASSERT_EQUAL_INT(0, leaves[0].depth);

   /* The next leaf replaces nothing. */
   const conv_compaction_save_t next = { .summary = "next leaf",
                                         .first_id = m[4],
                                         .last_id = m[4] };
   const conv_turn_save_t again = { .compactions = &next, .n_compactions = 1 };
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_save_turn(conv, s_user, &again, NULL));
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, summary_node_active_stack(conv, &stack, &count));
   TEST_ASSERT_EQUAL_INT(2, count);
   TEST_ASSERT_EQUAL_INT64(first, stack[0].id);
   summary_nodes_free(stack, count);
}

int main(void) {
   test_tmp_path(s_path, sizeof(s_path), "dawn_test_v121.db");
   UNITY_BEGIN();
   RUN_TEST(test_each_compacted_conversation_gets_its_stack);
   RUN_TEST(test_first_leaf_replaces_nodes_never_sent);
   return UNITY_END();
}
