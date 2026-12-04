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
 * Forgetting one fact (memory_db_fact_forget): what goes with it (the facts
 * in its words, current or not, with what was merged into each), how the
 * chains it leaves are settled, and the close facts it reports.
 */

#define AUTH_DB_INTERNAL_ALLOWED

#include <sqlite3.h>
#include <stdio.h>
#include <string.h>

#include "auth/auth_db_internal.h"
#include "memory/memory_db.h"
#include "memory/memory_forgotten.h"
#include "test_memory_provenance_fixture.h"
#include "unity.h"

static void set_embedded(int64_t id) {
   char sql[96];
   snprintf(sql, sizeof(sql), "UPDATE memory_facts SET embedding = zeroblob(16) WHERE id = %lld;",
            (long long)id);
   q_exec(sql);
}

static int64_t fact_count(int64_t id) {
   char sql[96];
   snprintf(sql, sizeof(sql), "SELECT COUNT(*) FROM memory_facts WHERE id = %lld", (long long)id);
   return q_int(sql);
}

/* What @p id is superseded by (0: current), -1 when it is gone. */
static int64_t sup(int64_t id) {
   char sql[128];
   snprintf(sql, sizeof(sql), "SELECT COALESCE(superseded_by, 0) FROM memory_facts WHERE id = %lld",
            (long long)id);
   return q_int(sql);
}

static void band_set(int i, int64_t id, float score) {
   g_stub_band_ids[i] = id;
   g_stub_band_scores[i] = score;
   if (g_stub_band_n <= i) {
      g_stub_band_n = i + 1;
   }
}

static void band_clear(void) {
   g_stub_band_n = 0;
   memset(g_stub_band_keys, 0, sizeof(g_stub_band_keys));
   g_stub_embeddings = false;
}

static int64_t fact(const char *text) {
   int64_t id = 0;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_fact_create(1, text, 0.9f, "explicit", NULL, &id));
   return id;
}

static void make_gloss(int64_t id) {
   char sql[96];
   snprintf(sql, sizeof(sql), "UPDATE memory_facts SET note_doc_id = 7 WHERE id = %lld;",
            (long long)id);
   q_exec(sql);
}

/* A restatement from a batch said before the forget is refused even while a
 * live fact says it (a reworded copy the forget left for the user, or the
 * value learned again since): every record is checked. */
void test_forgotten_checked_with_a_live_copy(void) {
   int64_t f = fact("User's favorite colors are blue and orange");
   memory_db_fact_forget(f, 1, NULL);
   (void)fact("User's favorite colors are blue and orange");
   const char *text = "User's favorite colors are blue and orange";
   g_stub_embeddings = true;
   memory_forgotten_list_t list;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_forgotten_load(1, 10, 100, 0, &list));
   memory_forgotten_prepare(&list);
   TEST_ASSERT_TRUE(memory_forgotten_names(&list, text));
   TEST_ASSERT_TRUE(memory_forgotten_near(&list, text));
   memory_forgotten_free(&list);
   g_stub_embeddings = false;
}

/* Forgetting a fact takes every current fact in the same words (case, spacing
 * and a full stop aside) with what was merged into it, each recorded as
 * forgotten.  Other wording stays, and so do a note's gloss and another
 * user's fact. */
void test_forget_takes_copies_in_the_same_words(void) {
   int64_t theirs = 0;
   const int64_t a = fact("User hates blueberries");
   const int64_t b = fact("user hates  Blueberries.");
   const int64_t d = fact("User dislikes blueberries");
   const int64_t other = fact("User hates blueberry muffins");
   const int64_t gloss = fact("User hates Blueberries");
   memory_db_fact_create(2, "User hates blueberries", 0.9f, "explicit", NULL, &theirs);
   make_gloss(gloss);
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_fact_merge(d, b, 1));

   memory_forget_result_t fr;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_fact_forget(a, 1, &fr));
   TEST_ASSERT_EQUAL_INT(1, fr.copies);
   TEST_ASSERT_EQUAL_INT64(b, fr.copy_ids[0]);
   TEST_ASSERT_EQUAL_INT(1, fr.merged);
   TEST_ASSERT_EQUAL_INT64(0, fact_count(a));
   TEST_ASSERT_EQUAL_INT64(0, fact_count(b));
   TEST_ASSERT_EQUAL_INT64(0, fact_count(d));
   TEST_ASSERT_EQUAL_INT64(1, fact_count(other));
   TEST_ASSERT_EQUAL_INT64(1, fact_count(gloss));
   TEST_ASSERT_EQUAL_INT64(1, fact_count(theirs));
   TEST_ASSERT_EQUAL_INT64(3, q_int("SELECT COUNT(*) FROM memory_forgotten WHERE user_id = 1"));
   TEST_ASSERT_EQUAL_INT64(0, q_int("SELECT COUNT(*) FROM memory_forgotten WHERE user_id = 2"));
}

/* Closeness never takes a fact: a reworded copy and a changed value (each
 * scoring above what a true rewording does) stay, reported as close for the
 * user to judge. */
void test_forget_leaves_close_wording_to_be_judged(void) {
   const int64_t a = fact("User's phone number is 555-0142");
   const int64_t reworded = fact("User can be reached at 555-0142");
   const int64_t changed = fact("User's phone number is 555-0143");
   set_embedded(a);
   g_stub_embeddings = true;
   band_set(0, a, 1.0f);
   band_set(1, changed, 0.967f);
   band_set(2, reworded, 0.952f);

   memory_forget_result_t fr;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_fact_forget(a, 1, &fr));
   band_clear();
   TEST_ASSERT_EQUAL_INT(0, fr.copies);
   TEST_ASSERT_EQUAL_INT64(1, fact_count(reworded));
   TEST_ASSERT_EQUAL_INT64(1, fact_count(changed));
   TEST_ASSERT_EQUAL_INT(2, fr.near);
   TEST_ASSERT_EQUAL_INT64(changed, fr.near_ids[0]);
   TEST_ASSERT_EQUAL_INT64(reworded, fr.near_ids[1]);
   TEST_ASSERT_EQUAL_INT(0, fr.near_more);
}

/* A forget reports the close facts it kept, nearest first, as many as one
 * band scan returns (the fact itself takes no place in it), and counts the
 * rest of the band. */
void test_forget_reports_close_facts_nearest_first(void) {
   enum {
      CLOSE = 14
   };
   const int64_t a = fact("User's dog is called Rex");
   int64_t close[CLOSE];
   for (int i = 0; i < CLOSE; i++) {
      char text[64];
      snprintf(text, sizeof(text), "User's dog likes toy %d", i);
      close[i] = fact(text);
   }
   set_embedded(a);
   g_stub_embeddings = true;
   band_set(0, a, 1.0f);
   for (int i = 0; i < CLOSE; i++) {
      band_set(i + 1, close[i], 0.95f - 0.01f * (float)i);
   }

   memory_forget_result_t fr;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_fact_forget(a, 1, &fr));
   band_clear();
   const int shown = MEMORY_FORGET_NEAR_MAX;
   TEST_ASSERT_EQUAL_INT(shown, fr.near);
   for (int i = 0; i < shown; i++) {
      TEST_ASSERT_EQUAL_INT64(close[i], fr.near_ids[i]);
      TEST_ASSERT_EQUAL_INT64(1, fact_count(close[i]));
   }
   TEST_ASSERT_EQUAL_INT(CLOSE - shown, fr.near_more);
}

/* A copy in the same words goes as a copy even where its embedding is only
 * close, and is never reported as close; a note's gloss is never reported. */
void test_forget_reports_no_gloss_nor_what_went(void) {
   const int64_t a = fact("User's cat is called Tom");
   const int64_t same = fact("user's cat is called tom");
   const int64_t gloss = fact("Note about Tom the cat");
   const int64_t kept = fact("User's cat sleeps on the sofa");
   make_gloss(gloss);
   set_embedded(a);
   g_stub_embeddings = true;
   band_set(0, a, 1.0f);
   band_set(1, gloss, 0.94f);
   band_set(2, same, 0.90f);
   band_set(3, kept, 0.80f);

   int merged = 0, copies = 0, back = 0;
   int64_t first = 0;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_fact_forget_preview(&a, 1, 1, &merged, &copies, &back, &first));
   TEST_ASSERT_EQUAL_INT(1, copies);
   memory_forget_result_t fr;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_fact_forget(a, 1, &fr));
   band_clear();
   TEST_ASSERT_EQUAL_INT(copies, fr.copies);
   TEST_ASSERT_EQUAL_INT(1, fr.near);
   TEST_ASSERT_EQUAL_INT64(kept, fr.near_ids[0]);
   TEST_ASSERT_EQUAL_INT64(1, fact_count(gloss));
}

/* A fact merged into a keeper in the same words: the keeper says it too, so
 * it goes with its whole tree, counted once (the keeper a copy, its other
 * duplicates merged), and the preview says the same before. */
void test_forget_a_merged_child_takes_its_keeper(void) {
   const int64_t keeper = fact("User hates blueberries");
   const int64_t child = fact("user hates blueberries");
   const int64_t other = fact("User can't stand blueberries");
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_fact_merge(child, keeper, 1));
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_fact_merge(other, keeper, 1));

   int merged = 0, copies = 0, back = 0;
   int64_t first = 0;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_fact_forget_preview(&child, 1, 1, &merged,
                                                                          &copies, &back, &first));
   TEST_ASSERT_EQUAL_INT(1, copies);
   TEST_ASSERT_EQUAL_INT(1, merged);
   memory_forget_result_t fr;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_fact_forget(child, 1, &fr));
   TEST_ASSERT_EQUAL_INT(1, fr.copies);
   TEST_ASSERT_EQUAL_INT64(keeper, fr.copy_ids[0]);
   TEST_ASSERT_EQUAL_INT(1, fr.merged);
   TEST_ASSERT_EQUAL_INT64(0, fact_count(keeper));
   TEST_ASSERT_EQUAL_INT64(0, fact_count(child));
   TEST_ASSERT_EQUAL_INT64(0, fact_count(other));
   TEST_ASSERT_EQUAL_INT64(3, q_int("SELECT COUNT(*) FROM memory_forgotten WHERE user_id = 1"));
}

/* Child and keeper named together, in either order: what the call names is
 * its own, neither copy nor duplicate, and the preview counts nothing twice. */
void test_forget_named_together_counts_each_once(void) {
   for (int order = 0; order < 2; order++) {
      const int64_t keeper = fact("User hates okra");
      const int64_t child = fact("user hates okra");
      TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_fact_merge(child, keeper, 1));
      const int64_t named[2] = { order ? keeper : child, order ? child : keeper };
      int merged = 0, copies = 0, back = 0;
      int64_t first = 0;
      TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_fact_forget_preview(
                                                   named, 2, 1, &merged, &copies, &back, &first));
      TEST_ASSERT_EQUAL_INT(0, copies);
      TEST_ASSERT_EQUAL_INT(0, merged);
      memory_forget_result_t fr;
      TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                            memory_db_fact_forget_named(named[0], named, 2, 1, &fr));
      TEST_ASSERT_EQUAL_INT(0, fr.copies);
      TEST_ASSERT_EQUAL_INT(0, fr.merged);
      TEST_ASSERT_EQUAL_INT64(0, fact_count(keeper));
      TEST_ASSERT_EQUAL_INT64(0, fact_count(child));
   }
}

/* Two named copies of each other: the preview counts no copy (each is the
 * other's own), where adding up one preview per id would count two. */
void test_forget_preview_of_two_copies_counts_none(void) {
   const int64_t a = fact("User's locker is 12");
   const int64_t b = fact("user's locker is 12");
   const int64_t both[2] = { a, b };
   int merged = 0, copies = 0, back = 0;
   int64_t first = 0;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_fact_forget_preview(both, 2, 1, &merged,
                                                                          &copies, &back, &first));
   TEST_ASSERT_EQUAL_INT(0, copies);
   TEST_ASSERT_EQUAL_INT(0, merged);
}

/* "blue" B1, replaced by "red" R, replaced by "blue" B2: forgetting B2 takes
 * B1 too (an older value in the same words, which would come back when R is
 * forgotten), with what was merged into it.  R is current again.  What B1
 * had replaced passes to R, still an older value; a relation B1 closed is
 * closed by R; the record's rows naming B1 go. */
void test_forget_takes_an_older_value_in_the_same_words(void) {
   const int64_t b0 = fact("User's favorite color is green");
   const int64_t b1 = fact("User's favorite color is blue");
   const int64_t dup = fact("User likes blue best");
   const int64_t r = fact("User's favorite color is red");
   const int64_t b2 = fact("user's favorite color is blue.");
   char sql[512];
   snprintf(sql, sizeof(sql),
            "INSERT INTO memory_relations (id, user_id, subject_entity_id, relation, object_name, "
            "fact_id) VALUES (901, 1, 0, 'favorite_color', 'green', %lld);",
            (long long)b0);
   q_exec(sql);
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_fact_merge(dup, b1, 1));
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_fact_replace(b0, b1, 1));
   TEST_ASSERT_EQUAL_INT64(b1, q_int("SELECT closed_by_fact_id FROM memory_relations WHERE "
                                     "id = 901"));
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_fact_replace(b1, r, 1));
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_fact_replace(r, b2, 1));
   q_exec("INSERT INTO memory_consolidation_batches (id, user_id, path, stop, created_at) "
          "VALUES (77, 1, 'agent', 'done', 1);");
   snprintf(sql, sizeof(sql),
            "INSERT INTO memory_consolidation_ops (batch_id, user_id, seq, op, fact_id, "
            "other_fact_id, text, created_at) VALUES (77, 1, 1, 'replaced', %lld, %lld, "
            "'User''s favorite color is blue', 1);",
            (long long)b1, (long long)r);
   q_exec(sql);

   memory_forget_result_t fr;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_fact_forget(b2, 1, &fr));
   TEST_ASSERT_EQUAL_INT64(-1, sup(b2));
   TEST_ASSERT_EQUAL_INT64(-1, sup(b1));
   TEST_ASSERT_EQUAL_INT64(-1, sup(dup));
   TEST_ASSERT_EQUAL_INT(1, fr.copies);
   TEST_ASSERT_EQUAL_INT64(b1, fr.copy_ids[0]);
   TEST_ASSERT_EQUAL_INT(1, fr.merged);
   TEST_ASSERT_EQUAL_INT64(0, sup(r)); /* current again */
   TEST_ASSERT_EQUAL_INT(1, fr.restored);
   TEST_ASSERT_EQUAL_INT64(r, fr.restored_ids[0]);
   TEST_ASSERT_EQUAL_INT64(r, sup(b0)); /* still an older value, now R's */
   snprintf(sql, sizeof(sql), "SELECT superseded_kind FROM memory_facts WHERE id = %lld",
            (long long)b0);
   TEST_ASSERT_EQUAL_INT64(MEMORY_SUPERSEDED_REPLACED, q_int(sql));
   TEST_ASSERT_EQUAL_INT64(r, q_int("SELECT closed_by_fact_id FROM memory_relations WHERE "
                                    "id = 901"));
   TEST_ASSERT_EQUAL_INT64(0, q_int("SELECT COUNT(*) FROM memory_consolidation_ops WHERE "
                                    "batch_id = 77"));
   TEST_ASSERT_EQUAL_INT64(3, q_int("SELECT COUNT(*) FROM memory_forgotten WHERE user_id = 1"));
}

/* The most facts one forget takes (FORGET_TREE_MAX in memory_db_forget.c). */
#define TEST_FORGET_TREE_MAX 512

/* A and B in the same words; C, other words, merged into B; D a live fact in
 * C's words; all about a boat of @p color.  Ids into @p out (A, B, C, D). */
static void words_through_a_merge(const char *color, int64_t *out) {
   const char *const forms[4] = { "User's boat is %s", "user's boat is %s.", "User owns a %s boat",
                                  "user owns a  %s boat" };
   for (int i = 0; i < 4; i++) {
      char text[64];
      snprintf(text, sizeof(text), forms[i], color);
      out[i] = fact(text);
   }
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_fact_merge(out[2], out[1], 1));
}

/* Every fact that goes takes the facts in its words: forgetting A takes B (a
 * copy), C (merged into B) and D (a copy of C's words, merged into nothing),
 * each recorded as forgotten; the preview counts the same before. */
void test_forget_follows_words_through_what_goes(void) {
   int64_t f[4];
   words_through_a_merge("blue", f);
   const int64_t other = fact("User's boat is called Wren");
   int merged = 0, copies = 0, back = 0;
   int64_t first = 0;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_fact_forget_preview(f, 1, 1, &merged, &copies, &back, &first));
   TEST_ASSERT_EQUAL_INT(2, copies);
   TEST_ASSERT_EQUAL_INT(1, merged);
   memory_forget_result_t fr;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_fact_forget(f[0], 1, &fr));
   TEST_ASSERT_EQUAL_INT(2, fr.copies);
   TEST_ASSERT_EQUAL_INT64(f[1], fr.copy_ids[0]);
   TEST_ASSERT_EQUAL_INT64(f[3], fr.copy_ids[1]);
   TEST_ASSERT_EQUAL_INT(1, fr.merged);
   for (int i = 0; i < 4; i++) {
      TEST_ASSERT_EQUAL_INT64(0, fact_count(f[i]));
   }
   TEST_ASSERT_EQUAL_INT64(1, fact_count(other));
   TEST_ASSERT_EQUAL_INT64(4, q_int("SELECT COUNT(*) FROM memory_forgotten WHERE user_id = 1"));
}

/* A call naming A and C forgets the same facts with the same counts whichever
 * it names first: the preview of both, and one forget per id as the memory
 * tool makes them (an id an earlier one took is skipped). */
void test_forget_named_in_either_order_takes_the_same(void) {
   for (int order = 0; order < 2; order++) {
      int64_t f[4];
      words_through_a_merge(order ? "green" : "blue", f);
      const int64_t named[2] = { order ? f[2] : f[0], order ? f[0] : f[2] };
      int merged = 0, copies = 0, back = 0;
      int64_t first = 0;
      TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_fact_forget_preview(
                                                   named, 2, 1, &merged, &copies, &back, &first));
      TEST_ASSERT_EQUAL_INT(2, copies);
      TEST_ASSERT_EQUAL_INT(0, merged);
      int done_copies = 0, done_merged = 0;
      for (int i = 0; i < 2; i++) {
         if (fact_count(named[i]) == 0) {
            continue;
         }
         memory_forget_result_t fr;
         TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                               memory_db_fact_forget_named(named[i], named, 2, 1, &fr));
         done_copies += fr.copies;
         done_merged += fr.merged;
      }
      TEST_ASSERT_EQUAL_INT(copies, done_copies);
      TEST_ASSERT_EQUAL_INT(merged, done_merged);
      for (int i = 0; i < 4; i++) {
         TEST_ASSERT_EQUAL_INT64(0, fact_count(f[i]));
      }
      TEST_ASSERT_EQUAL_INT64(4 * (order + 1),
                              q_int("SELECT COUNT(*) FROM memory_forgotten WHERE user_id = 1"));
   }
}

/* Past what one forget takes, reached only by following words through a
 * merge, nothing goes. */
void test_forget_past_the_bound_through_words_deletes_nothing(void) {
   int64_t f[4];
   words_through_a_merge("blue", f);
   for (int i = 0; i < TEST_FORGET_TREE_MAX - 3; i++) {
      (void)fact("User owns a blue boat.");
   }
   const int64_t before = q_int("SELECT COUNT(*) FROM memory_facts WHERE user_id = 1");
   TEST_ASSERT_TRUE(before > TEST_FORGET_TREE_MAX);
   memory_forget_result_t fr;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_FAILURE, memory_db_fact_forget(f[0], 1, &fr));
   TEST_ASSERT_EQUAL_INT(0, fr.copies);
   TEST_ASSERT_EQUAL_INT64(before, q_int("SELECT COUNT(*) FROM memory_facts WHERE user_id = 1"));
   TEST_ASSERT_EQUAL_INT64(0, q_int("SELECT COUNT(*) FROM memory_forgotten WHERE user_id = 1"));
}

int main(void) {
   UNITY_BEGIN();
   RUN_TEST(test_forgotten_checked_with_a_live_copy);
   RUN_TEST(test_forget_takes_copies_in_the_same_words);
   RUN_TEST(test_forget_leaves_close_wording_to_be_judged);
   RUN_TEST(test_forget_reports_close_facts_nearest_first);
   RUN_TEST(test_forget_reports_no_gloss_nor_what_went);
   RUN_TEST(test_forget_a_merged_child_takes_its_keeper);
   RUN_TEST(test_forget_named_together_counts_each_once);
   RUN_TEST(test_forget_preview_of_two_copies_counts_none);
   RUN_TEST(test_forget_takes_an_older_value_in_the_same_words);
   RUN_TEST(test_forget_follows_words_through_what_goes);
   RUN_TEST(test_forget_named_in_either_order_takes_the_same);
   RUN_TEST(test_forget_past_the_bound_through_words_deletes_nothing);
   return UNITY_END();
}
