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
 * Memory lists that stop at a cap, on a real schema: an entity's relations
 * come back best attested first (so a cap keeps the ones that matter), the
 * as-of lists return what was true then, and the memory tool's 'recent'
 * says when its window holds more than it shows and how to reach it.
 */

#define AUTH_DB_INTERNAL_ALLOWED

#include <sqlite3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "auth/auth_db.h"
#include "auth/auth_db_internal.h"
#include "config/dawn_config.h"
#include "memory/memory_callback_internal.h"
#include "memory/memory_db.h"
#include "memory/memory_db_entities.h"
#include "unity.h"

static int s_user;

void setUp(void) {
   config_set_defaults(&g_config);
   g_config.memory.enabled = true;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_init(":memory:"));
   auth_db_create_user("example", "hash", false);
   auth_user_t user;
   memset(&user, 0, sizeof(user));
   auth_db_get_user("example", &user);
   s_user = user.id;
}

void tearDown(void) {
   auth_db_shutdown();
}

static int64_t entity(const char *name) {
   char canonical[MEMORY_ENTITY_NAME_MAX];
   memory_make_canonical_name(name, canonical, sizeof(canonical));
   int64_t id = 0;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_entity_upsert(s_user, name, "thing", canonical, NULL, &id));
   return id;
}

/* A relation from @p subject to @p object, mentioned @p mentions times, with
 * @p confidence; closed (an hour ago) when @p closed. */
static void relation(int64_t subject, int64_t object, int mentions, float confidence, bool closed) {
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_relation_create(s_user, subject, "knows", object, NULL, 0,
                                                   confidence, 0, 0, NULL));
   sqlite3_stmt *st = NULL;
   TEST_ASSERT_EQUAL_INT(SQLITE_OK,
                         sqlite3_prepare_v2(s_db.db,
                                            "UPDATE memory_relations SET mention_count = ?1, "
                                            "valid_to = ?2 WHERE id = (SELECT MAX(id) FROM "
                                            "memory_relations)",
                                            -1, &st, NULL));
   sqlite3_bind_int(st, 1, mentions);
   if (closed) {
      sqlite3_bind_int64(st, 2, (int64_t)time(NULL) - 3600);
   } else {
      sqlite3_bind_null(st, 2);
   }
   TEST_ASSERT_EQUAL_INT(SQLITE_DONE, sqlite3_step(st));
   sqlite3_finalize(st);
}

/* Inserted least useful first, so insertion order is the wrong answer. */
static void test_an_entitys_relations_come_back_best_attested_first(void) {
   const int64_t hub = entity("Hub");
   const int64_t a = entity("Alpha");
   const int64_t b = entity("Bravo");
   const int64_t c = entity("Charlie");
   const int64_t d = entity("Delta");
   const int64_t e = entity("Echo");
   relation(hub, a, 1, 0.9f, false);
   relation(hub, b, 2, 0.5f, false);
   relation(hub, c, 9, 0.9f, true); /* most mentioned, but closed */
   relation(hub, d, 2, 0.9f, false);
   relation(hub, e, 5, 0.9f, false);
   const int64_t want_open[] = { e, d, b, a };

   memory_relation_t out[8];
   int n = 0;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_relation_list_by_subject(s_user, hub, out, 5, &n));
   TEST_ASSERT_EQUAL_INT(5, n);
   for (int i = 0; i < 4; i++) {
      TEST_ASSERT_EQUAL_INT64(want_open[i], out[i].object_entity_id);
   }
   TEST_ASSERT_EQUAL_INT64(c, out[4].object_entity_id); /* closed after open */

   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_relation_list_by_subject_at(s_user, hub, 0, out, 2, &n));
   TEST_ASSERT_EQUAL_INT(2, n);
   TEST_ASSERT_EQUAL_INT64(e, out[0].object_entity_id);
   TEST_ASSERT_EQUAL_INT64(d, out[1].object_entity_id);

   /* The same order the other way round: who points at an entity. */
   relation(a, hub, 1, 0.9f, false);
   relation(b, hub, 4, 0.9f, false);
   relation(c, hub, 7, 0.9f, true);
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_relation_list_by_object(s_user, hub, out, 3, &n));
   TEST_ASSERT_EQUAL_INT(3, n);
   TEST_ASSERT_EQUAL_INT64(b, out[0].subject_entity_id);
   TEST_ASSERT_EQUAL_INT64(a, out[1].subject_entity_id);
   TEST_ASSERT_EQUAL_INT64(c, out[2].subject_entity_id);
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_relation_list_by_object_at(s_user, hub, 0, out, 1, &n));
   TEST_ASSERT_EQUAL_INT(1, n);
   TEST_ASSERT_EQUAL_INT64(b, out[0].subject_entity_id);
}

/* The as-of lists return what was true at that moment: a closed relation in
 * its window, not after; one opened later, not before. */
static void test_the_as_of_lists_return_what_was_true_then(void) {
   const int64_t person = entity("Bob");
   const int64_t city_a = entity("CityA");
   const int64_t city_b = entity("CityB");
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_relation_create(s_user, person, "lives_in", city_a, NULL, 0,
                                                   0.9f, 1000, 2000, NULL));
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_relation_create(s_user, person, "lives_in", city_b, NULL, 0,
                                                   0.9f, 2000, 0, NULL));
   memory_relation_t out[4];
   int n = 0;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_relation_list_by_subject_at(s_user, person, 1500, out, 4, &n));
   TEST_ASSERT_EQUAL_INT(1, n);
   TEST_ASSERT_EQUAL_INT64(city_a, out[0].object_entity_id);
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_relation_list_by_subject_at(s_user, person, 2500, out, 4, &n));
   TEST_ASSERT_EQUAL_INT(1, n);
   TEST_ASSERT_EQUAL_INT64(city_b, out[0].object_entity_id);
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_relation_list_by_object_at(s_user, city_a, 2500, out, 4, &n));
   TEST_ASSERT_EQUAL_INT(0, n);
}

static void facts(int n) {
   char text[64];
   for (int i = 0; i < n; i++) {
      snprintf(text, sizeof(text), "Example fact number %d", i);
      int64_t id = 0;
      TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                            memory_db_fact_create(s_user, text, 0.8f, "explicit", NULL, &id));
   }
}

static void test_recent_says_when_its_window_holds_more(void) {
   facts(MEMORY_RECENT_DEFAULT_FACT_LIMIT);
   char *out = memory_action_recent(s_user, NULL, NULL, false, 0, false, 0);
   TEST_ASSERT_NOT_NULL(out);
   TEST_ASSERT_NULL(strstr(out, "More facts"));
   free(out);

   facts(1);
   out = memory_action_recent(s_user, NULL, NULL, false, 0, false, 0);
   TEST_ASSERT_NOT_NULL(out);
   TEST_ASSERT_NOT_NULL(strstr(out, "More facts are in this window than shown"));
   TEST_ASSERT_NOT_NULL(strstr(out, "raise 'limit'"));
   free(out);

   /* At the largest limit, raising it is no way to the rest. */
   facts(MEMORY_RECENT_LIMIT_MAX);
   out = memory_action_recent(s_user, NULL, NULL, false, MEMORY_RECENT_LIMIT_MAX, false, 0);
   TEST_ASSERT_NOT_NULL(out);
   TEST_ASSERT_NOT_NULL(strstr(out, "More facts are in this window than shown"));
   TEST_ASSERT_NULL(strstr(out, "raise 'limit'"));
   free(out);
}

/* The way to the rest names the sort not in use. */
static void test_recent_names_the_other_sort(void) {
   facts(MEMORY_RECENT_DEFAULT_FACT_LIMIT + 1);
   char *out = memory_action_recent(s_user, NULL, NULL, false, 0, false, 0);
   TEST_ASSERT_NOT_NULL(out);
   TEST_ASSERT_NOT_NULL(strstr(out, "sort 'oldest' to start from the other end"));
   free(out);
   out = memory_action_recent(s_user, NULL, NULL, true, 0, false, 0);
   TEST_ASSERT_NOT_NULL(out);
   TEST_ASSERT_NOT_NULL(strstr(out, "sort 'newest' to start from the other end"));
   free(out);
}

/* More conversations in the window than listed is said too. */
static void test_recent_says_when_it_holds_more_conversations(void) {
   for (int i = 0; i <= MEMORY_RECENT_DEFAULT_SUMMARY_LIMIT; i++) {
      TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                            memory_db_summary_create(s_user, "s", "An example conversation", "",
                                                     "neutral", 2, 60, NULL, NULL));
   }
   char *out = memory_action_recent(s_user, NULL, NULL, false, 0, false, 0);
   TEST_ASSERT_NOT_NULL(out);
   TEST_ASSERT_NOT_NULL_MESSAGE(strstr(out, "More conversations are in this window than shown"),
                                out);
   free(out);
}

int main(void) {
   UNITY_BEGIN();
   RUN_TEST(test_an_entitys_relations_come_back_best_attested_first);
   RUN_TEST(test_the_as_of_lists_return_what_was_true_then);
   RUN_TEST(test_recent_says_when_its_window_holds_more);
   RUN_TEST(test_recent_names_the_other_sort);
   RUN_TEST(test_recent_says_when_it_holds_more_conversations);
   return UNITY_END();
}
