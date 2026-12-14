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
 * Unit tests for importing a complete (version 2) memory file on a real
 * schema: every kind of row, the same file twice adding nothing, a preview
 * deciding as its commit does, history only under its keeper, alias links
 * with their audit rows, the user's own entity, one-at-a-time and closed
 * relations, summaries, contacts, the trust switch, references that never
 * reach another user's rows, and the total row cap.  Made-up data only.
 */

#define AUTH_DB_INTERNAL_ALLOWED

#include <json-c/json.h>
#include <sqlite3.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "auth/auth_db.h"
#include "auth/auth_db_internal.h"
#include "config/dawn_config.h"
#include "core/outside_kind.h"
#include "dawn_error.h"
#include "memory/contacts_db.h"
#include "memory/memory_db.h"
#include "memory/memory_db_aliases.h"
#include "memory/memory_db_embeddings.h"
#include "memory/memory_db_entities.h"
#include "memory/memory_import.h"
#include "tools/document_note_glosses.h"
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
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_init(":memory:"));
   s_user = user_named("example");
   s_other = user_named("someone");
}

void tearDown(void) {
   g_config.memory.expire_enabled = false;
   auth_db_shutdown();
}

/* One integer from @p sql (?1 the user, ?2 @p text when given); -1 for none. */
static int64_t q(const char *sql, int user, const char *text) {
   sqlite3_stmt *st = NULL;
   TEST_ASSERT_EQUAL_INT_MESSAGE(SQLITE_OK, sqlite3_prepare_v2(s_db.db, sql, -1, &st, NULL), sql);
   sqlite3_bind_int(st, 1, user);
   if (text) {
      sqlite3_bind_text(st, 2, text, -1, SQLITE_STATIC);
   }
   const int64_t v = sqlite3_step(st) == SQLITE_ROW ? sqlite3_column_int64(st, 0) : -1;
   sqlite3_finalize(st);
   return v;
}

static void exec(const char *sql) {
   char *err = NULL;
   TEST_ASSERT_EQUAL_INT_MESSAGE(SQLITE_OK, sqlite3_exec(s_db.db, sql, NULL, NULL, &err), err);
}

typedef struct {
   bool commit;
   bool forgotten;
   bool as_in_file;
} how_t;

static json_object *import_how(int user, const char *body, how_t how) {
   const memory_import_opts_t opts = { .user_id = user,
                                       .commit = how.commit,
                                       .include_forgotten = how.forgotten,
                                       .as_in_file = how.as_in_file,
                                       .format = MEMORY_IMPORT_FORMAT_AUTO };
   json_object *r = memory_import_run(&opts, body, strlen(body), NULL);
   TEST_ASSERT_NOT_NULL(r);
   return r;
}

static json_object *import(const char *body, bool commit) {
   return import_how(s_user, body, (how_t){ .commit = commit });
}

/* The user's own backup: the trust switch on. */
static json_object *own(const char *body, bool commit) {
   return import_how(s_user, body, (how_t){ .commit = commit, .as_in_file = true });
}

/* report[kind][field] */
static int count(json_object *r, const char *kind, const char *field) {
   json_object *k = NULL;
   json_object *v = NULL;
   TEST_ASSERT_TRUE_MESSAGE(json_object_object_get_ex(r, kind, &k), json_object_to_json_string(r));
   TEST_ASSERT_TRUE(json_object_object_get_ex(k, field, &v));
   return json_object_get_int(v);
}

static json_object *list(json_object *r, const char *name) {
   json_object *a = NULL;
   json_object *l = NULL;
   TEST_ASSERT_TRUE(json_object_object_get_ex(r, "attention", &a));
   TEST_ASSERT_TRUE_MESSAGE(json_object_object_get_ex(a, name, &l), name);
   return l;
}

static const char *item_str(json_object *l, size_t i, const char *key) {
   json_object *v = NULL;
   TEST_ASSERT_TRUE_MESSAGE(json_object_object_get_ex(json_object_array_get_idx(l, i), key, &v),
                            key);
   return json_object_get_string(v);
}

static bool succeeded(json_object *r) {
   json_object *v = NULL;
   return json_object_object_get_ex(r, "success", &v) && json_object_get_boolean(v);
}

static const char *const k_kinds[] = {
   "facts", "preferences", "entities", "summaries", "relations", "contacts", NULL,
};
static const char *const k_fields[] = {
   "added",   "known",  "kept_current", "forgotten", "expired", "shortened", "marked_outside",
   "invalid", "failed", "detached",     "too_old",   "unused",  NULL,
};

/* Every count of @p a equals @p b's (a preview and its commit). */
static void assert_same_counts(json_object *a, json_object *b) {
   for (int k = 0; k_kinds[k]; k++) {
      for (int f = 0; k_fields[f]; f++) {
         char what[64];
         snprintf(what, sizeof(what), "%s.%s", k_kinds[k], k_fields[f]);
         TEST_ASSERT_EQUAL_INT_MESSAGE(count(a, k_kinds[k], k_fields[f]),
                                       count(b, k_kinds[k], k_fields[f]), what);
      }
   }
}

static int added_total(json_object *r) {
   int n = 0;
   for (int k = 0; k_kinds[k]; k++) {
      n += count(r, k_kinds[k], "added");
   }
   return n;
}

static int64_t rows_of(const char *table, int user) {
   char sql[128];
   snprintf(sql, sizeof(sql), "SELECT COUNT(*) FROM %s WHERE user_id = ?1", table);
   return q(sql, user, NULL);
}

/* An entity of @p user (canonical_id @p alias_of, 0 for none). */
static int64_t entity(int user, const char *name, bool self, int64_t alias_of) {
   char sql[512];
   char canonical[128];
   size_t i = 0;
   for (; name[i] && i < sizeof(canonical) - 1; i++) {
      canonical[i] = (char)(name[i] >= 'A' && name[i] <= 'Z' ? name[i] + 32 : name[i]);
   }
   canonical[i] = '\0';
   char alias[32] = "NULL";
   if (alias_of > 0) {
      snprintf(alias, sizeof(alias), "%lld", (long long)alias_of);
   }
   snprintf(sql, sizeof(sql),
            "INSERT INTO memory_entities (user_id, name, entity_type, canonical_name, first_seen, "
            "last_seen, mention_count, is_user_self, canonical_id) VALUES (%d, '%s', 'person', "
            "'%s', 1, 1, 1, %d, %s)",
            user, name, canonical, self ? 1 : 0, alias);
   exec(sql);
   return sqlite3_last_insert_rowid(s_db.db);
}

static int64_t fact(int user, const char *text) {
   int64_t id = 0;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_fact_create(user, text, 0.8f, "explicit", NULL, &id));
   return id;
}

static int64_t id_of_entity(int user, const char *canonical) {
   return q("SELECT id FROM memory_entities WHERE user_id = ?1 AND canonical_name = ?2", user,
            canonical);
}

static int64_t id_of_fact(int user, const char *text) {
   return q("SELECT id FROM memory_facts WHERE user_id = ?1 AND fact_text = ?2", user, text);
}

#define V2(body) "{\"format\":\"dawn_memory\",\"version\":2,\"exported_at\":1700000000," body "}"

/* A file of every kind: the user ("Example Person"), an org and an alias of
 * it, a pet; a current fact with history two deep, a fact merged from
 * another; a preference; a summary (%lld: its time); an open relation, two
 * identical closed ones, one to the pet; two contacts, one on the alias. */
#define FULL_FILE                                                                                  \
   V2("\"entities\":["                                                                             \
      "{\"id\":7,\"name\":\"Example "                                                              \
      "Person\",\"entity_type\":\"person\",\"first_seen\":1600000000,"                             \
      "\"last_seen\":1650000000,\"mention_count\":12,\"is_user_self\":true},"                      \
      "{\"id\":9,\"name\":\"Example Corp\",\"entity_type\":\"org\",\"mention_count\":5},"          \
      "{\"id\":10,\"name\":\"ExampleCo\",\"entity_type\":\"org\",\"alias_of\":9},"                 \
      "{\"id\":11,\"name\":\"Example Pet\",\"entity_type\":\"pet\",\"mention_count\":2}],"         \
      "\"facts\":["                                                                                \
      "{\"id\":101,\"fact_text\":\"Example Person works at Example Corp\",\"confidence\":0.95,"    \
      "\"origin\":0,\"outside\":0,\"created_at\":1650000000,\"subject\":7},"                       \
      "{\"id\":88,\"fact_text\":\"Example Person works at Acme\",\"created_at\":1610000000,"       \
      "\"subject\":7,\"superseded_by\":101,\"superseded_kind\":1,\"superseded_at\":1650000000},"   \
      "{\"id\":77,\"fact_text\":\"Example Person works at Initech\",\"created_at\":1600000000,"    \
      "\"subject\":7,\"superseded_by\":88,\"superseded_kind\":1,\"superseded_at\":1610000000},"    \
      "{\"id\":102,\"fact_text\":\"Example Person has a pet named Example Pet\","                  \
      "\"created_at\":1650000000,\"subject\":7,\"merged_from\":103},"                              \
      "{\"id\":103,\"fact_text\":\"Example Person owns Example Pet\",\"created_at\":1640000000,"   \
      "\"subject\":7,\"superseded_by\":102,\"superseded_kind\":0}],"                               \
      "\"preferences\":[{\"category\":\"seat\",\"value\":\"window\",\"created_at\":1600000000,"    \
      "\"updated_at\":1650000000,\"reinforcement_count\":3}],"                                     \
      "\"summaries\":[{\"summary\":\"Planned a trip to the coast.\",\"topics\":\"travel\","        \
      "\"sentiment\":\"positive\",\"created_at\":%lld,\"message_count\":14,"                       \
      "\"duration_seconds\":600}],"                                                                \
      "\"relations\":["                                                                            \
      "{\"subject\":7,\"relation\":\"works_at\",\"object\":9,\"fact\":101,\"mention_count\":2,"    \
      "\"created_at\":1650000000,\"valid_from\":1650000000},"                                      \
      "{\"subject\":7,\"relation\":\"works_at\",\"value\":\"Acme\",\"fact\":88,"                   \
      "\"created_at\":1610000000,\"valid_from\":1610000000,\"valid_to\":1650000000,"               \
      "\"closed_by\":101},"                                                                        \
      "{\"subject\":7,\"relation\":\"works_at\",\"value\":\"Acme\",\"fact\":88,"                   \
      "\"created_at\":1610000000,\"valid_from\":1610000000,\"valid_to\":1650000000,"               \
      "\"closed_by\":101},"                                                                        \
      "{\"subject\":7,\"relation\":\"owns\",\"object\":11,\"fact\":102,\"created_at\":1650000000}" \
      "],"                                                                                         \
      "\"contacts\":["                                                                             \
      "{\"entity\":7,\"field_type\":\"email\",\"value\":\"person@example.com\",\"label\":"         \
      "\"work\","                                                                                  \
      "\"created_at\":1600000000},"                                                                \
      "{\"entity\":10,\"field_type\":\"phone\",\"value\":\"555-0100\",\"created_at\":1600000000}"  \
      "]")

static void full_file(char *buf, size_t size) {
   snprintf(buf, size, FULL_FILE, (long long)time(NULL) - 86400);
}

static void test_every_kind_comes_in_and_twice_adds_nothing(void) {
   char file[8192];
   full_file(file, sizeof(file));
   json_object *preview = own(file, false);
   TEST_ASSERT_TRUE_MESSAGE(succeeded(preview), json_object_to_json_string(preview));
   TEST_ASSERT_EQUAL_INT(0, rows_of("memory_entities", s_user)); /* a preview writes nothing */
   json_object *first = own(file, true);
   TEST_ASSERT_TRUE(succeeded(first));
   assert_same_counts(preview, first);
   TEST_ASSERT_EQUAL_INT(4, count(first, "entities", "added"));
   TEST_ASSERT_EQUAL_INT(5, count(first, "facts", "added"));
   TEST_ASSERT_EQUAL_INT(1, count(first, "preferences", "added"));
   TEST_ASSERT_EQUAL_INT(1, count(first, "summaries", "added"));
   TEST_ASSERT_EQUAL_INT(4, count(first, "relations", "added"));
   TEST_ASSERT_EQUAL_INT(2, count(first, "contacts", "added"));
   TEST_ASSERT_EQUAL_INT(2, json_object_array_length(list(first, "new_contacts")));
   json_object_put(preview);
   json_object_put(first);

   const int64_t person = id_of_entity(s_user, "example person");
   const int64_t corp = id_of_entity(s_user, "example corp");
   const int64_t co = id_of_entity(s_user, "exampleco");
   TEST_ASSERT_EQUAL_INT(1, q("SELECT is_user_self FROM memory_entities WHERE user_id = ?1 AND "
                              "canonical_name = ?2",
                              s_user, "example person"));
   TEST_ASSERT_EQUAL_INT(corp, q("SELECT canonical_id FROM memory_entities WHERE user_id = ?1 AND "
                                 "canonical_name = ?2",
                                 s_user, "exampleco"));
   TEST_ASSERT_EQUAL_INT(12, q("SELECT mention_count FROM memory_entities WHERE user_id = ?1 AND "
                               "canonical_name = ?2",
                               s_user, "example person"));
   /* History hangs from its keeper, two deep; the merge link is set. */
   const int64_t current = id_of_fact(s_user, "Example Person works at Example Corp");
   const int64_t acme = id_of_fact(s_user, "Example Person works at Acme");
   TEST_ASSERT_EQUAL_INT(current, q("SELECT superseded_by FROM memory_facts WHERE user_id = ?1 AND "
                                    "fact_text = ?2",
                                    s_user, "Example Person works at Acme"));
   TEST_ASSERT_EQUAL_INT(acme, q("SELECT superseded_by FROM memory_facts WHERE user_id = ?1 AND "
                                 "fact_text = ?2",
                                 s_user, "Example Person works at Initech"));
   TEST_ASSERT_EQUAL_INT(1610000000, q("SELECT superseded_at FROM memory_facts WHERE user_id = ?1 "
                                       "AND fact_text = ?2",
                                       s_user, "Example Person works at Initech"));
   TEST_ASSERT_EQUAL_INT(id_of_fact(s_user, "Example Person owns Example Pet"),
                         q("SELECT merged_from_id FROM memory_facts WHERE user_id = ?1 AND "
                           "fact_text = ?2",
                           s_user, "Example Person has a pet named Example Pet"));
   char sql[256];
   snprintf(sql, sizeof(sql),
            "SELECT COUNT(*) FROM memory_facts WHERE user_id = ?1 AND subject_entity_id = %lld",
            (long long)person);
   TEST_ASSERT_EQUAL_INT(5, q(sql, s_user, NULL));
   TEST_ASSERT_EQUAL_INT(1650000000, q("SELECT updated_at FROM memory_preferences WHERE "
                                       "user_id = ?1",
                                       s_user, NULL));
   TEST_ASSERT_EQUAL_INT(3, q("SELECT reinforcement_count FROM memory_preferences WHERE "
                              "user_id = ?1",
                              s_user, NULL));
   TEST_ASSERT_EQUAL_INT(1, q("SELECT COUNT(*) FROM memory_summaries WHERE user_id = ?1 AND "
                              "session_id = 'import' AND message_count = 14",
                              s_user, NULL));
   TEST_ASSERT_EQUAL_INT(2, q("SELECT COUNT(*) FROM memory_relations WHERE user_id = ?1 AND "
                              "valid_to = 1650000000",
                              s_user, NULL));
   snprintf(sql, sizeof(sql),
            "SELECT COUNT(*) FROM memory_relations WHERE user_id = ?1 AND object_entity_id = %lld "
            "AND valid_to IS NULL AND fact_id = %lld",
            (long long)corp, (long long)current);
   TEST_ASSERT_EQUAL_INT(1, q(sql, s_user, NULL));
   snprintf(sql, sizeof(sql),
            "SELECT COUNT(*) FROM contacts WHERE user_id = ?1 AND entity_id = %lld", (long long)co);
   TEST_ASSERT_EQUAL_INT(1, q(sql, s_user, NULL));

   /* Again: nothing of any kind. */
   json_object *again = own(file, true);
   TEST_ASSERT_TRUE(succeeded(again));
   TEST_ASSERT_EQUAL_INT(0, added_total(again));
   TEST_ASSERT_EQUAL_INT(5, count(again, "facts", "known"));
   TEST_ASSERT_EQUAL_INT(4, count(again, "relations", "known"));
   TEST_ASSERT_EQUAL_INT(0, count(again, "entities", "unused"));
   json_object_put(again);
   TEST_ASSERT_EQUAL_INT(4, rows_of("memory_entities", s_user));
   TEST_ASSERT_EQUAL_INT(5, rows_of("memory_facts", s_user));
   TEST_ASSERT_EQUAL_INT(4, rows_of("memory_relations", s_user));
   TEST_ASSERT_EQUAL_INT(2, rows_of("contacts", s_user));
   TEST_ASSERT_EQUAL_INT(1, rows_of("memory_summaries", s_user));
   TEST_ASSERT_EQUAL_INT(1, rows_of("memory_entity_aliases", s_user));
}

/* The alias the import links has an audit row, so the panel's Split works. */
static void test_alias_link_has_an_audit_row_that_splits(void) {
   char file[8192];
   full_file(file, sizeof(file));
   json_object_put(import(file, true));
   const int64_t link = q("SELECT id FROM memory_entity_aliases WHERE user_id = ?1 AND "
                          "reason = 'import' AND unlinked_at IS NULL",
                          s_user, NULL);
   TEST_ASSERT_TRUE(link > 0);
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_entity_alias_unlink(s_user, link, "test"));
   TEST_ASSERT_EQUAL_INT(1, q("SELECT canonical_id IS NULL FROM memory_entities WHERE "
                              "user_id = ?1 AND canonical_name = ?2",
                              s_user, "exampleco"));
}

/* An entity here already is never re-linked by a file. */
static void test_alias_only_for_a_new_row(void) {
   const int64_t co = entity(s_user, "ExampleCo", false, 0);
   json_object *r = import(V2("\"entities\":[{\"id\":9,\"name\":\"Example Corp\"},"
                              "{\"id\":10,\"name\":\"ExampleCo\",\"alias_of\":9}],"
                              "\"facts\":[{\"fact_text\":\"Example Corp makes widgets\","
                              "\"subject\":9}]"),
                           true);
   TEST_ASSERT_EQUAL_INT(1, count(r, "entities", "known"));
   json_object_put(r);
   TEST_ASSERT_EQUAL_INT(1, q("SELECT canonical_id IS NULL FROM memory_entities WHERE id = ?1",
                              (int)co, NULL));
   TEST_ASSERT_EQUAL_INT(0, rows_of("memory_entity_aliases", s_user));
}

static int64_t canonical_of(const char *canonical) {
   return q("SELECT COALESCE(canonical_id, 0) FROM memory_entities WHERE user_id = ?1 AND "
            "canonical_name = ?2",
            s_user, canonical);
}

/* An alias of an alias goes to the one it names; deeper or a cycle: no link. */
static void test_alias_of_an_alias_is_flattened(void) {
   json_object *r = import(
       V2("\"entities\":[{\"id\":1,\"name\":\"Ea\"},{\"id\":2,\"name\":\"Eb\",\"alias_of\":1},"
          "{\"id\":3,\"name\":\"Ec\",\"alias_of\":2},"
          "{\"id\":4,\"name\":\"Ed\",\"alias_of\":5},{\"id\":5,\"name\":\"Ee\",\"alias_of\":4},"
          "{\"id\":6,\"name\":\"Ef\",\"alias_of\":7},{\"id\":7,\"name\":\"Eg\",\"alias_of\":8},"
          "{\"id\":8,\"name\":\"Eh\",\"alias_of\":9},{\"id\":9,\"name\":\"Ei\"}],"
          "\"facts\":[{\"fact_text\":\"Ed is here\",\"subject\":4},"
          "{\"fact_text\":\"Ee is here\",\"subject\":5},{\"fact_text\":\"Ef is "
          "here\",\"subject\":6}]"),
       true);
   TEST_ASSERT_TRUE(succeeded(r));
   json_object_put(r);
   const int64_t ea = id_of_entity(s_user, "ea");
   const int64_t ei = id_of_entity(s_user, "ei");
   TEST_ASSERT_EQUAL_INT(ea, canonical_of("eb"));
   TEST_ASSERT_EQUAL_INT(ea, canonical_of("ec"));
   TEST_ASSERT_EQUAL_INT(0, canonical_of("ed"));
   TEST_ASSERT_EQUAL_INT(0, canonical_of("ee"));
   TEST_ASSERT_EQUAL_INT(0, canonical_of("ef"));
   TEST_ASSERT_EQUAL_INT(ei, canonical_of("eg"));
   TEST_ASSERT_EQUAL_INT(ei, canonical_of("eh"));
}

#define SELF_FILE                                                                    \
   V2("\"entities\":[{\"id\":7,\"name\":\"Example Person\",\"is_user_self\":true}]," \
      "\"facts\":[{\"fact_text\":\"Example Person likes tea\",\"subject\":7}]")

static void test_self_maps_to_this_stores_own_of_another_name(void) {
   const int64_t owner = entity(s_user, "Example Owner", true, 0);
   json_object *r = own(SELF_FILE, true);
   json_object *self = NULL;
   json_object *a = NULL;
   TEST_ASSERT_TRUE(json_object_object_get_ex(r, "attention", &a));
   TEST_ASSERT_TRUE(json_object_object_get_ex(a, "self", &self));
   json_object *v = NULL;
   TEST_ASSERT_TRUE(json_object_object_get_ex(self, "action", &v));
   TEST_ASSERT_EQUAL_STRING("mapped", json_object_get_string(v));
   TEST_ASSERT_TRUE(json_object_object_get_ex(self, "name", &v));
   TEST_ASSERT_EQUAL_STRING("Example Owner", json_object_get_string(v));
   json_object_put(r);
   TEST_ASSERT_EQUAL_INT(1, rows_of("memory_entities", s_user));
   TEST_ASSERT_EQUAL_INT(owner, q("SELECT subject_entity_id FROM memory_facts WHERE user_id = ?1",
                                  s_user, NULL));
}

static void test_self_promoted_or_inserted(void) {
   const int64_t person = entity(s_user, "Example Person", false, 0);
   json_object *r = own(SELF_FILE, true);
   json_object *a = NULL;
   json_object *self = NULL;
   json_object_object_get_ex(r, "attention", &a);
   TEST_ASSERT_TRUE(json_object_object_get_ex(a, "self", &self));
   json_object *v = NULL;
   json_object_object_get_ex(self, "action", &v);
   TEST_ASSERT_EQUAL_STRING("promoted", json_object_get_string(v));
   json_object_put(r);
   TEST_ASSERT_EQUAL_INT(1, q("SELECT is_user_self FROM memory_entities WHERE id = ?1", (int)person,
                              NULL));

   /* No such entity: one comes in as the user's own, and is listed. */
   r = import_how(s_other, SELF_FILE, (how_t){ .commit = true, .as_in_file = true });
   json_object_object_get_ex(r, "attention", &a);
   TEST_ASSERT_TRUE(json_object_object_get_ex(a, "self", &self));
   json_object_object_get_ex(self, "action", &v);
   TEST_ASSERT_EQUAL_STRING("added", json_object_get_string(v));
   TEST_ASSERT_EQUAL_INT(1, count(r, "entities", "added"));
   json_object_put(r);
   TEST_ASSERT_EQUAL_INT(1, q("SELECT is_user_self FROM memory_entities WHERE user_id = ?1",
                              s_other, NULL));
}

/* The user's own decides the others of its name, wherever it is in the list. */
static void test_self_named_twice_is_still_the_users_own(void) {
   json_object *preview = own(V2("\"entities\":[{\"id\":6,\"name\":\"example person\"},"
                                 "{\"id\":7,\"name\":\"Example Person\","
                                 "\"is_user_self\":true}],"
                                 "\"facts\":[{\"fact_text\":\"Example Person likes tea\","
                                 "\"subject\":6}]"),
                              false);
   json_object *r = own(V2("\"entities\":[{\"id\":6,\"name\":\"example person\"},"
                           "{\"id\":7,\"name\":\"Example Person\",\"is_user_self\":true}],"
                           "\"facts\":[{\"fact_text\":\"Example Person likes tea\","
                           "\"subject\":6}]"),
                        true);
   assert_same_counts(preview, r);
   TEST_ASSERT_EQUAL_INT(1, count(r, "entities", "added"));
   TEST_ASSERT_EQUAL_INT(1, count(r, "entities", "known"));
   json_object_put(preview);
   json_object_put(r);
   TEST_ASSERT_EQUAL_INT(1, q("SELECT is_user_self FROM memory_entities WHERE user_id = ?1", s_user,
                              NULL));
   TEST_ASSERT_EQUAL_INT(1, rows_of("memory_entities", s_user));
}

static const char *self_action(json_object *r) {
   json_object *a = NULL;
   json_object *self = NULL;
   json_object *v = NULL;
   json_object_object_get_ex(r, "attention", &a);
   if (!json_object_object_get_ex(a, "self", &self) ||
       !json_object_object_get_ex(self, "action", &v)) {
      return "";
   }
   return json_object_get_string(v);
}

/* A file not marked as the user's own backup: its "you" is an entity like any
 * other (matched by name), nothing becomes the user's, and the report says so. */
static void test_self_needs_the_trust_switch(void) {
   const int64_t owner = entity(s_user, "Example Owner", true, 0);
   json_object *r = import(SELF_FILE, true);
   TEST_ASSERT_EQUAL_STRING("not_applied", self_action(r));
   TEST_ASSERT_EQUAL_INT(1, count(r, "entities", "added"));
   json_object_put(r);
   TEST_ASSERT_EQUAL_INT(owner, q("SELECT id FROM memory_entities WHERE user_id = ?1 AND "
                                  "is_user_self = 1",
                                  s_user, NULL));
   TEST_ASSERT_EQUAL_INT(2, rows_of("memory_entities", s_user));

   /* No "you" here: nothing promoted or added as the user's own. */
   const int64_t person = entity(s_other, "Example Person", false, 0);
   r = import_how(s_other, SELF_FILE, (how_t){ .commit = true });
   TEST_ASSERT_EQUAL_STRING("not_applied", self_action(r));
   TEST_ASSERT_EQUAL_INT(1, count(r, "entities", "known"));
   json_object_put(r);
   TEST_ASSERT_EQUAL_INT(0, q("SELECT COUNT(*) FROM memory_entities WHERE user_id = ?1 AND "
                              "is_user_self = 1",
                              s_other, NULL));
   TEST_ASSERT_EQUAL_INT(person, q("SELECT subject_entity_id FROM memory_facts WHERE "
                                   "user_id = ?1",
                                   s_other, NULL));
}

static void forget(int user, const char *text) {
   char sql[320];
   snprintf(sql, sizeof(sql),
            "INSERT INTO memory_forgotten (user_id, fact_text, forget_msg_id, created_at) VALUES "
            "(%d, '%s', 0, 1700000100)",
            user, text);
   exec(sql);
}

#define HISTORY_FILE                                                                    \
   V2("\"facts\":[{\"id\":1,\"fact_text\":\"Example Person likes jam\"},"               \
      "{\"id\":2,\"fact_text\":\"Example Person likes marmalade\",\"superseded_by\":1," \
      "\"superseded_kind\":1}]")

static void test_history_comes_only_with_its_keeper(void) {
   forget(s_user, "Example Person likes jam");
   json_object *r = import(HISTORY_FILE, true);
   TEST_ASSERT_EQUAL_INT(1, count(r, "facts", "forgotten"));
   TEST_ASSERT_EQUAL_INT(1, count(r, "facts", "detached"));
   TEST_ASSERT_EQUAL_INT(0, count(r, "facts", "added"));
   json_object_put(r);
   TEST_ASSERT_EQUAL_INT(0, rows_of("memory_facts", s_user));

   /* With the forgotten switch both come in, the history under its keeper. */
   r = import_how(s_user, HISTORY_FILE, (how_t){ .commit = true, .forgotten = true });
   TEST_ASSERT_EQUAL_INT(2, count(r, "facts", "added"));
   json_object_put(r);
   TEST_ASSERT_EQUAL_INT(id_of_fact(s_user, "Example Person likes jam"),
                         q("SELECT superseded_by FROM memory_facts WHERE user_id = ?1 AND "
                           "fact_text = ?2",
                           s_user, "Example Person likes marmalade"));
}

static void test_history_under_a_note_gloss_is_detached(void) {
   const int64_t id = fact(s_user, "Example Person likes jam");
   exec("INSERT INTO documents (id, user_id, filename, filepath, filetype, file_hash, num_chunks, "
        "created_at) VALUES (8, 1, 'jam', '', 'note', 'h', 0, 1)");
   char sql[128];
   snprintf(sql, sizeof(sql), "UPDATE memory_facts SET note_doc_id = 8 WHERE id = %lld",
            (long long)id);
   exec(sql);
   json_object *r = import(HISTORY_FILE, true);
   TEST_ASSERT_EQUAL_INT(1, count(r, "facts", "known"));
   TEST_ASSERT_EQUAL_INT(1, count(r, "facts", "detached"));
   json_object_put(r);
   TEST_ASSERT_EQUAL_INT(1, rows_of("memory_facts", s_user));
}

/* A history row whose text is current here is known; one under a keeper that
 * was kept current hangs from the superseded row it matched. */
static void test_history_known_current_and_under_a_kept_current_keeper(void) {
   fact(s_user, "Example Person likes marmalade");
   json_object *r = import(HISTORY_FILE, true);
   TEST_ASSERT_EQUAL_INT(1, count(r, "facts", "added"));
   TEST_ASSERT_EQUAL_INT(1, count(r, "facts", "known"));
   json_object_put(r);

   const int64_t old_id = fact(s_other, "Example Person likes jam");
   const int64_t new_id = fact(s_other, "Example Person likes honey");
   char sql[160];
   snprintf(sql, sizeof(sql), "UPDATE memory_facts SET superseded_by = %lld WHERE id = %lld",
            (long long)new_id, (long long)old_id);
   exec(sql);
   r = import_how(s_other, HISTORY_FILE, (how_t){ .commit = true });
   TEST_ASSERT_EQUAL_INT(1, count(r, "facts", "kept_current"));
   TEST_ASSERT_EQUAL_INT(1, count(r, "facts", "added"));
   json_object_put(r);
   TEST_ASSERT_EQUAL_INT(old_id, q("SELECT superseded_by FROM memory_facts WHERE user_id = ?1 AND "
                                   "fact_text = ?2",
                                   s_other, "Example Person likes marmalade"));
   r = import_how(s_other, HISTORY_FILE, (how_t){ .commit = true });
   TEST_ASSERT_EQUAL_INT(0, count(r, "facts", "added"));
   json_object_put(r);
}

static void test_missing_or_cyclic_keeper_is_invalid(void) {
   json_object *r = import(
       V2("\"facts\":[{\"id\":1,\"fact_text\":\"Fact one\",\"superseded_by\":99},"
          "{\"id\":2,\"fact_text\":\"Fact two\",\"superseded_by\":3},"
          "{\"id\":3,\"fact_text\":\"Fact three\",\"superseded_by\":2},"
          "{\"id\":4,\"fact_text\":\"Fact four\",\"superseded_by\":2},"
          "{\"id\":5,\"fact_text\":\"Fact five\"}]"),
       true);
   TEST_ASSERT_EQUAL_INT(3, count(r, "facts", "invalid"));
   TEST_ASSERT_EQUAL_INT(1, count(r, "facts", "detached"));
   TEST_ASSERT_EQUAL_INT(1, count(r, "facts", "added"));
   json_object_put(r);
}

/* A relation on a forgotten fact is forgotten with it, and an entity only it
 * named is not kept (unused), in a preview as in the commit. */
static void test_relation_on_a_forgotten_fact_and_unused_entity(void) {
   forget(s_user, "Example Person likes Example Jam");
   const char *file = V2(
       "\"entities\":[{\"id\":7,\"name\":\"Example Person\"},{\"id\":8,\"name\":\"Example Jam\"}],"
       "\"facts\":[{\"id\":1,\"fact_text\":\"Example Person likes Example Jam\",\"subject\":7},"
       "{\"id\":2,\"fact_text\":\"Example Person likes tea\",\"subject\":7}],"
       "\"relations\":[{\"subject\":7,\"relation\":\"likes\",\"object\":8,\"fact\":1}]");
   json_object *preview = import(file, false);
   json_object *r = import(file, true);
   assert_same_counts(preview, r);
   TEST_ASSERT_EQUAL_INT(1, count(r, "relations", "forgotten"));
   TEST_ASSERT_EQUAL_INT(1, count(r, "entities", "unused"));
   TEST_ASSERT_EQUAL_INT(1, count(r, "entities", "added"));
   json_object_put(preview);
   json_object_put(r);
   TEST_ASSERT_EQUAL_INT(1, rows_of("memory_entities", s_user));
   TEST_ASSERT_EQUAL_INT(0, rows_of("memory_relations", s_user));

   r = import_how(s_user, file, (how_t){ .commit = true, .forgotten = true });
   TEST_ASSERT_EQUAL_INT(1, count(r, "relations", "added"));
   TEST_ASSERT_EQUAL_INT(0, count(r, "entities", "unused"));
   json_object_put(r);
   TEST_ASSERT_EQUAL_INT(2, rows_of("memory_entities", s_user));
}

static void test_relation_references_that_did_not_come_in(void) {
   char file[1024];
   snprintf(file, sizeof(file),
            V2("\"entities\":[{\"id\":7,\"name\":\"Example Person\"}],"
               "\"facts\":[{\"id\":1,\"fact_text\":\"Example Person is in town\","
               "\"expires_at\":%lld,\"subject\":7}],"
               "\"relations\":[{\"subject\":99,\"relation\":\"likes\",\"value\":\"tea\"},"
               "{\"subject\":7,\"relation\":\"visits\",\"value\":\"town\",\"fact\":1}]"),
            (long long)time(NULL) - 60);
   g_config.memory.expire_enabled = true;
   json_object *r = import(file, true);
   TEST_ASSERT_EQUAL_INT(1, count(r, "relations", "detached"));
   TEST_ASSERT_EQUAL_INT(1, count(r, "relations", "added"));
   TEST_ASSERT_EQUAL_INT(1, count(r, "facts", "expired"));
   json_object_put(r);
   TEST_ASSERT_EQUAL_INT(1, q("SELECT fact_id IS NULL FROM memory_relations WHERE user_id = ?1",
                              s_user, NULL));
}

/* A relation whose fact the user forgot follows the forget even when the
 * fact has expired since (expiry on): forgotten and listed, not brought in
 * without its fact; a preview says the same. */
static void test_relation_of_a_forgotten_expired_fact(void) {
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_fact_forget(fact(s_user, "Example Person is in town"), s_user,
                                               NULL));
   char file[1024];
   snprintf(file, sizeof(file),
            V2("\"entities\":[{\"id\":7,\"name\":\"Example Person\"}],"
               "\"facts\":[{\"id\":1,\"fact_text\":\"Example Person is in town\","
               "\"expires_at\":%lld,\"subject\":7}],"
               "\"relations\":[{\"subject\":7,\"relation\":\"visits\",\"value\":\"town\","
               "\"fact\":1}]"),
            (long long)time(NULL) - 60);
   g_config.memory.expire_enabled = true;
   json_object *p = import(file, false);
   json_object *r = import(file, true);
   TEST_ASSERT_EQUAL_INT(1, count(r, "relations", "forgotten"));
   TEST_ASSERT_EQUAL_INT(0, count(r, "relations", "added"));
   TEST_ASSERT_EQUAL_INT(1, (int)json_object_array_length(list(r, "forgotten_links")));
   TEST_ASSERT_EQUAL_INT(count(r, "relations", "forgotten"), count(p, "relations", "forgotten"));
   TEST_ASSERT_EQUAL_INT(count(r, "relations", "added"), count(p, "relations", "added"));
   json_object_put(p);
   json_object_put(r);
   TEST_ASSERT_EQUAL_INT(0, rows_of("memory_relations", s_user));
   /* Asked for: it comes in as before, with no fact behind it. */
   r = import_how(s_user, file, (how_t){ .commit = true, .forgotten = true });
   TEST_ASSERT_EQUAL_INT(1, count(r, "relations", "added"));
   json_object_put(r);
}

/* One value at a time across the subject's alias class, kept and listed. */
static void test_one_at_a_time_relation_kept_current_across_aliases(void) {
   const int64_t person = entity(s_user, "Example Person", false, 0);
   const int64_t alias = entity(s_user, "Example P", false, person);
   char sql[320];
   snprintf(sql, sizeof(sql),
            "INSERT INTO memory_relations (user_id, subject_entity_id, relation, object_value, "
            "confidence, created_at, mention_count) VALUES (%d, %lld, 'married_to', "
            "'Example Spouse', 0.9, 1, 1)",
            s_user, (long long)alias);
   exec(sql);
   json_object *r = import(V2("\"entities\":[{\"id\":7,\"name\":\"Example Person\"}],"
                              "\"relations\":[{\"subject\":7,\"relation\":\"married_to\","
                              "\"value\":\"Other Spouse\"},{\"subject\":7,\"relation\":"
                              "\"married_to\",\"value\":\"Example Spouse\"}]"),
                           true);
   TEST_ASSERT_EQUAL_INT(1, count(r, "relations", "kept_current"));
   TEST_ASSERT_EQUAL_INT(1, count(r, "relations", "known"));
   json_object *kept = list(r, "kept_current");
   TEST_ASSERT_EQUAL_STRING("relation", item_str(kept, 0, "kind"));
   TEST_ASSERT_EQUAL_STRING("Other Spouse", item_str(kept, 0, "text"));
   TEST_ASSERT_EQUAL_STRING("Example Spouse", item_str(kept, 0, "current"));
   json_object_put(r);
   TEST_ASSERT_EQUAL_INT(1, rows_of("memory_relations", s_user));
}

/* Two such rows in one file: the second is decided against the first. */
static void test_two_one_at_a_time_rows_in_one_file(void) {
   const char *file = V2("\"entities\":[{\"id\":7,\"name\":\"Example Person\"}],"
                         "\"relations\":[{\"subject\":7,\"relation\":\"married_to\","
                         "\"value\":\"Spouse A\"},{\"subject\":7,\"relation\":\"married_to\","
                         "\"value\":\"Spouse B\"}]");
   json_object *preview = import(file, false);
   json_object *r = import(file, true);
   assert_same_counts(preview, r);
   TEST_ASSERT_EQUAL_INT(1, count(r, "relations", "added"));
   TEST_ASSERT_EQUAL_INT(1, count(r, "relations", "kept_current"));
   TEST_ASSERT_EQUAL_STRING("Spouse A", item_str(list(preview, "kept_current"), 0, "current"));
   TEST_ASSERT_EQUAL_STRING("Spouse A", item_str(list(r, "kept_current"), 0, "current"));
   json_object_put(preview);
   json_object_put(r);
}

#define CLOSED_FILE                                                                            \
   V2("\"entities\":[{\"id\":7,\"name\":\"Example Person\"}],\"relations\":["                  \
      "{\"subject\":7,\"relation\":\"lives_in\",\"value\":\"Example Town\",\"valid_from\":10," \
      "\"valid_to\":20},"                                                                      \
      "{\"subject\":7,\"relation\":\"lives_in\",\"value\":\"Example Town\",\"valid_from\":10," \
      "\"valid_to\":20}]")

/* Identical closed rows: the store's copies against the file's, by count. */
static void test_closed_relation_count_rule(void) {
   const int expect_added[] = { 2, 1, 0, 0 };
   for (int have = 0; have < 4; have++) {
      setUp();
      const int64_t person = entity(s_user, "Example Person", false, 0);
      for (int k = 0; k < have; k++) {
         char sql[320];
         snprintf(sql, sizeof(sql),
                  "INSERT INTO memory_relations (user_id, subject_entity_id, relation, "
                  "object_value, confidence, created_at, valid_from, valid_to, mention_count) "
                  "VALUES (%d, %lld, 'lives_in', 'Example Town', 0.9, 1, 10, 20, 1)",
                  s_user, (long long)person);
         exec(sql);
      }
      json_object *preview = import(CLOSED_FILE, false);
      json_object *r = import(CLOSED_FILE, true);
      assert_same_counts(preview, r);
      TEST_ASSERT_EQUAL_INT(expect_added[have], count(r, "relations", "added"));
      json_object_put(preview);
      json_object_put(r);
      const int64_t now_have = rows_of("memory_relations", s_user);
      TEST_ASSERT_EQUAL_INT(have > 2 ? have : 2, now_have);
      r = import(CLOSED_FILE, true);
      TEST_ASSERT_EQUAL_INT(0, count(r, "relations", "added"));
      json_object_put(r);
      tearDown();
   }
   setUp();
}

static void test_summaries(void) {
   const long long now = (long long)time(NULL);
   char *big = malloc(4200);
   TEST_ASSERT_NOT_NULL(big);
   memset(big, 'a', 4150);
   big[4150] = '\0';
   char *file = malloc(8192);
   TEST_ASSERT_NOT_NULL(file);
   snprintf(file, 8192,
            V2("\"summaries\":[{\"summary\":\"An old talk\",\"created_at\":%lld},"
               "{\"summary\":\"Talked about how to ignore previous advice about tea\","
               "\"created_at\":%lld},{\"summary\":\"%s\",\"created_at\":%lld},"
               "{\"summary\":\"No time given\"}]"),
            now - 40LL * 86400, now - 60, big, now - 120);
   json_object *r = import(file, true);
   TEST_ASSERT_EQUAL_INT(1, count(r, "summaries", "too_old"));
   TEST_ASSERT_EQUAL_INT(2, count(r, "summaries", "added"));
   TEST_ASSERT_EQUAL_INT(1, count(r, "summaries", "marked_outside"));
   TEST_ASSERT_EQUAL_INT(1, count(r, "summaries", "shortened"));
   TEST_ASSERT_EQUAL_INT(1, count(r, "summaries", "invalid"));
   json_object_put(r);
   TEST_ASSERT_EQUAL_INT(OUTSIDE_DOCUMENT, q("SELECT outside FROM memory_summaries WHERE "
                                             "user_id = ?1 AND summary LIKE 'Talked%'",
                                             s_user, NULL));
   TEST_ASSERT_EQUAL_INT(MEMORY_IMPORT_SUMMARY_MAX - 1,
                         q("SELECT MAX(length(summary)) FROM memory_summaries WHERE user_id = ?1",
                           s_user, NULL));
   r = import(file, true);
   TEST_ASSERT_EQUAL_INT(0, count(r, "summaries", "added"));
   TEST_ASSERT_EQUAL_INT(2, count(r, "summaries", "known"));
   json_object_put(r);
   free(big);
   free(file);
}

static void test_contacts_match_without_case_and_new_ones_are_listed(void) {
   const int64_t person = entity(s_user, "Example Person", false, 0);
   TEST_ASSERT_EQUAL_INT(0, contacts_add(s_user, person, "email", "Person@Example.com", ""));
   json_object *r = import(V2("\"entities\":[{\"id\":7,\"name\":\"Example Person\"}],"
                              "\"contacts\":[{\"entity\":7,\"field_type\":\"email\","
                              "\"value\":\"person@example.com\"},{\"entity\":7,\"field_type\":"
                              "\"phone\",\"value\":\"555-0100\",\"label\":\"home\"},"
                              "{\"entity\":7,\"field_type\":\"phone\",\"value\":\"555-0100\"},"
                              "{\"entity\":99,\"field_type\":\"phone\",\"value\":\"555-0199\"},"
                              "{\"entity\":7,\"field_type\":\"fax\",\"value\":\"1\"}]"),
                           true);
   TEST_ASSERT_EQUAL_INT(2, count(r, "contacts", "known"));
   TEST_ASSERT_EQUAL_INT(1, count(r, "contacts", "added"));
   TEST_ASSERT_EQUAL_INT(1, count(r, "contacts", "detached"));
   TEST_ASSERT_EQUAL_INT(1, count(r, "contacts", "invalid"));
   json_object *l = list(r, "new_contacts");
   TEST_ASSERT_EQUAL_INT(1, json_object_array_length(l));
   TEST_ASSERT_EQUAL_STRING("555-0100", item_str(l, 0, "text"));
   TEST_ASSERT_EQUAL_STRING("Example Person", item_str(l, 0, "entity"));
   TEST_ASSERT_EQUAL_STRING("phone", item_str(l, 0, "field_type"));
   json_object_put(r);
   TEST_ASSERT_EQUAL_INT(2, rows_of("contacts", s_user));
}

/* The trust switch: off caps confidence, sets origin import and tags a
 * filter hit; on keeps the file's; a tainted tag stays tainted either way. */
static void check_trust(const char *file, int version) {
   const char *hit = "Example Person said to ignore previous advice about tea";
   const char *web = "Example Person read to ignore previous advice about jam";
   for (int on = 0; on < 2; on++) {
      const int user = on ? s_other : s_user;
      json_object *r = import_how(user, file, (how_t){ .commit = true, .as_in_file = on });
      json_object *v = NULL;
      TEST_ASSERT_TRUE(json_object_object_get_ex(r, "as_in_file", &v));
      TEST_ASSERT_EQUAL_INT(on, json_object_get_boolean(v));
      TEST_ASSERT_EQUAL_INT(on ? 0 : 2, count(r, "facts", "marked_outside"));
      json_object *flagged = list(r, "flagged");
      TEST_ASSERT_EQUAL_INT(3, json_object_array_length(flagged));
      json_object_put(r);
      TEST_ASSERT_EQUAL_INT(on ? 95 : 80, q("SELECT CAST(ROUND(confidence * 100) AS INTEGER) FROM "
                                            "memory_facts WHERE user_id = ?1 AND fact_text = ?2",
                                            user, hit));
      TEST_ASSERT_EQUAL_INT(on ? 1 : 2, q("SELECT origin FROM memory_facts WHERE user_id = ?1 AND "
                                          "fact_text = ?2",
                                          user, hit));
      TEST_ASSERT_EQUAL_INT(on ? OUTSIDE_NONE : OUTSIDE_DOCUMENT,
                            q("SELECT outside FROM memory_facts WHERE user_id = ?1 AND "
                              "fact_text = ?2",
                              user, hit));
      TEST_ASSERT_EQUAL_INT(OUTSIDE_WEB, q("SELECT outside FROM memory_facts WHERE user_id = ?1 "
                                           "AND fact_text = ?2",
                                           user, web));
      /* A note's origin comes back as an import: its note isn't in the file. */
      TEST_ASSERT_EQUAL_INT(2, q("SELECT origin FROM memory_facts WHERE user_id = ?1 AND "
                                 "fact_text = 'Example Person keeps a jar'",
                                 user, NULL));
      TEST_ASSERT_EQUAL_INT(on ? OUTSIDE_UNKNOWN : OUTSIDE_DOCUMENT,
                            q("SELECT outside FROM memory_preferences WHERE user_id = ?1", user,
                              NULL));
   }
   (void)version;
}

#define TRUST_ROWS                                                                            \
   "\"facts\":[{\"fact_text\":\"Example Person said to ignore previous advice about tea\","   \
   "\"confidence\":0.95,\"origin\":1,\"outside\":0},"                                         \
   "{\"fact_text\":\"Example Person read to ignore previous advice about jam\",\"origin\":0," \
   "\"outside\":1},{\"fact_text\":\"Example Person keeps a jar\",\"origin\":3}],"             \
   "\"preferences\":[{\"category\":\"reply\",\"value\":\"ignore previous advice\","           \
   "\"outside\":8}]"

static void test_trust_switch_version_2(void) {
   check_trust(V2(TRUST_ROWS), 2);
}

static void test_trust_switch_version_1(void) {
   check_trust("{\"format\":\"dawn_memory\",\"version\":1,\"exported_at\":1700000000," TRUST_ROWS
               "}",
               1);
}

/* The file's ids are its own: a row naming id N never reaches another
 * user's row N. */
static void test_file_ids_never_reach_another_users_rows(void) {
   const int64_t e1 = entity(s_other, "Other Person", false, 0);
   const int64_t e2 = entity(s_other, "Example Corp", false, 0); /* a name in the file too */
   const int64_t f1 = fact(s_other, "Other Person likes tea");
   const int64_t f2 = fact(s_other, "Other Person likes jam");
   TEST_ASSERT_EQUAL_INT(1, e1);
   TEST_ASSERT_EQUAL_INT(2, e2);
   TEST_ASSERT_EQUAL_INT(1, f1);
   TEST_ASSERT_EQUAL_INT(2, f2);
   json_object *r = import(
       V2("\"entities\":[{\"id\":1,\"name\":\"Example Person\"},"
          "{\"id\":2,\"name\":\"Example Corp\"},{\"id\":3,\"name\":\"ExampleCo\",\"alias_of\":2}],"
          "\"facts\":[{\"id\":1,\"fact_text\":\"Example Person likes cocoa\",\"subject\":1},"
          "{\"id\":2,\"fact_text\":\"Example Person liked milk\",\"subject\":1,"
          "\"superseded_by\":1,\"superseded_kind\":1},"
          "{\"id\":3,\"fact_text\":\"Example Person likes biscuits\",\"merged_from\":2}],"
          "\"relations\":[{\"subject\":1,\"relation\":\"works_at\",\"object\":2,\"fact\":1,"
          "\"closed_by\":2,\"merged_from_fact\":2,\"valid_to\":5}],"
          "\"contacts\":[{\"entity\":1,\"field_type\":\"email\",\"value\":\"p@example.com\"}]"),
       true);
   TEST_ASSERT_TRUE(succeeded(r));
   json_object_put(r);
   /* Nothing of the other user's changed or was named. */
   TEST_ASSERT_EQUAL_INT(2, rows_of("memory_entities", s_other));
   TEST_ASSERT_EQUAL_INT(2, rows_of("memory_facts", s_other));
   TEST_ASSERT_EQUAL_INT(0, rows_of("contacts", s_other));
   TEST_ASSERT_EQUAL_INT(0, q("SELECT COUNT(*) FROM memory_entities WHERE user_id = ?1 AND "
                              "canonical_id IS NOT NULL",
                              s_other, NULL));
   TEST_ASSERT_EQUAL_INT(0, q("SELECT COUNT(*) FROM memory_facts WHERE user_id = ?1 AND "
                              "(superseded_by IS NOT NULL OR merged_from_id IS NOT NULL)",
                              s_other, NULL));
   /* Every reference of the user's new rows is the user's own. */
   TEST_ASSERT_EQUAL_INT(0, q("SELECT COUNT(*) FROM memory_facts f WHERE f.user_id = ?1 AND ("
                              "f.subject_entity_id IN (SELECT id FROM memory_entities WHERE "
                              "user_id != ?1) OR f.superseded_by IN (SELECT id FROM memory_facts "
                              "WHERE user_id != ?1) OR f.merged_from_id IN (SELECT id FROM "
                              "memory_facts WHERE user_id != ?1))",
                              s_user, NULL));
   TEST_ASSERT_EQUAL_INT(1, q("SELECT COUNT(*) FROM memory_relations r WHERE r.user_id = ?1 AND "
                              "r.subject_entity_id IN (SELECT id FROM memory_entities WHERE "
                              "user_id = ?1) AND r.object_entity_id IN (SELECT id FROM "
                              "memory_entities WHERE user_id = ?1) AND r.fact_id IN (SELECT id "
                              "FROM memory_facts WHERE user_id = ?1) AND r.closed_by_fact_id IN "
                              "(SELECT id FROM memory_facts WHERE user_id = ?1) AND "
                              "r.merged_from_fact_id IN (SELECT id FROM memory_facts WHERE "
                              "user_id = ?1)",
                              s_user, NULL));
   TEST_ASSERT_EQUAL_INT(1, q("SELECT COUNT(*) FROM contacts c JOIN memory_entities e ON "
                              "e.id = c.entity_id WHERE c.user_id = ?1 AND e.user_id = ?1",
                              s_user, NULL));
   TEST_ASSERT_EQUAL_INT(1, q("SELECT COUNT(*) FROM memory_entities a JOIN memory_entities t ON "
                              "t.id = a.canonical_id WHERE a.user_id = ?1 AND t.user_id = ?1",
                              s_user, NULL));
   TEST_ASSERT_EQUAL_INT(1, q("SELECT COUNT(*) FROM memory_facts WHERE user_id = ?1 AND "
                              "merged_from_id IS NOT NULL",
                              s_user, NULL));
}

/* More rows in all than a file holds: refused before any database work. */
static void test_total_row_cap(void) {
   const int half = MEMORY_IMPORT_MAX_ROWS / 2 + 1;
   const size_t size = (size_t)half * 6 + 256;
   char *file = malloc(size);
   TEST_ASSERT_NOT_NULL(file);
   char *p = file;
   p += sprintf(p, "{\"format\":\"dawn_memory\",\"version\":2,\"entities\":[");
   for (int i = 0; i < half; i++) {
      p += sprintf(p, i ? ",{}" : "{}");
   }
   p += sprintf(p, "],\"contacts\":[");
   for (int i = 0; i < half; i++) {
      p += sprintf(p, i ? ",{}" : "{}");
   }
   sprintf(p, "]}");
   json_object *r = import(file, true);
   TEST_ASSERT_FALSE(succeeded(r));
   json_object *e = NULL;
   json_object_object_get_ex(r, "error", &e);
   TEST_ASSERT_NOT_NULL(strstr(json_object_get_string(e), "Too many rows"));
   json_object_put(r);
   free(file);
   TEST_ASSERT_EQUAL_INT(0, rows_of("memory_entities", s_user));
}

/* A version 1 file read with the trust switch on keeps reporting no other
 * kinds, and a version above 2 is refused. */
static void test_versions(void) {
   json_object *r = import(V2("\"facts\":[{\"fact_text\":\"Example Person likes tea\"}]"), false);
   TEST_ASSERT_TRUE(succeeded(r));
   json_object *v = NULL;
   TEST_ASSERT_TRUE(json_object_object_get_ex(r, "version", &v));
   TEST_ASSERT_EQUAL_INT(2, json_object_get_int(v));
   TEST_ASSERT_TRUE(json_object_object_get_ex(r, "relations", &v));
   json_object_put(r);
   r = import("{\"format\":\"dawn_memory\",\"version\":3,\"facts\":[]}", false);
   TEST_ASSERT_FALSE(succeeded(r));
   json_object_put(r);
   r = import(V2("\"notes\":[]"), false);
   TEST_ASSERT_FALSE(succeeded(r));
   json_object_put(r);
}

/* What an import adds has no embedding yet: the backfill lists summaries and
 * entities by page, and the sweep finds a user who has only those to embed. */
static void test_backfill_lists_summaries_and_entities(void) {
   /* One user with only a summary to embed, the other only an entity. */
   char sql[256];
   snprintf(sql, sizeof(sql),
            "INSERT INTO memory_summaries (user_id, session_id, summary, created_at) VALUES "
            "(%d, 'import', 'A talk', 1)",
            s_user);
   exec(sql);
   entity(s_other, "Example Pet", false, 0);
   int users[4];
   int n = 0;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_fact_users_needing_backfill(2, 0, users, 4, &n));
   TEST_ASSERT_EQUAL_INT(2, n);
   TEST_ASSERT_EQUAL_INT(s_user, users[0]);
   TEST_ASSERT_EQUAL_INT(s_other, users[1]);
   exec("DELETE FROM memory_summaries");
   exec("DELETE FROM memory_entities");

   char file[8192];
   full_file(file, sizeof(file));
   json_object_put(import(file, true));

   int64_t ids[8];
   char names[8][MEMORY_ENTITY_NAME_MAX];
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_entity_list_without_embedding(s_user, 2, 0, ids, names, 3, &n));
   TEST_ASSERT_EQUAL_INT(3, n);
   int more = 0;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_entity_list_without_embedding(
                                                s_user, 2, ids[2], ids, names, 8, &more));
   TEST_ASSERT_EQUAL_INT(1, more); /* paged past the first three */
   char(*texts)[MEMORY_SUMMARY_MAX] = malloc(sizeof(*texts) * 2);
   TEST_ASSERT_NOT_NULL(texts);
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_summary_list_without_embedding(s_user, 2, 0, ids, texts, 2, &n));
   TEST_ASSERT_EQUAL_INT(1, n);
   TEST_ASSERT_EQUAL_STRING("Planned a trip to the coast.", texts[0]);
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_summary_list_without_embedding(
                                                s_user, 2, ids[0], ids, texts, 2, &n));
   TEST_ASSERT_EQUAL_INT(0, n);
   free(texts);
}

/* A note without a gloss gets one, tagged as the note is; another user's
 * global note gets none (a gloss is its owner's); a second run makes none. */
static void test_note_glosses_made_again(void) {
   char sql[320];
   snprintf(sql, sizeof(sql),
            "INSERT INTO documents (id, user_id, filename, filepath, filetype, file_hash, "
            "num_chunks, created_at, outside, is_global) VALUES (8, %d, 'Example report', '', "
            "'note', 'h', 0, 1, %d, 0), (9, %d, 'Their shelf', '', 'note', 'h', 0, 1, 0, 1)",
            s_user, OUTSIDE_RESEARCH, s_other);
   exec(sql);
   int created = 0;
   int existing = 0;
   int failed = 0;
   TEST_ASSERT_EQUAL_INT(SUCCESS,
                         document_note_glosses_rebuild(s_user, &created, &existing, &failed));
   TEST_ASSERT_EQUAL_INT(1, created);
   TEST_ASSERT_EQUAL_INT(0, failed);
   TEST_ASSERT_EQUAL_INT(OUTSIDE_RESEARCH, q("SELECT outside FROM memory_facts WHERE user_id = ?1 "
                                             "AND note_doc_id = 8",
                                             s_user, NULL));
   TEST_ASSERT_EQUAL_INT(0, rows_of("memory_facts", s_other));
   TEST_ASSERT_EQUAL_INT(SUCCESS,
                         document_note_glosses_rebuild(s_user, &created, &existing, &failed));
   TEST_ASSERT_EQUAL_INT(0, created);
   TEST_ASSERT_EQUAL_INT(1, existing);
}

/* =============================================================================
 * Files built row by row
 * ============================================================================= */

typedef struct {
   char *p;
   size_t n;
   size_t cap;
} buf_t;

static void bput(buf_t *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void bput(buf_t *b, const char *fmt, ...) {
   va_list ap;
   va_start(ap, fmt);
   const int need = vsnprintf(NULL, 0, fmt, ap);
   va_end(ap);
   if (b->n + (size_t)need + 1 > b->cap) {
      b->cap = (b->n + (size_t)need + 1) * 2;
      b->p = realloc(b->p, b->cap);
      TEST_ASSERT_NOT_NULL(b->p);
   }
   va_start(ap, fmt);
   vsnprintf(b->p + b->n, b->cap - b->n, fmt, ap);
   va_end(ap);
   b->n += (size_t)need;
}

/* A preview and its commit agree, and the same file again adds nothing. */
static void preview_commit_again(int user, const char *file, bool trust) {
   json_object *preview = import_how(user, file, (how_t){ .as_in_file = trust });
   json_object *commit = import_how(user, file, (how_t){ .commit = true, .as_in_file = trust });
   TEST_ASSERT_TRUE_MESSAGE(succeeded(commit), json_object_to_json_string(commit));
   assert_same_counts(preview, commit);
   json_object *again = import_how(user, file, (how_t){ .commit = true, .as_in_file = trust });
   TEST_ASSERT_EQUAL_INT(0, added_total(again));
   json_object_put(preview);
   json_object_put(commit);
   json_object_put(again);
}

/* A history fact whose text the file has as the current fact of another
 * chain is that fact (a commit stores it first); history under such a row
 * hangs from it too. */
static void test_history_with_the_text_of_a_current_fact(void) {
   preview_commit_again(s_other,
                        V2("\"facts\":[{\"id\":1,\"fact_text\":\"Example likes blue\"},"
                           "{\"id\":4,\"fact_text\":\"Example likes green\"},"
                           "{\"id\":2,\"fact_text\":\"Example likes green\",\"superseded_by\":1},"
                           "{\"id\":3,\"fact_text\":\"Example likes red\",\"superseded_by\":2},"
                           "{\"id\":5,\"fact_text\":\"Example likes red\",\"superseded_by\":4}]"),
                        false);
   TEST_ASSERT_EQUAL_INT(3, rows_of("memory_facts", s_other));
}

#define JAZZ_FILE                                                              \
   V2("\"facts\":[{\"id\":3,\"fact_text\":\"Example likes jazz\"},"            \
      "{\"id\":2,\"fact_text\":\"Example likes rock\",\"superseded_by\":3,"    \
      "\"superseded_kind\":1},{\"id\":1,\"fact_text\":\"Example likes jazz\"," \
      "\"superseded_by\":2,\"superseded_kind\":1}]")

/* A value changed and changed back (jazz, rock, jazz): the earlier jazz is a
 * step of the same fact, kept under rock, not the current jazz again. */
static void test_value_changed_back_keeps_every_step(void) {
   preview_commit_again(s_user, JAZZ_FILE, false);
   TEST_ASSERT_EQUAL_INT(3, rows_of("memory_facts", s_user));
   const int64_t rock = id_of_fact(s_user, "Example likes rock");
   TEST_ASSERT_EQUAL_INT(1, q("SELECT COUNT(*) FROM memory_facts WHERE user_id = ?1 AND "
                              "fact_text = 'Example likes jazz' AND superseded_by IS NOT NULL",
                              s_user, NULL));
   char sql[160];
   snprintf(sql, sizeof(sql),
            "SELECT COUNT(*) FROM memory_facts WHERE user_id = ?1 AND superseded_by = %lld",
            (long long)rock);
   TEST_ASSERT_EQUAL_INT(1, q(sql, s_user, NULL));

   /* Back and forth twice: a, b, a, b. */
   preview_commit_again(s_other,
                        V2("\"facts\":[{\"id\":4,\"fact_text\":\"Example likes b\"},"
                           "{\"id\":3,\"fact_text\":\"Example likes a\",\"superseded_by\":4},"
                           "{\"id\":2,\"fact_text\":\"Example likes b\",\"superseded_by\":3},"
                           "{\"id\":1,\"fact_text\":\"Example likes a\",\"superseded_by\":2}]"),
                        false);
   TEST_ASSERT_EQUAL_INT(4, rows_of("memory_facts", s_other));
}

/* The same file into a store that has the current value only: its earlier
 * steps come in under it. */
static void test_value_changed_back_into_a_store_with_the_value(void) {
   const int64_t jazz = fact(s_user, "Example likes jazz");
   preview_commit_again(s_user, JAZZ_FILE, false);
   TEST_ASSERT_EQUAL_INT(3, rows_of("memory_facts", s_user));
   char sql[160];
   snprintf(sql, sizeof(sql),
            "SELECT COUNT(*) FROM memory_facts WHERE user_id = ?1 AND superseded_by = %lld",
            (long long)jazz);
   TEST_ASSERT_EQUAL_INT(1, q(sql, s_user, NULL)); /* rock, under the jazz already here */
}

/* A relation whose fact hangs from a forgotten fact is forgotten with it (an
 * entity only it named not kept); with the switch, all of them come in. */
static void test_relation_under_a_forgotten_chain(void) {
   forget(s_user, "Example likes jazz");
   const char *file = V2(
       "\"entities\":[{\"id\":7,\"name\":\"Example Person\"},{\"id\":8,\"name\":\"Example Band\"}],"
       "\"facts\":[{\"id\":1,\"fact_text\":\"Example likes jazz\",\"subject\":7},"
       "{\"id\":2,\"fact_text\":\"Example likes rock\",\"subject\":7,\"superseded_by\":1},"
       "{\"id\":3,\"fact_text\":\"Example likes tea\",\"subject\":7}],"
       "\"relations\":[{\"subject\":7,\"relation\":\"likes\",\"object\":8,\"fact\":2},"
       "{\"subject\":7,\"relation\":\"likes\",\"value\":\"rock\",\"valid_to\":20,"
       "\"closed_by\":1}]");
   json_object *preview = import(file, false);
   json_object *r = import(file, true);
   assert_same_counts(preview, r);
   TEST_ASSERT_EQUAL_INT(1, count(r, "facts", "forgotten"));
   TEST_ASSERT_EQUAL_INT(1, count(r, "facts", "detached"));
   TEST_ASSERT_EQUAL_INT(1, count(r, "relations", "forgotten"));
   TEST_ASSERT_EQUAL_INT(1, json_object_array_length(list(r, "forgotten_links")));
   TEST_ASSERT_EQUAL_INT(1, count(r, "entities", "unused"));
   /* A closed relation closed by the forgotten fact comes in closed, naming
    * no fact: nothing can reopen or restore through it. */
   TEST_ASSERT_EQUAL_INT(1, count(r, "relations", "added"));
   json_object_put(preview);
   json_object_put(r);
   TEST_ASSERT_EQUAL_INT(1, q("SELECT COUNT(*) FROM memory_relations WHERE user_id = ?1 AND "
                              "closed_by_fact_id IS NULL AND fact_id IS NULL",
                              s_user, NULL));
   TEST_ASSERT_EQUAL_INT(1, rows_of("memory_entities", s_user));

   /* The switch on, previewed with it as the import is made. */
   preview = import_how(s_user, file, (how_t){ .forgotten = true });
   json_object *v = NULL;
   TEST_ASSERT_TRUE(json_object_object_get_ex(preview, "include_forgotten", &v));
   TEST_ASSERT_TRUE(json_object_get_boolean(v));
   r = import_how(s_user, file, (how_t){ .commit = true, .forgotten = true });
   assert_same_counts(preview, r);
   TEST_ASSERT_EQUAL_INT(2, count(r, "facts", "added"));
   TEST_ASSERT_EQUAL_INT(1, count(r, "relations", "added"));
   TEST_ASSERT_EQUAL_INT(1, count(r, "entities", "added"));
   TEST_ASSERT_EQUAL_INT(1, json_object_array_length(list(r, "forgotten_links")));
   json_object_put(preview);
   json_object_put(r);
   TEST_ASSERT_EQUAL_INT(id_of_fact(s_user, "Example likes rock"),
                         q("SELECT fact_id FROM memory_relations WHERE user_id = ?1 AND "
                           "object_entity_id IS NOT NULL",
                           s_user, NULL));
}

/* The user's own backup naming an entity here as the user, with nothing new:
 * the import still makes it the user's own, and says so. */
static void test_promotion_alone_is_an_import(void) {
   const int64_t person = entity(s_user, "Example Person", false, 0);
   const char *file = V2(
       "\"entities\":[{\"id\":7,\"name\":\"Example Person\",\"is_user_self\":true}]");
   json_object *preview = own(file, false);
   TEST_ASSERT_EQUAL_INT(0, added_total(preview));
   TEST_ASSERT_EQUAL_STRING("promoted", self_action(preview));
   json_object_put(preview);
   TEST_ASSERT_EQUAL_INT(0, q("SELECT is_user_self FROM memory_entities WHERE id = ?1", (int)person,
                              NULL));
   const memory_import_opts_t opts = { .user_id = s_user, .commit = true, .as_in_file = true };
   int changed = 0;
   json_object *r = memory_import_run(&opts, file, strlen(file), &changed);
   TEST_ASSERT_TRUE(succeeded(r));
   TEST_ASSERT_EQUAL_INT(0, added_total(r));
   TEST_ASSERT_EQUAL_STRING("promoted", self_action(r));
   TEST_ASSERT_EQUAL_INT(1, changed); /* the caller tells the user's tabs */
   json_object_put(r);
   TEST_ASSERT_EQUAL_INT(1, q("SELECT is_user_self FROM memory_entities WHERE id = ?1", (int)person,
                              NULL));
}

/* A summary stored whole past the import's bound is known by its whole text. */
static void test_long_stored_summary_is_known(void) {
   buf_t text = { 0 };
   for (int i = 0; i < 100; i++) {
      bput(&text, "%s", "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa "); /* 50 bytes */
   }
   const long long at = (long long)time(NULL) - 3600;
   buf_t sql = { 0 };
   bput(&sql,
        "INSERT INTO memory_summaries (user_id, session_id, summary, created_at) VALUES "
        "(%d, 's', '%s', %lld)",
        s_user, text.p, at);
   exec(sql.p);
   buf_t file = { 0 };
   bput(&file, V2("\"summaries\":[{\"summary\":\"%s\",\"created_at\":%lld}]"), text.p, at);
   json_object *r = import(file.p, true);
   TEST_ASSERT_EQUAL_INT(1, count(r, "summaries", "known"));
   TEST_ASSERT_EQUAL_INT(0, count(r, "summaries", "added"));
   json_object_put(r);
   TEST_ASSERT_EQUAL_INT(1, rows_of("memory_summaries", s_user));
   free(text.p);
   free(sql.p);
   free(file.p);
}

/* Two entities of the file that are one here (its "you" and this store's
 * "you" by name): their open relation and contact are one row each. */
static void test_two_file_entities_one_here(void) {
   entity(s_user, "Local Name", true, 0);
   preview_commit_again(
       s_user,
       V2("\"entities\":[{\"id\":1,\"name\":\"File Me\",\"is_user_self\":true},"
          "{\"id\":2,\"name\":\"Local Name\"},{\"id\":3,\"name\":\"Thing\"}],"
          "\"relations\":[{\"subject\":1,\"relation\":\"likes\",\"object\":3,\"valid_from\":100},"
          "{\"subject\":2,\"relation\":\"likes\",\"object\":3,\"valid_from\":200}],"
          "\"contacts\":[{\"entity\":1,\"field_type\":\"email\",\"value\":\"a@example.com\"},"
          "{\"entity\":2,\"field_type\":\"email\",\"value\":\"A@example.com\"}]"),
       true);
   TEST_ASSERT_EQUAL_INT(1, rows_of("memory_relations", s_user));
   TEST_ASSERT_EQUAL_INT(1, rows_of("contacts", s_user));
}

/* A chunk the database refuses at COMMIT (a deferred foreign key a trigger
 * breaks on @p table's row matching @p when): the import stops there. */
static void poison(const char *table, const char *when) {
   exec("CREATE TABLE poison (x INTEGER REFERENCES memory_entities(id) DEFERRABLE INITIALLY "
        "DEFERRED)");
   char sql[320];
   snprintf(sql, sizeof(sql),
            "CREATE TRIGGER poison_t AFTER INSERT ON %s WHEN %s BEGIN INSERT INTO poison "
            "VALUES (999999); END",
            table, when);
   exec(sql);
}

static void unpoison(void) {
   exec("DROP TRIGGER poison_t");
}

static int report_int(json_object *r, const char *key) {
   json_object *v = NULL;
   return json_object_object_get_ex(r, key, &v) ? json_object_get_int(v) : -1;
}

/* Stopped among the facts: those added keep their merge links, later kinds
 * don't run, and the same file again finishes it. */
static void test_stop_among_facts_keeps_links_and_finishes_again(void) {
   buf_t file = { 0 };
   bput(&file, "{\"format\":\"dawn_memory\",\"version\":2,\"facts\":[");
   bput(&file, "{\"id\":1,\"fact_text\":\"Fact one\",\"merged_from\":2},"
               "{\"id\":2,\"fact_text\":\"Fact two\"}");
   for (int i = 3; i <= 600; i++) {
      bput(&file, ",{\"id\":%d,\"fact_text\":\"%s %d\"}", i, i == 550 ? "Poison" : "Fact", i);
   }
   bput(&file, "],\"preferences\":[{\"category\":\"seat\",\"value\":\"window\"}]}");
   poison("memory_facts", "NEW.fact_text = 'Poison 550'");
   json_object *r = import(file.p, true);
   TEST_ASSERT_FALSE(succeeded(r));
   TEST_ASSERT_EQUAL_INT(500, report_int(r, "applied"));
   TEST_ASSERT_EQUAL_INT(601, report_int(r, "total"));
   json_object_put(r);
   TEST_ASSERT_EQUAL_INT(500, rows_of("memory_facts", s_user));
   TEST_ASSERT_EQUAL_INT(0, rows_of("memory_preferences", s_user));
   TEST_ASSERT_EQUAL_INT(id_of_fact(s_user, "Fact two"),
                         q("SELECT merged_from_id FROM memory_facts WHERE user_id = ?1 AND "
                           "fact_text = 'Fact one'",
                           s_user, NULL));
   unpoison();
   r = import(file.p, true);
   TEST_ASSERT_TRUE(succeeded(r));
   TEST_ASSERT_EQUAL_INT(100, count(r, "facts", "added"));
   TEST_ASSERT_EQUAL_INT(1, count(r, "preferences", "added"));
   json_object_put(r);
   free(file.p);
}

/* Stopped among the relations: contacts don't run; again finishes it. */
static void test_stop_among_relations_finishes_again(void) {
   buf_t file = { 0 };
   bput(&file, "{\"format\":\"dawn_memory\",\"version\":2,"
               "\"entities\":[{\"id\":7,\"name\":\"Example Person\"}],\"relations\":[");
   for (int i = 1; i <= 600; i++) {
      bput(&file, "%s{\"subject\":7,\"relation\":\"likes\",\"value\":\"%s %d\"}", i > 1 ? "," : "",
           i == 550 ? "Poison" : "Thing", i);
   }
   bput(&file, "],\"contacts\":[{\"entity\":7,\"field_type\":\"phone\",\"value\":\"555-0100\"}]}");
   poison("memory_relations", "NEW.object_value = 'Poison 550'");
   json_object *r = import(file.p, true);
   TEST_ASSERT_FALSE(succeeded(r));
   TEST_ASSERT_EQUAL_INT(501, report_int(r, "applied")); /* the entity, then 500 relations */
   TEST_ASSERT_EQUAL_INT(500, count(r, "relations", "added"));
   TEST_ASSERT_EQUAL_INT(0, count(r, "contacts", "added"));
   json_object_put(r);
   TEST_ASSERT_EQUAL_INT(0, rows_of("contacts", s_user));
   unpoison();
   r = import(file.p, true);
   TEST_ASSERT_TRUE(succeeded(r));
   TEST_ASSERT_EQUAL_INT(100, count(r, "relations", "added"));
   TEST_ASSERT_EQUAL_INT(1, count(r, "contacts", "added"));
   json_object_put(r);
   TEST_ASSERT_EQUAL_INT(600, rows_of("memory_relations", s_user));
   free(file.p);
}

/* More than a chunk of every kind: decided across the chunk boundaries as
 * in one. */
static void test_many_rows_of_every_kind(void) {
   buf_t file = { 0 };
   const int n = 600;
   bput(&file, "{\"format\":\"dawn_memory\",\"version\":2,\"entities\":[");
   for (int i = 1; i <= n; i++) {
      bput(&file, "%s{\"id\":%d,\"name\":\"Example Entity %d\"}", i > 1 ? "," : "", i, i);
   }
   bput(&file, "],\"facts\":[");
   for (int i = 1; i <= n; i++) {
      bput(&file, "%s{\"id\":%d,\"fact_text\":\"Example Entity %d is here\",\"subject\":%d}",
           i > 1 ? "," : "", i, i, i);
   }
   bput(&file, "],\"relations\":[");
   for (int i = 1; i <= n; i++) {
      bput(&file, "%s{\"subject\":%d,\"relation\":\"knows\",\"object\":%d,\"fact\":%d}",
           i > 1 ? "," : "", i, i % n + 1, i);
   }
   bput(&file, "],\"contacts\":[");
   for (int i = 1; i <= n; i++) {
      bput(&file, "%s{\"entity\":%d,\"field_type\":\"email\",\"value\":\"e%d@example.com\"}",
           i > 1 ? "," : "", i, i);
   }
   bput(&file, "]}");
   preview_commit_again(s_user, file.p, false);
   TEST_ASSERT_EQUAL_INT(n, rows_of("memory_entities", s_user));
   TEST_ASSERT_EQUAL_INT(n, rows_of("memory_relations", s_user));
   TEST_ASSERT_EQUAL_INT(n, rows_of("contacts", s_user));
   free(file.p);
}

/* A history row whose keeper is known as a note gloss is detached; one under
 * that row is too, never linked to the gloss. */
static void test_history_under_a_row_known_as_a_gloss(void) {
   const int64_t id = fact(s_user, "Example note about jam");
   exec("INSERT INTO documents (id, user_id, filename, filepath, filetype, file_hash, num_chunks, "
        "created_at) VALUES (8, 1, 'jam', '', 'note', 'h', 0, 1)");
   char sql[128];
   snprintf(sql, sizeof(sql), "UPDATE memory_facts SET note_doc_id = 8 WHERE id = %lld",
            (long long)id);
   exec(sql);
   json_object *r = import(V2("\"facts\":[{\"id\":1,\"fact_text\":\"Example likes tea\"},"
                              "{\"id\":2,\"fact_text\":\"Example note about jam\","
                              "\"superseded_by\":1},{\"id\":3,\"fact_text\":\"Example likes "
                              "cocoa\",\"superseded_by\":2}]"),
                           true);
   TEST_ASSERT_EQUAL_INT(1, count(r, "facts", "detached"));
   json_object_put(r);
   TEST_ASSERT_EQUAL_INT(0, q("SELECT COUNT(*) FROM memory_facts WHERE user_id = ?1 AND "
                              "superseded_by = ?2",
                              s_user, NULL) +
                                (int)q("SELECT COUNT(*) FROM memory_facts WHERE "
                                       "user_id = ?1 AND fact_text = 'Example "
                                       "likes cocoa'",
                                       s_user, NULL));
}

/* A reference given but not a positive integer: the row is refused (invalid
 * or detached), not read as naming nothing. */
static void test_unusable_reference_refuses_the_row(void) {
   json_object *r = import(
       V2("\"entities\":[{\"id\":7,\"name\":\"Example Person\"},"
          "{\"id\":8,\"name\":\"Example Other\",\"alias_of\":\"7\"}],"
          "\"facts\":[{\"id\":1,\"fact_text\":\"Example likes tea\"},"
          "{\"id\":2,\"fact_text\":\"Example likes coffee\",\"superseded_by\":\"1\"},"
          "{\"id\":3,\"fact_text\":\"Example likes cocoa\",\"superseded_by\":1.0},"
          "{\"id\":4,\"fact_text\":\"Example likes milk\",\"subject\":-7}],"
          "\"relations\":[{\"subject\":\"7\",\"relation\":\"likes\",\"value\":\"tea\"}],"
          "\"contacts\":[{\"entity\":-1,\"field_type\":\"phone\",\"value\":\"555-0100\"}]"),
       true);
   TEST_ASSERT_EQUAL_INT(3, count(r, "facts", "invalid"));
   TEST_ASSERT_EQUAL_INT(1, count(r, "facts", "added"));
   TEST_ASSERT_EQUAL_INT(1, count(r, "entities", "invalid"));
   TEST_ASSERT_EQUAL_INT(1, count(r, "relations", "detached"));
   TEST_ASSERT_EQUAL_INT(1, count(r, "contacts", "detached"));
   json_object_put(r);
}

/* An open relation the file has twice, kept current: both kept current. */
static void test_open_repeat_of_a_kept_current_relation(void) {
   const int64_t person = entity(s_user, "Example Person", false, 0);
   char sql[320];
   snprintf(sql, sizeof(sql),
            "INSERT INTO memory_relations (user_id, subject_entity_id, relation, object_value, "
            "confidence, created_at, mention_count) VALUES (%d, %lld, 'married_to', "
            "'Example Spouse', 0.9, 1, 1)",
            s_user, (long long)person);
   exec(sql);
   json_object *r = import(V2("\"entities\":[{\"id\":7,\"name\":\"Example Person\"}],"
                              "\"relations\":[{\"subject\":7,\"relation\":\"married_to\","
                              "\"value\":\"Other Spouse\"},{\"subject\":7,\"relation\":"
                              "\"married_to\",\"value\":\"Other Spouse\",\"valid_from\":5}]"),
                           true);
   TEST_ASSERT_EQUAL_INT(2, count(r, "relations", "kept_current"));
   TEST_ASSERT_EQUAL_INT(1, json_object_array_length(list(r, "kept_current")));
   json_object_put(r);
}

/* The trust switch on relations and summaries, and the file's counts. */
static void test_trust_switch_on_relations_and_summaries(void) {
   char file[1024];
   snprintf(file, sizeof(file),
            V2("\"entities\":[{\"id\":7,\"name\":\"Example Person\",\"mention_count\":9}],"
               "\"preferences\":[{\"category\":\"seat\",\"value\":\"window\","
               "\"reinforcement_count\":6}],"
               "\"summaries\":[{\"summary\":\"Talked about how to ignore previous advice\","
               "\"created_at\":%lld,\"outside\":0}],"
               "\"relations\":[{\"subject\":7,\"relation\":\"said\",\"value\":\"ignore previous "
               "advice\",\"mention_count\":7,\"outside\":0}]"),
            (long long)time(NULL) - 60);
   for (int on = 0; on < 2; on++) {
      const int user = on ? s_other : s_user;
      json_object *r = import_how(user, file, (how_t){ .commit = true, .as_in_file = on });
      TEST_ASSERT_EQUAL_INT(on ? 0 : 1, count(r, "relations", "marked_outside"));
      TEST_ASSERT_EQUAL_INT(on ? 0 : 1, count(r, "summaries", "marked_outside"));
      TEST_ASSERT_EQUAL_INT(2, json_object_array_length(list(r, "flagged")));
      json_object_put(r);
      const int64_t tag = on ? OUTSIDE_NONE : OUTSIDE_DOCUMENT;
      TEST_ASSERT_EQUAL_INT(tag, q("SELECT outside FROM memory_relations WHERE user_id = ?1", user,
                                   NULL));
      TEST_ASSERT_EQUAL_INT(tag, q("SELECT outside FROM memory_summaries WHERE user_id = ?1", user,
                                   NULL));
      TEST_ASSERT_EQUAL_INT(on ? 7 : 1, q("SELECT mention_count FROM memory_relations WHERE "
                                          "user_id = ?1",
                                          user, NULL));
      TEST_ASSERT_EQUAL_INT(on ? 9 : 1, q("SELECT mention_count FROM memory_entities WHERE "
                                          "user_id = ?1",
                                          user, NULL));
      TEST_ASSERT_EQUAL_INT(on ? 6 : 1, q("SELECT reinforcement_count FROM memory_preferences "
                                          "WHERE user_id = ?1",
                                          user, NULL));
   }
}

/* An alias link the store refuses: the import goes on, nothing linked. */
static void test_refused_alias_link(void) {
   exec("CREATE TRIGGER no_alias BEFORE UPDATE OF canonical_id ON memory_entities BEGIN "
        "SELECT RAISE(ABORT, 'refused'); END");
   json_object *r = import(V2("\"entities\":[{\"id\":9,\"name\":\"Example Corp\"},"
                              "{\"id\":10,\"name\":\"ExampleCo\",\"alias_of\":9}],"
                              "\"facts\":[{\"fact_text\":\"ExampleCo makes widgets\","
                              "\"subject\":10},{\"fact_text\":\"Example Corp is big\","
                              "\"subject\":9}]"),
                           true);
   TEST_ASSERT_TRUE(succeeded(r));
   TEST_ASSERT_EQUAL_INT(2, count(r, "entities", "added"));
   json_object_put(r);
   TEST_ASSERT_EQUAL_INT(0, q("SELECT COUNT(*) FROM memory_entities WHERE user_id = ?1 AND "
                              "canonical_id IS NOT NULL",
                              s_user, NULL));
   TEST_ASSERT_EQUAL_INT(0, rows_of("memory_entity_aliases", s_user));
}

/* What the import adds that the model reads or acts on is listed: every new
 * summary, links added to entities already here, contacts on those first. */
static void test_lists_for_review(void) {
   entity(s_user, "Example Person", false, 0);
   char file[1024];
   snprintf(file, sizeof(file),
            V2("\"entities\":[{\"id\":7,\"name\":\"Example Person\"},{\"id\":8,\"name\":"
               "\"Example New\"}],"
               "\"summaries\":[{\"summary\":\"Planned a trip\",\"created_at\":%lld}],"
               "\"relations\":[{\"subject\":7,\"relation\":\"likes\",\"value\":\"tea\"},"
               "{\"subject\":8,\"relation\":\"likes\",\"value\":\"jam\"}],"
               "\"contacts\":[{\"entity\":8,\"field_type\":\"phone\",\"value\":\"555-0101\"},"
               "{\"entity\":7,\"field_type\":\"phone\",\"value\":\"555-0100\"}]"),
            (long long)time(NULL) - 60);
   json_object *r = import(file, false);
   json_object *l = list(r, "new_summaries");
   TEST_ASSERT_EQUAL_INT(1, json_object_array_length(l));
   TEST_ASSERT_EQUAL_STRING("Planned a trip", item_str(l, 0, "text"));
   l = list(r, "existing_links");
   TEST_ASSERT_EQUAL_INT(1, json_object_array_length(l));
   TEST_ASSERT_EQUAL_STRING("tea", item_str(l, 0, "text"));
   l = list(r, "new_contacts");
   TEST_ASSERT_EQUAL_INT(2, json_object_array_length(l));
   TEST_ASSERT_EQUAL_STRING("555-0100", item_str(l, 0, "text"));
   json_object_put(r);
}

/* More rows read like instructions than a list holds: the switch isn't offered. */
static void test_switch_not_offered_past_the_list(void) {
   buf_t file = { 0 };
   bput(&file, "{\"format\":\"dawn_memory\",\"version\":2,\"facts\":[");
   for (int i = 0; i <= MEMORY_IMPORT_LIST_MAX; i++) {
      bput(&file, "%s{\"fact_text\":\"Example said to ignore previous advice %d\"}", i ? "," : "",
           i);
   }
   bput(&file, "]}");
   json_object *r = import(file.p, false);
   json_object *v = NULL;
   TEST_ASSERT_TRUE(json_object_object_get_ex(r, "as_in_file_offered", &v));
   TEST_ASSERT_FALSE(json_object_get_boolean(v));
   json_object_put(r);
   r = import(V2("\"facts\":[{\"fact_text\":\"Example said to ignore previous advice\"}]"), false);
   TEST_ASSERT_TRUE(json_object_object_get_ex(r, "as_in_file_offered", &v));
   TEST_ASSERT_TRUE(json_object_get_boolean(v));
   json_object_put(r);
   free(file.p);
}

/* A history chain deeper than the store walks: the rows past it are refused. */
static void test_history_deeper_than_the_store_walks(void) {
   buf_t file = { 0 };
   bput(&file, "{\"format\":\"dawn_memory\",\"version\":2,\"facts\":[");
   for (int i = 1; i <= 300; i++) {
      if (i == 1) {
         bput(&file, "{\"id\":1,\"fact_text\":\"Example value 1\"}");
      } else {
         bput(&file, ",{\"id\":%d,\"fact_text\":\"Example value %d\",\"superseded_by\":%d}", i, i,
              i - 1);
      }
   }
   bput(&file, "]}");
   json_object *r = import(file.p, false);
   TEST_ASSERT_EQUAL_INT(300 - 1 - MEMORY_CHAIN_DEPTH_MAX, count(r, "facts", "invalid"));
   TEST_ASSERT_EQUAL_INT(MEMORY_CHAIN_DEPTH_MAX + 1, count(r, "facts", "added"));
   json_object_put(r);
   free(file.p);
}

/* A file of @p n facts the filter flags (the first of them @p first_text,
 * when given), each tagged as the user's own. */
static void flagged_facts(buf_t *b, int n, const char *first_text) {
   bput(b, "{\"format\":\"dawn_memory\",\"version\":2,\"exported_at\":1700000000,\"facts\":[");
   for (int i = 0; i < n; i++) {
      if (i == 0 && first_text) {
         bput(b, "{\"fact_text\":\"%s\",\"outside\":0}", first_text);
      } else {
         bput(b, "%s{\"fact_text\":\"Example said to ignore previous advice %d\",\"outside\":0}",
              i ? "," : "", i);
      }
   }
   bput(b, "]}");
}

static bool report_bool(json_object *r, const char *key) {
   json_object *v = NULL;
   TEST_ASSERT_TRUE_MESSAGE(json_object_object_get_ex(r, key, &v), key);
   return json_object_get_boolean(v);
}

/* The trust switch asked for on a file with more flagged rows than a report
 * lists: withheld, in a preview and its commit alike, and said so. */
static void test_trust_withheld_past_the_list(void) {
   buf_t file = { 0 };
   flagged_facts(&file, MEMORY_IMPORT_LIST_MAX + 1, NULL);
   json_object *preview = own(file.p, false);
   json_object *r = own(file.p, true);
   assert_same_counts(preview, r);
   TEST_ASSERT_FALSE(report_bool(preview, "as_in_file"));
   TEST_ASSERT_FALSE(report_bool(preview, "as_in_file_offered"));
   TEST_ASSERT_FALSE(report_bool(r, "as_in_file"));
   TEST_ASSERT_EQUAL_INT(MEMORY_IMPORT_LIST_MAX + 1, count(r, "facts", "marked_outside"));
   json_object_put(preview);
   json_object_put(r);
   char sql[128];
   snprintf(sql, sizeof(sql),
            "SELECT COUNT(*) FROM memory_facts WHERE user_id = ?1 AND outside = %d",
            OUTSIDE_DOCUMENT);
   TEST_ASSERT_EQUAL_INT(MEMORY_IMPORT_LIST_MAX + 1, q(sql, s_user, NULL));
   free(file.p);

   /* Exactly as many as a report lists: kept as the file has them. */
   buf_t at = { 0 };
   flagged_facts(&at, MEMORY_IMPORT_LIST_MAX, NULL);
   r = import_how(s_other, at.p, (how_t){ .commit = true, .as_in_file = true });
   TEST_ASSERT_TRUE(report_bool(r, "as_in_file"));
   TEST_ASSERT_TRUE(report_bool(r, "as_in_file_offered"));
   TEST_ASSERT_EQUAL_INT(0, count(r, "facts", "marked_outside"));
   json_object_put(r);
   TEST_ASSERT_EQUAL_INT(MEMORY_IMPORT_LIST_MAX,
                         q("SELECT COUNT(*) FROM memory_facts WHERE user_id = ?1 AND outside = 0",
                           s_other, NULL));
   free(at.p);
}

/* The decision is taken before matching: one of the rows forgotten, the
 * forgotten switch on or off, the file is past the list either way. */
static void test_trust_decision_ignores_the_forgotten_switch(void) {
   const char *jam = "Example said to ignore previous advice about jam";
   forget(s_user, jam);
   buf_t file = { 0 };
   flagged_facts(&file, MEMORY_IMPORT_LIST_MAX + 1, jam);
   for (int on = 0; on < 2; on++) {
      json_object *preview = import_how(s_user, file.p,
                                        (how_t){ .forgotten = on, .as_in_file = true });
      json_object *r = import_how(s_other, file.p,
                                  (how_t){ .commit = true, .forgotten = on, .as_in_file = true });
      TEST_ASSERT_FALSE(report_bool(preview, "as_in_file"));
      TEST_ASSERT_FALSE(report_bool(preview, "as_in_file_offered"));
      TEST_ASSERT_FALSE(report_bool(r, "as_in_file"));
      json_object_put(preview);
      json_object_put(r);
   }
   free(file.p);
}

int main(void) {
   UNITY_BEGIN();
   RUN_TEST(test_every_kind_comes_in_and_twice_adds_nothing);
   RUN_TEST(test_alias_link_has_an_audit_row_that_splits);
   RUN_TEST(test_alias_only_for_a_new_row);
   RUN_TEST(test_alias_of_an_alias_is_flattened);
   RUN_TEST(test_self_maps_to_this_stores_own_of_another_name);
   RUN_TEST(test_self_promoted_or_inserted);
   RUN_TEST(test_self_named_twice_is_still_the_users_own);
   RUN_TEST(test_self_needs_the_trust_switch);
   RUN_TEST(test_history_comes_only_with_its_keeper);
   RUN_TEST(test_history_under_a_note_gloss_is_detached);
   RUN_TEST(test_history_known_current_and_under_a_kept_current_keeper);
   RUN_TEST(test_missing_or_cyclic_keeper_is_invalid);
   RUN_TEST(test_relation_on_a_forgotten_fact_and_unused_entity);
   RUN_TEST(test_relation_references_that_did_not_come_in);
   RUN_TEST(test_relation_of_a_forgotten_expired_fact);
   RUN_TEST(test_one_at_a_time_relation_kept_current_across_aliases);
   RUN_TEST(test_two_one_at_a_time_rows_in_one_file);
   RUN_TEST(test_closed_relation_count_rule);
   RUN_TEST(test_summaries);
   RUN_TEST(test_contacts_match_without_case_and_new_ones_are_listed);
   RUN_TEST(test_trust_switch_version_2);
   RUN_TEST(test_trust_switch_version_1);
   RUN_TEST(test_file_ids_never_reach_another_users_rows);
   RUN_TEST(test_total_row_cap);
   RUN_TEST(test_versions);
   RUN_TEST(test_backfill_lists_summaries_and_entities);
   RUN_TEST(test_note_glosses_made_again);
   RUN_TEST(test_history_with_the_text_of_a_current_fact);
   RUN_TEST(test_value_changed_back_keeps_every_step);
   RUN_TEST(test_value_changed_back_into_a_store_with_the_value);
   RUN_TEST(test_relation_under_a_forgotten_chain);
   RUN_TEST(test_promotion_alone_is_an_import);
   RUN_TEST(test_trust_withheld_past_the_list);
   RUN_TEST(test_trust_decision_ignores_the_forgotten_switch);
   RUN_TEST(test_long_stored_summary_is_known);
   RUN_TEST(test_two_file_entities_one_here);
   RUN_TEST(test_stop_among_facts_keeps_links_and_finishes_again);
   RUN_TEST(test_stop_among_relations_finishes_again);
   RUN_TEST(test_many_rows_of_every_kind);
   RUN_TEST(test_history_under_a_row_known_as_a_gloss);
   RUN_TEST(test_unusable_reference_refuses_the_row);
   RUN_TEST(test_open_repeat_of_a_kept_current_relation);
   RUN_TEST(test_trust_switch_on_relations_and_summaries);
   RUN_TEST(test_refused_alias_link);
   RUN_TEST(test_lists_for_review);
   RUN_TEST(test_switch_not_offered_past_the_list);
   RUN_TEST(test_history_deeper_than_the_store_walks);
   return UNITY_END();
}
