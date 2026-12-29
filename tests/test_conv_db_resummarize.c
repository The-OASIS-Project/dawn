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
 * Unit tests for conv_db_resummarize(): a compacted conversation's summaries
 * replaced together or not at all, only the owner's, only while no compaction
 * moved its watermark, and only its own nodes.  Also conv_db_owner().
 */

#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "auth/auth_db.h"
#include "auth/auth_db_conv_prefix.h"
#include "test_tmp.h"
#include "unity.h"

static char TEST_DB[TEST_TMP_PATH_MAX];
static int alice_id = 0;
static int bob_id = 0;

void setUp(void) {
   unlink(TEST_DB);
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_init(TEST_DB));
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_create_user("alice", "h", true));
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_create_user("bob", "h", false));
   auth_user_t u;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_get_user("alice", &u));
   alice_id = u.id;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_get_user("bob", &u));
   bob_id = u.id;
}

void tearDown(void) {
   auth_db_shutdown();
   unlink(TEST_DB);
}

static int64_t add_msg(int64_t conv, int user, const char *role, const char *content) {
   int64_t id = 0;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_add_message_with_tools(conv, user, role, content,
                                                                         NULL, NULL, NULL, &id));
   return id;
}

/* A compaction of rows @p first..@p last, as a turn saves it. */
static void compact(int64_t conv, int user, int64_t first, int64_t last, const char *summary) {
   const conv_turn_save_t save = { .compaction_summary = summary,
                                   .compaction_first_id = first,
                                   .compaction_last_id = last,
                                   .compaction_level = 0 };
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_save_turn(conv, user, &save, NULL));
}

/* A conversation of @p user compacted twice: nodes into @p nodes, the
 * watermark into *@p watermark. */
static int64_t compacted(int user, int64_t nodes[2], int64_t *watermark) {
   int64_t conv = 0;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_create(user, "c", &conv));
   int64_t ids[6];
   for (int i = 0; i < 6; i++) {
      ids[i] = add_msg(conv, user, i % 2 ? "assistant" : "user", "text");
   }
   compact(conv, user, ids[0], ids[1], "old one");
   summary_node_t n;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, summary_node_get_latest(conv, &n));
   nodes[0] = n.id;
   summary_node_free(&n);
   compact(conv, user, ids[2], ids[3], "old two");
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, summary_node_get_latest(conv, &n));
   nodes[1] = n.id;
   summary_node_free(&n);
   *watermark = ids[3];
   return conv;
}

static char *node_text(int64_t id, int *level) {
   summary_node_t n;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, summary_node_get(id, &n));
   char *text = n.summary_text;
   *level = n.level;
   n.summary_text = NULL;
   summary_node_free(&n);
   return text;
}

/* The conversation's stack: the newer node alone, the older one replaced by it. */
static void assert_stack(int64_t conv, const int64_t nodes[2], const char *text) {
   summary_node_t *stack = NULL;
   int n = 0;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, summary_node_active_stack(conv, &stack, &n));
   TEST_ASSERT_EQUAL_INT(1, n);
   TEST_ASSERT_EQUAL_INT64(nodes[1], stack[0].id);
   TEST_ASSERT_EQUAL_STRING(text, stack[0].summary_text);
   summary_nodes_free(stack, n);
   summary_node_t old;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, summary_node_get(nodes[0], &old));
   TEST_ASSERT_EQUAL_INT64(nodes[1], old.superseded_by);
   summary_node_free(&old);
}

static void assert_texts(int64_t conv, const int64_t nodes[2], const char *a, const char *b) {
   int level = 0;
   char *t = node_text(nodes[0], &level);
   TEST_ASSERT_EQUAL_STRING(a, t);
   free(t);
   t = node_text(nodes[1], &level);
   TEST_ASSERT_EQUAL_STRING(b, t);
   free(t);
   assert_stack(conv, nodes, b);
}

static void test_every_summary_is_replaced_together(void) {
   int64_t nodes[2];
   int64_t mark = 0;
   const int64_t conv = compacted(alice_id, nodes, &mark);
   const conv_summary_rewrite_t rw[] = { { nodes[0], "new one", 0 }, { nodes[1], "new two", 1 } };
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_resummarize(conv, alice_id, mark, rw, 2));
   assert_texts(conv, nodes, "new one", "new two");
   int level = 0;
   char *t = node_text(nodes[1], &level);
   free(t);
   TEST_ASSERT_EQUAL_INT(1, level);
   /* The watermark stays. */
   conversation_t c;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_get(conv, alice_id, &c));
   TEST_ASSERT_EQUAL_INT64(mark, c.context_watermark_msg_id);
   conv_free(&c);
   /* Reasoning replayed after the old summary is left behind: the floor is
    * past every row the conversation has. */
   int64_t newest = 0;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_get_max_msg_id(conv, alice_id, &newest));
   conv_sync_point_t sp;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_sync_point_get(conv, alice_id, &sp));
   TEST_ASSERT_EQUAL_INT64(newest, sp.floor);
}

/* A node that isn't the conversation's own fails the whole write. */
static void test_a_foreign_node_writes_nothing(void) {
   int64_t nodes[2];
   int64_t other_nodes[2];
   int64_t mark = 0;
   int64_t other_mark = 0;
   const int64_t conv = compacted(alice_id, nodes, &mark);
   (void)compacted(alice_id, other_nodes, &other_mark);
   const conv_summary_rewrite_t rw[] = { { nodes[0], "new one", 0 },
                                         { other_nodes[1], "new two", 0 } };
   TEST_ASSERT_EQUAL_INT(AUTH_DB_NOT_FOUND, conv_db_resummarize(conv, alice_id, mark, rw, 2));
   assert_texts(conv, nodes, "old one", "old two");
}

/* Another user's conversation, or one compacted since it was read: nothing. */
static void test_owner_and_watermark_are_checked(void) {
   int64_t nodes[2];
   int64_t mark = 0;
   const int64_t conv = compacted(alice_id, nodes, &mark);
   const conv_summary_rewrite_t rw[] = { { nodes[0], "new one", 0 }, { nodes[1], "new two", 0 } };
   TEST_ASSERT_EQUAL_INT(AUTH_DB_NOT_FOUND, conv_db_resummarize(conv, bob_id, mark, rw, 2));
   TEST_ASSERT_EQUAL_INT(AUTH_DB_NOT_FOUND, conv_db_resummarize(conv, alice_id, mark - 1, rw, 2));
   assert_texts(conv, nodes, "old one", "old two");
   const conv_summary_rewrite_t empty[] = { { nodes[0], "", 0 } };
   TEST_ASSERT_EQUAL_INT(AUTH_DB_INVALID, conv_db_resummarize(conv, alice_id, mark, empty, 1));
}

static void test_owner_of_a_conversation(void) {
   int64_t conv = 0;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_create(bob_id, "b", &conv));
   int user = 0;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_owner(conv, &user));
   TEST_ASSERT_EQUAL_INT(bob_id, user);
   TEST_ASSERT_EQUAL_INT(AUTH_DB_NOT_FOUND, conv_db_owner(conv + 100, &user));
}

int main(void) {
   test_tmp_path(TEST_DB, sizeof(TEST_DB), "dawn_test_conv_resummarize.db");
   UNITY_BEGIN();
   RUN_TEST(test_every_summary_is_replaced_together);
   RUN_TEST(test_a_foreign_node_writes_nothing);
   RUN_TEST(test_owner_and_watermark_are_checked);
   RUN_TEST(test_owner_of_a_conversation);
   return UNITY_END();
}
