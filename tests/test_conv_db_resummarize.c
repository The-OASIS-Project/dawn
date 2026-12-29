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
 * replaced by new nodes together or not at all (the old ones kept, superseded),
 * only the owner's, only while no compaction moved its watermark, and only
 * leaves planned from its stack; the leaves summary_node_leaves() plans a
 * rebuild as.  Also conv_db_owner().
 */

#define AUTH_DB_INTERNAL_ALLOWED
#include "auth/auth_db_internal.h"
#undef AUTH_DB_INTERNAL_ALLOWED

#include <sqlite3.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "auth/auth_db.h"
#include "auth/auth_db_conv_prefix.h"
#include "test_tmp.h"
#include "unity.h"

/* The conversation's newest summary node (highest id), or AUTH_DB_NOT_FOUND. */
static int newest_node(int64_t conv, summary_node_t *out) {
   sqlite3_stmt *st = NULL;
   int64_t id = 0;
   if (sqlite3_prepare_v2(s_db.db, "SELECT MAX(id) FROM summary_nodes WHERE conversation_id = ?",
                          -1, &st, NULL) == SQLITE_OK) {
      sqlite3_bind_int64(st, 1, conv);
      if (sqlite3_step(st) == SQLITE_ROW) {
         id = sqlite3_column_int64(st, 0);
      }
   }
   sqlite3_finalize(st);
   return id > 0 ? summary_node_get(id, out) : AUTH_DB_NOT_FOUND;
}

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
   const conv_compaction_save_t cp = { .summary = summary, .first_id = first, .last_id = last };
   const conv_turn_save_t save = { .compactions = &cp, .n_compactions = 1 };
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_save_turn(conv, user, &save, NULL));
}

/* A conversation of @p user compacted twice: its leaves into @p nodes, the
 * watermark into *@p watermark, its rows into @p ids (6). */
static int64_t compacted(int user, int64_t nodes[2], int64_t *watermark, int64_t ids[6]) {
   int64_t conv = 0;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_create(user, "c", &conv));
   for (int i = 0; i < 6; i++) {
      ids[i] = add_msg(conv, user, i % 2 ? "assistant" : "user", "text");
   }
   compact(conv, user, ids[0], ids[1], "old one");
   summary_node_t n;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, newest_node(conv, &n));
   nodes[0] = n.id;
   summary_node_free(&n);
   compact(conv, user, ids[2], ids[3], "old two");
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, newest_node(conv, &n));
   nodes[1] = n.id;
   summary_node_free(&n);
   *watermark = ids[3];
   return conv;
}

/* A rebuilt leaf of rows @p first..@p last. */
static conv_compaction_save_t leaf(const char *text, int64_t first, int64_t last) {
   return (conv_compaction_save_t){ .summary = text, .first_id = first, .last_id = last };
}

static int node_count(int64_t conv) {
   sqlite3_stmt *st = NULL;
   int n = -1;
   if (sqlite3_prepare_v2(s_db.db, "SELECT COUNT(*) FROM summary_nodes WHERE conversation_id = ?",
                          -1, &st, NULL) == SQLITE_OK) {
      sqlite3_bind_int64(st, 1, conv);
      if (sqlite3_step(st) == SQLITE_ROW) {
         n = sqlite3_column_int(st, 0);
      }
   }
   sqlite3_finalize(st);
   return n;
}

/* Node @p id as it was saved: its text, and what replaced it (0: none). */
static void assert_node(int64_t id, const char *text, int64_t superseded_by) {
   summary_node_t n;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, summary_node_get(id, &n));
   TEST_ASSERT_EQUAL_STRING(text, n.summary_text);
   TEST_ASSERT_EQUAL_INT64(superseded_by, n.superseded_by);
   summary_node_free(&n);
}

/* The conversation's stack: two leaves, oldest first, with these texts; their
 * ids into @p ids. */
static void assert_texts(int64_t conv, const char *a, const char *b, int64_t ids[2]) {
   summary_node_t *stack = NULL;
   int n = 0;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, summary_node_active_stack(conv, &stack, &n));
   TEST_ASSERT_EQUAL_INT(2, n);
   TEST_ASSERT_EQUAL_STRING(a, stack[0].summary_text);
   TEST_ASSERT_EQUAL_STRING(b, stack[1].summary_text);
   ids[0] = stack[0].id;
   ids[1] = stack[1].id;
   summary_nodes_free(stack, n);
}

/* New nodes in the stack; the old ones stay as they were, each replaced by
 * the new one made from it. */
static void test_every_summary_is_replaced_together(void) {
   int64_t nodes[2];
   int64_t mark = 0;
   int64_t ids[6];
   const int64_t conv = compacted(alice_id, nodes, &mark, ids);
   conv_compaction_save_t lf[] = { leaf("new one", ids[0], ids[1]),
                                   leaf("new two", ids[2], ids[3]) };
   lf[1].level = 1;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS,
                         conv_db_resummarize(conv, alice_id, mark, lf, 2, NULL, 0));
   int64_t made[2];
   assert_texts(conv, "new one", "new two", made);
   TEST_ASSERT_TRUE(made[0] > nodes[1]);
   assert_node(nodes[0], "old one", made[0]);
   assert_node(nodes[1], "old two", made[1]);
   summary_node_t n;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, summary_node_get(made[1], &n));
   TEST_ASSERT_EQUAL_INT(1, n.level);
   TEST_ASSERT_EQUAL_INT(0, n.depth);
   TEST_ASSERT_EQUAL_INT64(ids[2], n.msg_id_start);
   TEST_ASSERT_EQUAL_INT64(ids[3], n.msg_id_end);
   summary_node_free(&n);
   /* The new node lists the old one as replaced. */
   summary_node_info_t replaced[4];
   int k = 0;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, summary_node_replaced(made[1], replaced, 4, &k));
   TEST_ASSERT_EQUAL_INT(1, k);
   TEST_ASSERT_EQUAL_INT64(nodes[1], replaced[0].id);
   /* The watermark stays. */
   conversation_t c;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_get(conv, alice_id, &c));
   TEST_ASSERT_EQUAL_INT64(mark, c.context_watermark_msg_id);
   /* Reasoning replayed after the old summary is left behind: the floor is
    * past every row the conversation has. */
   int64_t newest = 0;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_get_max_msg_id(conv, alice_id, &newest));
   conv_sync_point_t sp;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_sync_point_get(conv, alice_id, &sp));
   TEST_ASSERT_EQUAL_INT64(newest, sp.floor);
}

/* Leaves not planned from its stack (one of its nodes ends where none does)
 * write nothing. */
static void test_leaves_not_of_its_stack_write_nothing(void) {
   int64_t nodes[2];
   int64_t mark = 0;
   int64_t ids[6];
   const int64_t conv = compacted(alice_id, nodes, &mark, ids);
   const conv_compaction_save_t lf[] = { leaf("new one", ids[0], ids[2]),
                                         leaf("new two", ids[3], ids[3]) };
   TEST_ASSERT_EQUAL_INT(AUTH_DB_NOT_FOUND,
                         conv_db_resummarize(conv, alice_id, mark, lf, 2, NULL, 0));
   int64_t stack[2];
   assert_texts(conv, "old one", "old two", stack);
   TEST_ASSERT_EQUAL_INT(2, node_count(conv));
}

/* Another user's conversation, or one compacted since it was read: nothing. */
static void test_owner_and_watermark_are_checked(void) {
   int64_t nodes[2];
   int64_t mark = 0;
   int64_t ids[6];
   const int64_t conv = compacted(alice_id, nodes, &mark, ids);
   const conv_compaction_save_t lf[] = { leaf("new one", ids[0], ids[1]),
                                         leaf("new two", ids[2], ids[3]) };
   TEST_ASSERT_EQUAL_INT(AUTH_DB_NOT_FOUND,
                         conv_db_resummarize(conv, bob_id, mark, lf, 2, NULL, 0));
   TEST_ASSERT_EQUAL_INT(AUTH_DB_NOT_FOUND,
                         conv_db_resummarize(conv, alice_id, mark - 1, lf, 2, NULL, 0));
   int64_t stack[2];
   assert_texts(conv, "old one", "old two", stack);
   TEST_ASSERT_EQUAL_INT(2, node_count(conv));
   const conv_compaction_save_t empty[] = { leaf("", ids[0], ids[3]) };
   TEST_ASSERT_EQUAL_INT(AUTH_DB_INVALID,
                         conv_db_resummarize(conv, alice_id, mark, empty, 1, NULL, 0));
}

/* A node of rows @p first..@p last, as an older release or v121 left it. */
static int64_t raw_node(int64_t conv, int64_t first, int64_t last) {
   sqlite3_stmt *st = NULL;
   TEST_ASSERT_EQUAL_INT(SQLITE_OK,
                         sqlite3_prepare_v2(s_db.db,
                                            "INSERT INTO summary_nodes (conversation_id, depth, "
                                            "msg_id_start, msg_id_end, level, summary_text, "
                                            "token_count, created_at) VALUES (?, 0, ?, ?, 0, "
                                            "'old', 1, 0)",
                                            -1, &st, NULL));
   sqlite3_bind_int64(st, 1, conv);
   sqlite3_bind_int64(st, 2, first);
   sqlite3_bind_int64(st, 3, last);
   TEST_ASSERT_EQUAL_INT(SQLITE_DONE, sqlite3_step(st));
   sqlite3_finalize(st);
   return sqlite3_last_insert_rowid(s_db.db);
}

static void raw_exec(const char *sql, int64_t a, int64_t b) {
   sqlite3_stmt *st = NULL;
   TEST_ASSERT_EQUAL_INT(SQLITE_OK, sqlite3_prepare_v2(s_db.db, sql, -1, &st, NULL));
   sqlite3_bind_int64(st, 1, a);
   sqlite3_bind_int64(st, 2, b);
   TEST_ASSERT_EQUAL_INT(SQLITE_DONE, sqlite3_step(st));
   sqlite3_finalize(st);
}

/* Conversation @p conv's stack of one, as v121 left it: @p active, its range
 * from @p start, replacing the others, the watermark at its end. */
static void as_v121(int64_t conv, int64_t active, int64_t start, int64_t watermark) {
   raw_exec("UPDATE summary_nodes SET superseded_by = ?1 WHERE conversation_id = ?2 AND id != ?1",
            active, conv);
   raw_exec("UPDATE summary_nodes SET depth = 1, msg_id_start = ?2 WHERE id = ?1", active, start);
   raw_exec("UPDATE conversations SET context_watermark_msg_id = ?2 WHERE id = ?1", conv,
            watermark);
}

static void assert_leaf(const summary_leaf_t *leaf, int64_t node, int64_t first, int64_t last) {
   TEST_ASSERT_EQUAL_INT64(node, leaf->node_id);
   TEST_ASSERT_EQUAL_INT64(first, leaf->first);
   TEST_ASSERT_EQUAL_INT64(last, leaf->last);
}

/* Summaries that each covered the conversation from its start (ranges that
 * repeat, the newest by id not the one at the watermark): one leaf over the
 * active node's whole range; the nodes it replaced stay replaced by it. */
static void test_a_cumulative_chain_is_one_leaf(void) {
   int64_t conv = 0;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_create(alice_id, "c", &conv));
   int64_t ids[6];
   for (int i = 0; i < 6; i++) {
      ids[i] = add_msg(conv, alice_id, i % 2 ? "assistant" : "user", "text");
   }
   const int64_t a = raw_node(conv, ids[0], ids[1]);
   const int64_t active = raw_node(conv, ids[0], ids[5]);
   const int64_t later = raw_node(conv, ids[0], ids[3]);
   as_v121(conv, active, ids[0], ids[5]);

   summary_leaf_t leaves[8];
   int n = 0;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, summary_node_leaves(conv, leaves, 8, &n));
   TEST_ASSERT_EQUAL_INT(1, n);
   assert_leaf(&leaves[0], active, ids[0], ids[5]);
   /* Bounded by the leaves it makes, not by the nodes they come from. */
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, summary_node_leaves(conv, leaves, 1, &n));
   TEST_ASSERT_EQUAL_INT(1, n);

   conv_compaction_save_t lf[] = { leaf("whole", ids[0], ids[5]) };
   lf[0].depth = leaves[0].depth;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS,
                         conv_db_resummarize(conv, alice_id, ids[5], lf, 1, NULL, 0));
   /* The old nodes stay as they were, the active one replaced by the new. */
   assert_node(a, "old", active);
   assert_node(later, "old", active);
   summary_node_t *stack = NULL;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, summary_node_active_stack(conv, &stack, &n));
   TEST_ASSERT_EQUAL_INT(1, n);
   TEST_ASSERT_EQUAL_STRING("whole", stack[0].summary_text);
   TEST_ASSERT_EQUAL_INT(1, stack[0].depth);
   assert_node(active, "old", stack[0].id);
   summary_nodes_free(stack, n);
   /* Planned again: the same leaf. */
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, summary_node_leaves(conv, leaves, 8, &n));
   TEST_ASSERT_EQUAL_INT(1, n);
   assert_leaf(&leaves[0], active, ids[0], ids[5]);
   TEST_ASSERT_EQUAL_INT(1, leaves[0].depth);
}

/* Compactions of their own ranges, the newest standing for them all (as v121
 * left them): one leaf per node, the newest's from past the one before; once
 * written, each is in the stack. */
static void test_nodes_that_follow_one_another_are_a_leaf_each(void) {
   int64_t conv = 0;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_create(alice_id, "c", &conv));
   int64_t ids[6];
   for (int i = 0; i < 6; i++) {
      ids[i] = add_msg(conv, alice_id, i % 2 ? "assistant" : "user", "text");
   }
   const int64_t n1 = raw_node(conv, ids[0], ids[1]);
   const int64_t n2 = raw_node(conv, ids[2], ids[3]);
   const int64_t n3 = raw_node(conv, ids[4], ids[5]);
   as_v121(conv, n3, ids[0], ids[5]);

   summary_leaf_t leaves[8];
   int n = 0;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, summary_node_leaves(conv, leaves, 8, &n));
   TEST_ASSERT_EQUAL_INT(3, n);
   assert_leaf(&leaves[0], n1, ids[0], ids[1]);
   assert_leaf(&leaves[1], n2, ids[2], ids[3]);
   assert_leaf(&leaves[2], n3, ids[3] + 1, ids[5]);
   /* Past its room: none. */
   TEST_ASSERT_EQUAL_INT(AUTH_DB_INVALID, summary_node_leaves(conv, leaves, 2, &n));

   const conv_compaction_save_t lf[] = { leaf("one", ids[0], ids[1]), leaf("two", ids[2], ids[3]),
                                         leaf("three", ids[4], ids[5]) };
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS,
                         conv_db_resummarize(conv, alice_id, ids[5], lf, 3, NULL, 0));
   summary_node_t *stack = NULL;
   int k = 0;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, summary_node_active_stack(conv, &stack, &k));
   TEST_ASSERT_EQUAL_INT(3, k);
   for (int i = 0; i < k; i++) {
      TEST_ASSERT_TRUE(stack[i].id > n3);
      TEST_ASSERT_EQUAL_STRING(lf[i].summary, stack[i].summary_text);
      TEST_ASSERT_EQUAL_INT64(lf[i].first_id, stack[i].msg_id_start);
      TEST_ASSERT_EQUAL_INT64(lf[i].last_id, stack[i].msg_id_end);
      TEST_ASSERT_EQUAL_INT(0, stack[i].depth);
   }
   /* The node that stood for all three is replaced by the leaf holding its
    * end; those it replaced stay its own. */
   assert_node(n1, "old", n3);
   assert_node(n2, "old", n3);
   assert_node(n3, "old", stack[2].id);
   /* Planned again: the new leaves, each as it is. */
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, summary_node_leaves(conv, leaves, 8, &n));
   TEST_ASSERT_EQUAL_INT(3, n);
   for (int i = 0; i < 3; i++) {
      assert_leaf(&leaves[i], stack[i].id, lf[i].first_id, lf[i].last_id);
      TEST_ASSERT_EQUAL_INT(0, leaves[i].depth);
   }
   summary_nodes_free(stack, k);
}

/* Leaves a compaction made since (none replaced): a leaf each, as they are. */
static void test_leaves_are_rebuilt_as_they_are(void) {
   int64_t nodes[2];
   int64_t mark = 0;
   int64_t ids[6];
   const int64_t conv = compacted(alice_id, nodes, &mark, ids);
   summary_leaf_t leaves[8];
   int n = 0;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, summary_node_leaves(conv, leaves, 8, &n));
   TEST_ASSERT_EQUAL_INT(2, n);
   assert_leaf(&leaves[0], nodes[0], ids[0], ids[1]);
   assert_leaf(&leaves[1], nodes[1], ids[2], ids[3]);
}

/* A conversation of @p user with @p n leaves of two rows each (@p ids: 2n
 * rows, @p nodes: n). */
static int64_t with_leaves(int user, int n, int64_t *ids, int64_t *nodes) {
   int64_t conv = 0;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_create(user, "c", &conv));
   for (int i = 0; i < 2 * n; i++) {
      ids[i] = add_msg(conv, user, i % 2 ? "assistant" : "user", "text");
   }
   for (int i = 0; i < n; i++) {
      compact(conv, user, ids[2 * i], ids[2 * i + 1], "leaf");
      summary_node_t node;
      TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, newest_node(conv, &node));
      nodes[i] = node.id;
      summary_node_free(&node);
   }
   return conv;
}

static int64_t watermark_of(int64_t conv, int user) {
   conversation_t c;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_get(conv, user, &c));
   const int64_t mark = c.context_watermark_msg_id;
   return mark;
}

/* A turn's leaf and the node condensed over it and the three before it are
 * saved together (the children linked to it), or nothing is. */
static void test_a_leaf_and_its_condensed_node_save_together(void) {
   int64_t ids[10];
   int64_t nodes[5];
   const int64_t conv = with_leaves(alice_id, 3, ids, nodes);
   for (int i = 6; i < 10; i++) {
      ids[i] = add_msg(conv, alice_id, i % 2 ? "assistant" : "user", "text");
   }
   /* The trigger refuses a condensed node: the leaf before it goes too. */
   TEST_ASSERT_EQUAL_INT(SQLITE_OK,
                         sqlite3_exec(s_db.db,
                                      "CREATE TRIGGER no_condense BEFORE INSERT ON summary_nodes "
                                      "WHEN NEW.depth > 0 BEGIN SELECT RAISE(ABORT, 'no'); END",
                                      NULL, NULL, NULL));
   const conv_compaction_save_t cps[] = {
      { .summary = "leaf", .first_id = ids[6], .last_id = ids[7] },
      { .summary = "condensed", .first_id = ids[0], .last_id = ids[7], .depth = 1 },
   };
   const conv_turn_save_t save = { .compactions = cps, .n_compactions = 2 };
   TEST_ASSERT_NOT_EQUAL(AUTH_DB_SUCCESS, conv_db_save_turn(conv, alice_id, &save, NULL));
   TEST_ASSERT_EQUAL_INT64(ids[5], watermark_of(conv, alice_id));
   summary_node_t *stack = NULL;
   int n = 0;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, summary_node_active_stack(conv, &stack, &n));
   TEST_ASSERT_EQUAL_INT(3, n);
   summary_nodes_free(stack, n);

   TEST_ASSERT_EQUAL_INT(SQLITE_OK,
                         sqlite3_exec(s_db.db, "DROP TRIGGER no_condense", NULL, NULL, NULL));
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_save_turn(conv, alice_id, &save, NULL));
   TEST_ASSERT_EQUAL_INT64(ids[7], watermark_of(conv, alice_id));
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, summary_node_active_stack(conv, &stack, &n));
   TEST_ASSERT_EQUAL_INT(1, n);
   TEST_ASSERT_EQUAL_STRING("condensed", stack[0].summary_text);
   TEST_ASSERT_EQUAL_INT(1, stack[0].depth);
   TEST_ASSERT_EQUAL_INT64(ids[0], stack[0].msg_id_start);
   TEST_ASSERT_EQUAL_INT64(ids[7], stack[0].msg_id_end);
   summary_node_info_t replaced[8];
   int k = 0;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, summary_node_replaced(stack[0].id, replaced, 8, &k));
   TEST_ASSERT_EQUAL_INT(4, k);
   TEST_ASSERT_EQUAL_INT64(nodes[0], replaced[0].id);
   TEST_ASSERT_EQUAL_INT64(ids[6], replaced[3].msg_id_start);
   summary_nodes_free(stack, n);
}

/* A condensed stack rebuilt: its leaves, condensed again over the new leaves
 * when given, all in one write; the old condensed node stays, replaced by the
 * new leaf holding its end, its children still its own. */
static void test_a_condensed_stack_rebuilds_its_leaves_then_condenses(void) {
   int64_t ids[8];
   int64_t nodes[4];
   const int64_t conv = with_leaves(alice_id, 4, ids, nodes);
   const conv_compaction_save_t old = { .summary = "old condensed",
                                        .first_id = ids[0],
                                        .last_id = ids[7],
                                        .depth = 1 };
   const conv_turn_save_t save = { .compactions = &old, .n_compactions = 1 };
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_save_turn(conv, alice_id, &save, NULL));
   summary_node_t latest;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, newest_node(conv, &latest));
   const int64_t old_id = latest.id;
   summary_node_free(&latest);

   summary_leaf_t leaves[8];
   int n = 0;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, summary_node_leaves(conv, leaves, 8, &n));
   TEST_ASSERT_EQUAL_INT(4, n);
   for (int i = 0; i < 4; i++) {
      assert_leaf(&leaves[i], nodes[i], ids[2 * i], ids[2 * i + 1]);
      TEST_ASSERT_EQUAL_INT(0, leaves[i].depth);
   }
   conv_compaction_save_t lf[4];
   for (int i = 0; i < 4; i++) {
      lf[i] = leaf("new leaf", ids[2 * i], ids[2 * i + 1]);
   }
   const conv_compaction_save_t made = { .summary = "new condensed",
                                         .first_id = ids[0],
                                         .last_id = ids[7],
                                         .depth = 1 };
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS,
                         conv_db_resummarize(conv, alice_id, ids[7], lf, 4, &made, 1));
   summary_node_t *stack = NULL;
   int k = 0;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, summary_node_active_stack(conv, &stack, &k));
   TEST_ASSERT_EQUAL_INT(1, k);
   TEST_ASSERT_EQUAL_STRING("new condensed", stack[0].summary_text);
   TEST_ASSERT_EQUAL_INT(1, stack[0].depth);
   summary_node_info_t replaced[8];
   int r = 0;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, summary_node_replaced(stack[0].id, replaced, 8, &r));
   TEST_ASSERT_EQUAL_INT(4, r);
   for (int i = 0; i < 4; i++) {
      summary_node_t node;
      TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, summary_node_get(replaced[i].id, &node));
      TEST_ASSERT_EQUAL_STRING("new leaf", node.summary_text);
      TEST_ASSERT_EQUAL_INT(0, node.depth);
      TEST_ASSERT_EQUAL_INT64(ids[2 * i], node.msg_id_start);
      summary_node_free(&node);
      assert_node(nodes[i], "leaf", old_id);
   }
   assert_node(old_id, "old condensed", replaced[3].id);
   /* The leaf the wider old node points at lists it as nothing it replaced. */
   summary_node_info_t none[2];
   int z = -1;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, summary_node_replaced(replaced[3].id, none, 2, &z));
   TEST_ASSERT_EQUAL_INT(0, z);
   summary_nodes_free(stack, k);

   /* Rebuilt again with nothing to condense: the four leaves are the stack. */
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, summary_node_leaves(conv, leaves, 8, &n));
   TEST_ASSERT_EQUAL_INT(4, n);
   for (int i = 0; i < 4; i++) {
      assert_leaf(&leaves[i], replaced[i].id, ids[2 * i], ids[2 * i + 1]);
   }
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS,
                         conv_db_resummarize(conv, alice_id, ids[7], lf, 4, NULL, 0));
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, summary_node_active_stack(conv, &stack, &k));
   TEST_ASSERT_EQUAL_INT(4, k);
   TEST_ASSERT_EQUAL_INT(14, node_count(conv));
   summary_nodes_free(stack, k);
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
   RUN_TEST(test_leaves_not_of_its_stack_write_nothing);
   RUN_TEST(test_owner_and_watermark_are_checked);
   RUN_TEST(test_a_cumulative_chain_is_one_leaf);
   RUN_TEST(test_nodes_that_follow_one_another_are_a_leaf_each);
   RUN_TEST(test_leaves_are_rebuilt_as_they_are);
   RUN_TEST(test_a_leaf_and_its_condensed_node_save_together);
   RUN_TEST(test_a_condensed_stack_rebuilds_its_leaves_then_condenses);
   RUN_TEST(test_owner_of_a_conversation);
   return UNITY_END();
}
