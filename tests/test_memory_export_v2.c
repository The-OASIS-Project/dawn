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
 * Unit tests for the complete (version 2) memory export on a real schema: a
 * store with every kind of row round-trips through another, empty user (its
 * own backup, as_in_file); the same file into its own store adds nothing and
 * a second export is the same bytes; every column of the six memory tables
 * is classified (exported, derived or local), so a new column can't be left
 * out unnoticed; what the snapshot leaves out; the text export's preference
 * categories with spaces.  Made-up data only.
 */

#define AUTH_DB_INTERNAL_ALLOWED

#include <json-c/json.h>
#include <locale.h>
#include <sqlite3.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "auth/auth_db.h"
#include "auth/auth_db_internal.h"
#include "config/dawn_config.h"
#include "dawn_error.h"
#include "memory/memory_db.h"
#include "memory/memory_db_aliases.h"
#include "memory/memory_db_entities.h"
#include "memory/memory_db_export.h"
#include "memory/memory_export.h"
#include "memory/memory_import.h"
#include "memory_export_fixture.h"
#include "unity.h"

/* A day (seconds). */
#define DAY 86400


static int s_user;
static int s_other;
static int s_third;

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
   s_third = user_named("another");
   fixture_now = (int64_t)time(NULL);
}

void tearDown(void) {
   g_config.memory.expire_enabled = false;
   setlocale(LC_NUMERIC, "C");
   auth_db_shutdown();
}

static json_object *import_into(int user, const char *body, bool as_in_file) {
   const memory_import_opts_t opts = { .user_id = user,
                                       .commit = true,
                                       .as_in_file = as_in_file,
                                       .format = MEMORY_IMPORT_FORMAT_AUTO };
   json_object *r = memory_import_run(&opts, body, strlen(body), NULL);
   TEST_ASSERT_NOT_NULL(r);
   json_object *ok = NULL;
   TEST_ASSERT_TRUE_MESSAGE(json_object_object_get_ex(r, "success", &ok) &&
                                json_object_get_boolean(ok),
                            json_object_to_json_string(r));
   return r;
}

static int count(json_object *r, const char *kind, const char *field) {
   json_object *k = NULL;
   json_object *v = NULL;
   TEST_ASSERT_TRUE_MESSAGE(json_object_object_get_ex(r, kind, &k), kind);
   TEST_ASSERT_TRUE(json_object_object_get_ex(k, field, &v));
   return json_object_get_int(v);
}

/* ---------------------------------------------------------------------------
 * Tests
 * ------------------------------------------------------------------------- */

/* The import matches an entity by the canonical name it computes from the
 * name: it must be the one the store keeps, for every seeded entity. */
static void test_canonical_name_recomputed_equals_stored(void) {
   seed(s_user);
   sqlite3_stmt *st = NULL;
   TEST_ASSERT_EQUAL_INT(SQLITE_OK,
                         sqlite3_prepare_v2(s_db.db,
                                            "SELECT name, canonical_name FROM memory_entities "
                                            "WHERE user_id = ?1",
                                            -1, &st, NULL));
   sqlite3_bind_int(st, 1, s_user);
   int n = 0;
   while (sqlite3_step(st) == SQLITE_ROW) {
      char made[MEMORY_ENTITY_NAME_MAX];
      memory_make_canonical_name((const char *)sqlite3_column_text(st, 0), made, sizeof(made));
      TEST_ASSERT_EQUAL_STRING((const char *)sqlite3_column_text(st, 1), made);
      n++;
   }
   sqlite3_finalize(st);
   TEST_ASSERT_EQUAL_INT(8, n);
}

/* Occurrences of @p needle in @p hay. */
static int occurrences(const char *hay, const char *needle) {
   int n = 0;
   for (const char *p = strstr(hay, needle); p; p = strstr(p + 1, needle)) {
      n++;
   }
   return n;
}

/* Export, import into another (empty) user as the user's own backup, export
 * that: the same memory, row for row (the chain that changed back, jazz, rock,
 * jazz, whole), but for the entity nothing names, which the import removes as
 * unused (the store's own rule), and a summary past what the import keeps,
 * compared as kept. */
static void test_round_trip_through_an_empty_user(void) {
   seed(s_user);
   seed_someone_else(s_third);
   char *first = export_of(s_user, MEMORY_EXPORT_JSON);
   json_object *r = import_into(s_other, first, true);
   json_object *trusted = NULL;
   TEST_ASSERT_TRUE(json_object_object_get_ex(r, "as_in_file", &trusted)); /* as applied */
   TEST_ASSERT_TRUE(json_object_get_boolean(trusted));
   TEST_ASSERT_EQUAL_INT(1, count(r, "entities", "unused"));
   json_object_put(r);
   char *second = export_of(s_other, MEMORY_EXPORT_JSON);

   fixture_assert_same_memory(first, second, "entities", 1, true);
   /* Escaped as JSON, multi-byte characters as they are; confidences exact. */
   /* In a fact, an entity's name, a preference's value and a contact's label. */
   static const char *const k_odd = "\\\"Q\\\" back\\\\slash\\nnew line\\ttab caf\u00e9 \u20ac";
   TEST_ASSERT_EQUAL_INT(4, occurrences(first, k_odd));
   TEST_ASSERT_EQUAL_INT(4, occurrences(second, k_odd));
   TEST_ASSERT_NOT_NULL(strstr(first, "\"confidence\":0.33333334,"));
   TEST_ASSERT_NOT_NULL(strstr(first, "\"confidence\":0,"));
   TEST_ASSERT_NULL(strstr(first, "long ago"));
   TEST_ASSERT_NOT_NULL(strstr(first, "\"Quiet Lighthouse\""));
   TEST_ASSERT_NULL(strstr(second, "\"Quiet Lighthouse\""));
   TEST_ASSERT_EQUAL_INT(2, occurrences(first, "\"fact_text\":\"Example Pal likes jazz\""));
   TEST_ASSERT_EQUAL_INT(2, occurrences(second, "\"fact_text\":\"Example Pal likes jazz\""));
   free(first);
   free(second);
}

/* The file into the store it came from adds nothing, and the store's next
 * export is the same bytes but for exported_at (on the first line). */
static void test_same_store_adds_nothing_and_exports_the_same_bytes(void) {
   seed(s_user);
   char *first = export_of(s_user, MEMORY_EXPORT_JSON);
   json_object *r = import_into(s_user, first, true);
   for (int l = 0; fixture_lists[l]; l++) {
      const char *kind = fixture_lists[l];
      TEST_ASSERT_EQUAL_INT_MESSAGE(0, count(r, kind, "added"), kind);
   }
   json_object_put(r);
   char *again = export_of(s_user, MEMORY_EXPORT_JSON);
   const char *body_a = strchr(first, '\n');
   const char *body_b = strchr(again, '\n');
   TEST_ASSERT_NOT_NULL(body_a);
   TEST_ASSERT_NOT_NULL(body_b);
   TEST_ASSERT_EQUAL_STRING(body_a, body_b);
   free(first);
   free(again);
}

/* What the snapshot holds of the user's memory: not a note gloss, not a
 * history row whose keeper isn't held, nothing of another user's; history
 * kept behind current facts; a dangling reference named as none. */
static void test_snapshot_leaves_out_glosses_strangers_and_orphan_history(void) {
   const seeded_t s = seed(s_user);
   seed_someone_else(s_other);
   memory_export_snapshot_t snap;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_export_snapshot(s_user, &snap));
   for (int i = 0; i < snap.fact_count; i++) {
      TEST_ASSERT_NULL(strstr(snap.facts[i].text, "Shelf note"));
      TEST_ASSERT_NULL(strstr(snap.facts[i].text, "Elsewhere"));
      TEST_ASSERT_TRUE(snap.facts[i].id != s.gloss_keeper_history);
      TEST_ASSERT_EQUAL(i >= snap.current_count, snap.facts[i].superseded_by != 0);
   }
   TEST_ASSERT_EQUAL_INT(17 - 2, snap.fact_count); /* 17 stored, a gloss and its history out */
   TEST_ASSERT_EQUAL_INT(10, snap.current_count);
   TEST_ASSERT_EQUAL_INT(8, snap.entity_count);
   TEST_ASSERT_EQUAL_INT(4, snap.pref_count);
   for (int i = 0; i < snap.pref_count; i++) {
      TEST_ASSERT_TRUE(strcmp(snap.prefs[i].category, "elsewhere") != 0);
   }
   bool dangling_seen = false;
   for (int i = 0; i < snap.relation_count; i++) {
      if (strcmp(snap.relations[i].relation, "knows") == 0) {
         TEST_ASSERT_EQUAL_INT64(0, snap.relations[i].fact);
         dangling_seen = true;
      }
   }
   TEST_ASSERT_TRUE(dangling_seen);
   memory_db_export_snapshot_free(&snap);
}

/* DAWN's text export writes a preference's category as stored, spaces and
 * all; read back it is a preference again, not a fact. */
static void test_text_export_preference_category_with_spaces(void) {
   seed(s_user);
   char *text = export_of(s_user, MEMORY_EXPORT_TEXT);
   TEST_ASSERT_NOT_NULL(strstr(text, "- favorite drink: green tea\n"));
   json_object *r = import_into(s_other, text, false);
   TEST_ASSERT_EQUAL_INT(4, count(r, "preferences", "added"));
   TEST_ASSERT_EQUAL_INT(10, count(r, "facts", "added"));
   json_object_put(r);
   memory_preference_t pref;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_pref_get(s_other, "favorite drink", &pref));
   TEST_ASSERT_EQUAL_STRING("green tea", pref.value);
   free(text);
}

/* With expiry on, an expired history row is on its way out of the store (the
 * nightly prune removes it with what it replaced), as the import treats it:
 * the export leaves it and the rows under it out, so a restore of the file
 * gives back what the file holds. */
static void test_expired_history_round_trips(void) {
   g_config.memory.expire_enabled = true;
   const int64_t red = fact(s_user, "Example Owner drives a red car", 0.9f, 0);
   const int64_t blue = fact(s_user, "Example Owner drives a blue car", 0.9f, 0);
   const int64_t green = fact(s_user, "Example Owner drives a green car", 0.9f, 0);
   supersede(blue, red, MEMORY_SUPERSEDED_REPLACED);
   supersede(green, blue, MEMORY_SUPERSEDED_REPLACED);
   execf("UPDATE memory_facts SET expires_at = %lld WHERE id = %lld",
         (long long)(fixture_now - DAY), (long long)blue);
   char *first = export_of(s_user, MEMORY_EXPORT_JSON);
   json_object_put(import_into(s_other, first, true));
   char *second = export_of(s_other, MEMORY_EXPORT_JSON);
   json_object *a = json_tokener_parse(first);
   json_object *b = json_tokener_parse(second);
   size_t na = 0;
   size_t nb = 0;
   char **la = content_lines(a, "facts", &na);
   char **lb = content_lines(b, "facts", &nb);
   TEST_ASSERT_EQUAL_INT(0, missing_from(la, na, lb, nb, "lost"));
   TEST_ASSERT_EQUAL_INT(0, missing_from(lb, nb, la, na, "gained"));
   TEST_ASSERT_NULL(strstr(first, "blue car"));
   TEST_ASSERT_NULL(strstr(first, "green car"));
   free_lines(la, na);
   free_lines(lb, nb);
   json_object_put(a);
   json_object_put(b);
   free(first);
   free(second);
}

/* The user's own entity as the store seeds it (no mention yet, never seen):
 * the user's own backup brings it back as it was, not as a first mention. */
static void test_seeded_self_entity_round_trips(void) {
   execf("UPDATE users SET real_name = 'Another Example' WHERE id = %d", s_third);
   memory_alias_link_user_self_result_t res;
   memset(&res, 0, sizeof(res));
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_alias_link_user_self_run(s_third, false, &res));
   TEST_ASSERT_TRUE(res.self_was_seeded);
   fact(s_third, "Another person likes kites", 0.8f, res.self_entity_id);
   const int fourth = user_named("fourth");
   char *first = export_of(s_third, MEMORY_EXPORT_JSON);
   json_object_put(import_into(fourth, first, true));
   char *second = export_of(fourth, MEMORY_EXPORT_JSON);
   json_object *a = json_tokener_parse(first);
   json_object *b = json_tokener_parse(second);
   size_t na = 0;
   size_t nb = 0;
   char **la = content_lines(a, "entities", &na);
   char **lb = content_lines(b, "entities", &nb);
   TEST_ASSERT_EQUAL_INT(1, (int)na);
   TEST_ASSERT_NOT_NULL(strstr(la[0], "\"mention_count\":0"));
   TEST_ASSERT_NULL(strstr(la[0], "last_seen"));
   TEST_ASSERT_EQUAL_INT(0, missing_from(la, na, lb, nb, "lost"));
   TEST_ASSERT_EQUAL_INT(0, missing_from(lb, nb, la, na, "gained"));
   free_lines(la, na);
   free_lines(lb, nb);
   json_object_put(a);
   json_object_put(b);
   free(first);
   free(second);
}

/* The file is JSON whatever the process's locale: TUI start-up sets the
 * user's, and some write a decimal comma. */
static void test_numbers_ignore_the_locale(void) {
   if (!setlocale(LC_NUMERIC, "en_DK.utf8") && !setlocale(LC_NUMERIC, "de_DE.utf8")) {
      TEST_IGNORE_MESSAGE("no locale with a decimal comma installed");
   }
   TEST_ASSERT_EQUAL_STRING(",", localeconv()->decimal_point);
   fact(s_user, "Example Owner likes tea", 0.95f, 0);
   char *file = export_of(s_user, MEMORY_EXPORT_JSON);
   TEST_ASSERT_NOT_NULL(strstr(file, "\"confidence\":0.95,"));
   json_object *root = json_tokener_parse(file);
   TEST_ASSERT_NOT_NULL(root);
   json_object_put(root);
   free(file);
}

/* Every column of the six memory tables, classified: exported (with the
 * file's field, which a full export must carry), derived (made again on
 * import) or local (this store's own).  A column a later migration adds fails
 * here by name until it is classified, so it can't be left out of the file
 * unnoticed. */
typedef struct {
   const char *table;
   const char *column;
   const char *field; /* exported: the file's field; NULL for derived or local */
} column_t;

static const column_t k_columns[] = {
   { "memory_facts", "id", "id" },
   { "memory_facts", "fact_text", "fact_text" },
   { "memory_facts", "confidence", "confidence" },
   { "memory_facts", "source", "source" },
   { "memory_facts", "created_at", "created_at" },
   { "memory_facts", "expires_at", "expires_at" },
   { "memory_facts", "subject_entity_id", "subject" },
   { "memory_facts", "superseded_by", "superseded_by" },
   { "memory_facts", "superseded_kind", "superseded_kind" },
   { "memory_facts", "superseded_at", "superseded_at" },
   { "memory_facts", "merged_from_id", "merged_from" },
   { "memory_facts", "origin", "origin" },
   { "memory_facts", "outside", "outside" },
   { "memory_facts", "user_id", NULL },
   { "memory_facts", "normalized_hash", NULL },
   { "memory_facts", "embedding", NULL },
   { "memory_facts", "embedding_norm", NULL },
   { "memory_facts", "category", NULL },
   { "memory_facts", "last_accessed", NULL },
   { "memory_facts", "access_count", NULL },
   { "memory_facts", "last_cited", NULL },
   { "memory_facts", "source_conversation_id", NULL },
   { "memory_facts", "source_msg_id_start", NULL },
   { "memory_facts", "source_msg_id_end", NULL },
   { "memory_facts", "note_doc_id", NULL },
   { "memory_facts", "origin_unsourced", NULL },

   { "memory_preferences", "category", "category" },
   { "memory_preferences", "value", "value" },
   { "memory_preferences", "confidence", "confidence" },
   { "memory_preferences", "source", "source" },
   { "memory_preferences", "created_at", "created_at" },
   { "memory_preferences", "updated_at", "updated_at" },
   { "memory_preferences", "reinforcement_count", "reinforcement_count" },
   { "memory_preferences", "outside", "outside" },
   { "memory_preferences", "id", NULL },
   { "memory_preferences", "user_id", NULL },
   { "memory_preferences", "source_conversation_id", NULL },
   { "memory_preferences", "source_msg_id_start", NULL },
   { "memory_preferences", "source_msg_id_end", NULL },
   { "memory_preferences", "origin_unsourced", NULL },

   { "memory_summaries", "summary", "summary" },
   { "memory_summaries", "topics", "topics" },
   { "memory_summaries", "sentiment", "sentiment" },
   { "memory_summaries", "created_at", "created_at" },
   { "memory_summaries", "message_count", "message_count" },
   { "memory_summaries", "duration_seconds", "duration_seconds" },
   { "memory_summaries", "consolidated", "consolidated" },
   { "memory_summaries", "outside", "outside" },
   { "memory_summaries", "embedding", NULL },
   { "memory_summaries", "id", NULL },
   { "memory_summaries", "user_id", NULL },
   { "memory_summaries", "session_id", NULL },
   { "memory_summaries", "source_conversation_id", NULL },
   { "memory_summaries", "source_msg_id_start", NULL },
   { "memory_summaries", "source_msg_id_end", NULL },

   { "memory_entities", "id", "id" },
   { "memory_entities", "name", "name" },
   { "memory_entities", "entity_type", "entity_type" },
   { "memory_entities", "first_seen", "first_seen" },
   { "memory_entities", "last_seen", "last_seen" },
   { "memory_entities", "mention_count", "mention_count" },
   { "memory_entities", "canonical_id", "alias_of" },
   { "memory_entities", "is_user_self", "is_user_self" },
   { "memory_entities", "canonical_name", NULL },
   { "memory_entities", "embedding", NULL },
   { "memory_entities", "embedding_norm", NULL },
   { "memory_entities", "user_id", NULL },
   { "memory_entities", "photo_id", NULL },

   { "memory_relations", "subject_entity_id", "subject" },
   { "memory_relations", "relation", "relation" },
   { "memory_relations", "object_entity_id", "object" },
   { "memory_relations", "object_value", "value" },
   { "memory_relations", "fact_id", "fact" },
   { "memory_relations", "confidence", "confidence" },
   { "memory_relations", "created_at", "created_at" },
   { "memory_relations", "valid_from", "valid_from" },
   { "memory_relations", "valid_to", "valid_to" },
   { "memory_relations", "mention_count", "mention_count" },
   { "memory_relations", "closed_by_fact_id", "closed_by" },
   { "memory_relations", "merged_from_fact_id", "merged_from_fact" },
   { "memory_relations", "outside", "outside" },
   { "memory_relations", "id", NULL },
   { "memory_relations", "user_id", NULL },
   { "memory_relations", "source_conversation_id", NULL },
   { "memory_relations", "source_msg_id_start", NULL },
   { "memory_relations", "source_msg_id_end", NULL },
   { "memory_relations", "origin_unsourced", NULL },

   { "contacts", "entity_id", "entity" },
   { "contacts", "field_type", "field_type" },
   { "contacts", "value", "value" },
   { "contacts", "label", "label" },
   { "contacts", "created_at", "created_at" },
   { "contacts", "id", NULL },
   { "contacts", "user_id", NULL },
   { NULL, NULL, NULL },
};

static const column_t *classified(const char *table, const char *column) {
   for (const column_t *c = k_columns; c->table; c++) {
      if (strcmp(c->table, table) == 0 && strcmp(c->column, column) == 0) {
         return c;
      }
   }
   return NULL;
}

/* @p list of @p root holds a row with member @p field. */
static bool some_row_has(json_object *root, const char *list, const char *field) {
   json_object *rows = NULL;
   if (!json_object_object_get_ex(root, list, &rows)) {
      return false;
   }
   for (size_t i = 0; i < json_object_array_length(rows); i++) {
      if (json_object_object_get_ex(json_object_array_get_idx(rows, i), field, NULL)) {
         return true;
      }
   }
   return false;
}

static void test_every_column_is_classified(void) {
   static const char *const tables[][2] = {
      { "memory_facts", "facts" },         { "memory_preferences", "preferences" },
      { "memory_summaries", "summaries" }, { "memory_entities", "entities" },
      { "memory_relations", "relations" }, { "contacts", "contacts" },
   };
   seed(s_user);
   char *file = export_of(s_user, MEMORY_EXPORT_JSON);
   json_object *root = json_tokener_parse(file);
   TEST_ASSERT_NOT_NULL(root);
   int seen = 0;
   for (size_t t = 0; t < sizeof(tables) / sizeof(tables[0]); t++) {
      char sql[96];
      snprintf(sql, sizeof(sql), "PRAGMA table_info(%s)", tables[t][0]);
      sqlite3_stmt *st = NULL;
      TEST_ASSERT_EQUAL_INT(SQLITE_OK, sqlite3_prepare_v2(s_db.db, sql, -1, &st, NULL));
      while (sqlite3_step(st) == SQLITE_ROW) {
         const char *column = (const char *)sqlite3_column_text(st, 1);
         char what[160];
         snprintf(what, sizeof(what), "%s.%s is not classified (exported, derived or local)",
                  tables[t][0], column);
         const column_t *c = classified(tables[t][0], column);
         TEST_ASSERT_NOT_NULL_MESSAGE(c, what);
         seen++;
         if (c->field) {
            snprintf(what, sizeof(what), "%s.%s is exported as \"%s\", but no row carries it",
                     tables[t][0], column, c->field);
            TEST_ASSERT_TRUE_MESSAGE(some_row_has(root, tables[t][1], c->field), what);
         }
      }
      sqlite3_finalize(st);
   }
   /* Every classified column exists (a dropped or renamed one fails too). */
   TEST_ASSERT_EQUAL_INT((int)(sizeof(k_columns) / sizeof(k_columns[0])) - 1, seen);
   json_object_put(root);
   free(file);
}

int main(void) {
   UNITY_BEGIN();
   RUN_TEST(test_canonical_name_recomputed_equals_stored);
   RUN_TEST(test_round_trip_through_an_empty_user);
   RUN_TEST(test_same_store_adds_nothing_and_exports_the_same_bytes);
   RUN_TEST(test_snapshot_leaves_out_glosses_strangers_and_orphan_history);
   RUN_TEST(test_text_export_preference_category_with_spaces);
   RUN_TEST(test_every_column_is_classified);
   RUN_TEST(test_expired_history_round_trips);
   RUN_TEST(test_numbers_ignore_the_locale);
   RUN_TEST(test_seeded_self_entity_round_trips);
   return UNITY_END();
}
