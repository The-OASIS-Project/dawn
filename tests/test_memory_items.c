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
 * Memory items by id on a real schema: id parsing, each kind's fields,
 * owner scoping, only live items (what the graph would send), order kept,
 * repeats and malformed ids left out, text sent whole.
 */

#define AUTH_DB_INTERNAL_ALLOWED

#include <json-c/json.h>
#include <sqlite3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "auth/auth_db.h"
#include "auth/auth_db_internal.h"
#include "config/dawn_config.h"
#include "dawn_error.h"
#include "memory/memory_items.h"
#include "memory/memory_types.h"
#include "unity.h"

static int s_user;
static int s_other;

static int user_named(const char *name) {
   auth_db_create_user(name, "hash", false);
   auth_user_t user;
   memset(&user, 0, sizeof(user));
   auth_db_get_user(name, &user);
   return user.id;
}

void setUp(void) {
   config_set_defaults(&g_config);
   g_config.memory.enabled = true;
   g_config.memory.expire_enabled = true;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_init(":memory:"));
   s_user = user_named("jonathan");
   s_other = user_named("mallory");
}

void tearDown(void) {
   auth_db_shutdown();
}

/* Run @p sql with "%lld" args formatted in; the new row's id. */
static int64_t exec(const char *sql) {
   char *err = NULL;
   TEST_ASSERT_EQUAL_INT_MESSAGE(SQLITE_OK, sqlite3_exec(s_db.db, sql, NULL, NULL, &err), err);
   return sqlite3_last_insert_rowid(s_db.db);
}

static int64_t execf(const char *fmt, long long a, long long b, long long c) {
   char sql[2048];
   snprintf(sql, sizeof(sql), fmt, a, b, c);
   return exec(sql);
}

static int64_t entity(int user, const char *name, int mentions, int64_t canonical, int self) {
   char sql[512];
   snprintf(sql, sizeof(sql),
            "INSERT INTO memory_entities (user_id, name, entity_type, canonical_name, "
            "first_seen, last_seen, mention_count, canonical_id, is_user_self) VALUES "
            "(%d, '%s', 'person', lower('%s'), %d, %d, %d, NULLIF(%lld, 0), %d)",
            user, name, name, 100 + mentions, 200 + mentions, mentions, (long long)canonical, self);
   return exec(sql);
}

static int64_t fact(int user, const char *text, int64_t subject) {
   char sql[2048];
   snprintf(sql, sizeof(sql),
            "INSERT INTO memory_facts (user_id, fact_text, confidence, source, created_at, "
            "subject_entity_id, source_conversation_id) VALUES (%d, '%s', 0.75, 'explicit', "
            "500, NULLIF(%lld, 0), NULL)",
            user, text, (long long)subject);
   return exec(sql);
}

static int64_t relation(int user, int64_t a, int64_t b, int64_t fact_id) {
   char sql[512];
   snprintf(sql, sizeof(sql),
            "INSERT INTO memory_relations (user_id, subject_entity_id, relation, "
            "object_entity_id, object_value, fact_id, mention_count) VALUES (%d, %lld, "
            "'works_with', NULLIF(%lld, 0), CASE WHEN %lld = 0 THEN 'value' END, "
            "NULLIF(%lld, 0), 3)",
            user, (long long)a, (long long)b, (long long)b, (long long)fact_id);
   return exec(sql);
}

static int64_t summary(int user, const char *text) {
   char sql[512];
   snprintf(sql, sizeof(sql),
            "INSERT INTO memory_summaries (user_id, session_id, summary, topics, created_at, "
            "message_count) VALUES (%d, 's', '%s', 'work, travel', 700, 12)",
            user, text);
   return exec(sql);
}

/* The items @p ids name for s_user; the caller puts the array. */
static json_object *read_items(const char *const *ids, int n) {
   json_object *items = NULL;
   TEST_ASSERT_EQUAL_INT(SUCCESS, memory_items_read(s_user, ids, n, &items));
   TEST_ASSERT_NOT_NULL(items);
   return items;
}

static json_object *field(json_object *o, const char *key) {
   json_object *v = NULL;
   return json_object_object_get_ex(o, key, &v) ? v : NULL;
}

static const char *str(json_object *o, const char *key) {
   json_object *v = field(o, key);
   return v ? json_object_get_string(v) : NULL;
}

static void id_of(char *buf, size_t size, const char *prefix, int64_t id) {
   snprintf(buf, size, "%s:%lld", prefix, (long long)id);
}

/* ---- parsing ---- */

static void test_parse(void) {
   memory_item_kind_t kind;
   int64_t id;
   TEST_ASSERT_EQUAL_INT(SUCCESS, memory_item_id_parse("entity:412", &kind, &id));
   TEST_ASSERT_EQUAL_INT(MEMORY_ITEM_ENTITY, kind);
   TEST_ASSERT_EQUAL_INT64(412, id);
   TEST_ASSERT_EQUAL_INT(SUCCESS, memory_item_id_parse("fact:1", &kind, &id));
   TEST_ASSERT_EQUAL_INT(MEMORY_ITEM_FACT, kind);
   TEST_ASSERT_EQUAL_INT(SUCCESS, memory_item_id_parse("summary:31", &kind, &id));
   TEST_ASSERT_EQUAL_INT(MEMORY_ITEM_SUMMARY, kind);
   TEST_ASSERT_EQUAL_INT(SUCCESS, memory_item_id_parse("relation:77", &kind, &id));
   TEST_ASSERT_EQUAL_INT(MEMORY_ITEM_RELATION, kind);

   const char *bad[] = { "fact:0",
                         "fact:01",
                         "fact:-1",
                         "fact: 1",
                         "fact:+1",
                         "fact:1x",
                         "Fact:1",
                         "fact:",
                         "fact",
                         "node:1",
                         "",
                         "fact:1 ",
                         "fact:99999999999999999999" };
   for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
      TEST_ASSERT_EQUAL_INT_MESSAGE(FAILURE, memory_item_id_parse(bad[i], &kind, &id), bad[i]);
   }
   TEST_ASSERT_EQUAL_INT(FAILURE, memory_item_id_parse(NULL, &kind, &id));
}

/* ---- each kind ---- */

static void test_entity_with_aliases(void) {
   const int64_t jon = entity(s_user, "Jon", 5, 0, 0);
   const int64_t johnny = entity(s_user, "Johnny", 2, jon, 1); /* the user, through an alias */
   char a[40], b[40];
   id_of(a, sizeof(a), "entity", jon);
   id_of(b, sizeof(b), "entity", johnny);
   const char *ids[] = { a, b };
   json_object *items = read_items(ids, 2);
   TEST_ASSERT_EQUAL_INT(1, (int)json_object_array_length(items)); /* the alias is left out */
   json_object *e = json_object_array_get_idx(items, 0);
   TEST_ASSERT_EQUAL_STRING(a, str(e, "item_id"));
   TEST_ASSERT_EQUAL_STRING("entity", str(e, "kind"));
   TEST_ASSERT_EQUAL_STRING("Jon", str(e, "name"));
   TEST_ASSERT_EQUAL_STRING("jon", str(e, "canonical_name"));
   TEST_ASSERT_EQUAL_STRING("person", str(e, "entity_type"));
   TEST_ASSERT_TRUE(json_object_get_boolean(field(e, "is_user_self")));
   TEST_ASSERT_EQUAL_INT(7, json_object_get_int(field(e, "mention_count")));
   TEST_ASSERT_EQUAL_INT(102, json_object_get_int(field(e, "first_seen")));
   TEST_ASSERT_EQUAL_INT(205, json_object_get_int(field(e, "last_seen")));
   TEST_ASSERT_EQUAL_INT(1, json_object_get_int(field(e, "alias_count")));
   json_object_put(items);
}

static void test_fact_whole_and_live(void) {
   const int64_t jon = entity(s_user, "Jon", 1, 0, 0);
   const int64_t johnny = entity(s_user, "Johnny", 1, jon, 0);
   char text[MEMORY_FACT_TEXT_MAX + 200];
   memset(text, 'x', sizeof(text) - 1);
   text[sizeof(text) - 1] = '\0';
   const int64_t live = fact(s_user, text, johnny);
   const int64_t merged = fact(s_user, "old", jon);
   execf("UPDATE memory_facts SET superseded_by = %lld WHERE id = %lld", live, merged, 0);
   const int64_t expired = fact(s_user, "gone", 0);
   execf("UPDATE memory_facts SET expires_at = 1 WHERE id = %lld", expired, 0, 0);
   char a[40], b[40], c[40];
   id_of(a, sizeof(a), "fact", live);
   id_of(b, sizeof(b), "fact", merged);
   id_of(c, sizeof(c), "fact", expired);
   const char *ids[] = { a, b, c };
   json_object *items = read_items(ids, 3);
   TEST_ASSERT_EQUAL_INT(1, (int)json_object_array_length(items));
   json_object *f = json_object_array_get_idx(items, 0);
   TEST_ASSERT_EQUAL_STRING("fact", str(f, "kind"));
   TEST_ASSERT_EQUAL_STRING(text, str(f, "fact_text")); /* past the struct's size, whole */
   TEST_ASSERT_EQUAL_STRING("explicit", str(f, "source"));
   TEST_ASSERT_EQUAL_STRING("told", str(f, "learned"));
   TEST_ASSERT_EQUAL_DOUBLE(0.75, json_object_get_double(field(f, "confidence")));
   TEST_ASSERT_EQUAL_INT(500, json_object_get_int(field(f, "created_at")));
   char subject[40];
   id_of(subject, sizeof(subject), "entity", jon);
   TEST_ASSERT_EQUAL_STRING(subject, str(f, "subject")); /* the canonical, not the alias */
   TEST_ASSERT_NULL(field(f, "conversation_id"));        /* none: left out */
   json_object_put(items);
}

static void test_summary(void) {
   const int64_t s = summary(s_user, "We planned the trip.");
   char a[40];
   id_of(a, sizeof(a), "summary", s);
   const char *ids[] = { a };
   json_object *items = read_items(ids, 1);
   TEST_ASSERT_EQUAL_INT(1, (int)json_object_array_length(items));
   json_object *m = json_object_array_get_idx(items, 0);
   TEST_ASSERT_EQUAL_STRING("summary", str(m, "kind"));
   TEST_ASSERT_EQUAL_STRING("We planned the trip.", str(m, "summary"));
   TEST_ASSERT_EQUAL_STRING("work, travel", str(m, "topics"));
   TEST_ASSERT_EQUAL_INT(700, json_object_get_int(field(m, "created_at")));
   TEST_ASSERT_EQUAL_INT(12, json_object_get_int(field(m, "message_count")));
   json_object_put(items);
}

static void test_relations(void) {
   const int64_t jon = entity(s_user, "Jon", 1, 0, 0);
   const int64_t ann = entity(s_user, "Ann", 1, 0, 0);
   const int64_t johnny = entity(s_user, "Johnny", 1, jon, 0);
   const int64_t f = fact(s_user, "Ann works with Jon", ann);
   const int64_t open = relation(s_user, ann, johnny, f);
   const int64_t closed = relation(s_user, ann, jon, 0);
   execf("UPDATE memory_relations SET valid_to = 900 WHERE id = %lld", closed, 0, 0);
   const int64_t to_value = relation(s_user, ann, 0, 0);
   const int64_t loop = relation(s_user, jon, johnny, 0); /* one entity once canonical */
   char ids_buf[4][40];
   id_of(ids_buf[0], 40, "relation", open);
   id_of(ids_buf[1], 40, "relation", closed);
   id_of(ids_buf[2], 40, "relation", to_value);
   id_of(ids_buf[3], 40, "relation", loop);
   const char *ids[] = { ids_buf[0], ids_buf[1], ids_buf[2], ids_buf[3] };
   json_object *items = read_items(ids, 4);
   TEST_ASSERT_EQUAL_INT(1, (int)json_object_array_length(items));
   json_object *r = json_object_array_get_idx(items, 0);
   char a[40], b[40], fid[40];
   id_of(a, sizeof(a), "entity", ann);
   id_of(b, sizeof(b), "entity", jon);
   id_of(fid, sizeof(fid), "fact", f);
   TEST_ASSERT_EQUAL_STRING("relation", str(r, "kind"));
   TEST_ASSERT_EQUAL_STRING("works_with", str(r, "relation"));
   TEST_ASSERT_EQUAL_STRING(a, str(r, "a"));
   TEST_ASSERT_EQUAL_STRING(b, str(r, "b"));
   TEST_ASSERT_EQUAL_STRING(fid, str(r, "fact_id"));
   TEST_ASSERT_EQUAL_INT(3, json_object_get_int(field(r, "mention_count")));
   TEST_ASSERT_NULL(field(r, "valid_from"));
   json_object_put(items);

   /* Its fact merged away: the relation stays, without fact_id. */
   const int64_t newer = fact(s_user, "newer", ann);
   execf("UPDATE memory_facts SET superseded_by = %lld WHERE id = %lld", newer, f, 0);
   const char *one[] = { ids_buf[0] };
   items = read_items(one, 1);
   TEST_ASSERT_EQUAL_INT(1, (int)json_object_array_length(items));
   TEST_ASSERT_NULL(field(json_object_array_get_idx(items, 0), "fact_id"));
   json_object_put(items);
}

/* ---- the request as a whole ---- */

static void test_owner_order_repeats_malformed(void) {
   const int64_t mine = summary(s_user, "mine");
   const int64_t theirs = summary(s_other, "theirs");
   const int64_t jon = entity(s_user, "Jon", 1, 0, 0);
   char m[40], t[40], e[40];
   id_of(m, sizeof(m), "summary", mine);
   id_of(t, sizeof(t), "summary", theirs);
   id_of(e, sizeof(e), "entity", jon);
   const char *ids[] = { e, t, "summary:999999", "bogus", "", m, e, m };
   json_object *items = read_items(ids, 8);
   TEST_ASSERT_EQUAL_INT(2, (int)json_object_array_length(items));
   TEST_ASSERT_EQUAL_STRING(e, str(json_object_array_get_idx(items, 0), "item_id"));
   TEST_ASSERT_EQUAL_STRING(m, str(json_object_array_get_idx(items, 1), "item_id"));
   json_object_put(items);

   /* Nothing found is an empty array, not a failure. */
   const char *none[] = { t };
   items = read_items(none, 1);
   TEST_ASSERT_EQUAL_INT(0, (int)json_object_array_length(items));
   json_object_put(items);
}

static void test_limits(void) {
   const char *ids[MEMORY_ITEMS_MAX + 1];
   for (int i = 0; i <= MEMORY_ITEMS_MAX; i++) {
      ids[i] = "fact:1";
   }
   json_object *items = NULL;
   TEST_ASSERT_EQUAL_INT(FAILURE, memory_items_read(s_user, ids, MEMORY_ITEMS_MAX + 1, &items));
   TEST_ASSERT_NULL(items);
   TEST_ASSERT_EQUAL_INT(SUCCESS, memory_items_read(s_user, ids, MEMORY_ITEMS_MAX, &items));
   json_object_put(items);
}

int main(void) {
   UNITY_BEGIN();
   RUN_TEST(test_parse);
   RUN_TEST(test_entity_with_aliases);
   RUN_TEST(test_fact_whole_and_live);
   RUN_TEST(test_summary);
   RUN_TEST(test_relations);
   RUN_TEST(test_owner_order_repeats_malformed);
   RUN_TEST(test_limits);
   return UNITY_END();
}
