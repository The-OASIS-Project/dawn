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
 * Unit tests for the memory import on a real schema: the merge rule (add what's
 * missing, never change what's here; the same file twice changes nothing), the
 * superseded match, preference conflicts, forget records and the switch that
 * brings them back, the injection filter's tag, expiry, field bounds, a v1
 * file's graph, pasted text and its near-duplicates, rows written as the public
 * create path writes them, and conflicts and failures inside a chunk.
 */

#define AUTH_DB_INTERNAL_ALLOWED

#include <json-c/json.h>
#include <sqlite3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "auth/auth_db.h"
#include "auth/auth_db_internal.h"
#include "config/dawn_config.h"
#include "core/memory_filter.h"
#include "core/outside_kind.h"
#include "dawn_error.h"
#include "memory/memory_db.h"
#include "memory/memory_export.h"
#include "memory/memory_import.h"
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
   TEST_ASSERT_EQUAL_INT(SQLITE_OK, sqlite3_prepare_v2(s_db.db, sql, -1, &st, NULL));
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

static json_object *import_as(int user,
                              const char *body,
                              bool commit,
                              bool forgotten,
                              memory_import_format_t format) {
   const memory_import_opts_t opts = { .user_id = user,
                                       .commit = commit,
                                       .include_forgotten = forgotten,
                                       .format = format };
   json_object *r = memory_import_run(&opts, body, strlen(body), NULL);
   TEST_ASSERT_NOT_NULL(r);
   return r;
}

static json_object *import(const char *body, bool commit) {
   return import_as(s_user, body, commit, false, MEMORY_IMPORT_FORMAT_AUTO);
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
   TEST_ASSERT_TRUE(json_object_object_get_ex(a, name, &l));
   return l;
}

static const char *item_str(json_object *l, size_t i, const char *key) {
   json_object *v = NULL;
   TEST_ASSERT_TRUE(json_object_object_get_ex(json_object_array_get_idx(l, i), key, &v));
   return json_object_get_string(v);
}

static bool succeeded(json_object *r) {
   json_object *v = NULL;
   return json_object_object_get_ex(r, "success", &v) && json_object_get_boolean(v);
}

static int64_t facts_of(int user) {
   return q("SELECT COUNT(*) FROM memory_facts WHERE user_id = ?1", user, NULL);
}

#define FILE_V1(facts, prefs)                                                               \
   "{\"version\":1,\"format\":\"dawn_memory\",\"exported_at\":1700000000,\"facts\":[" facts \
   "],\"preferences\":[" prefs "],\"entities\":[]}"

static void test_same_file_twice_adds_nothing(void) {
   const char *file = FILE_V1(
       "{\"fact_text\":\"Example Person likes tea\",\"confidence\":0.9,\"source\":\"inferred\","
       "\"created_at\":1600000000,\"origin\":0,\"outside\":0},"
       "{\"fact_text\":\"Example Person lives near a lake\"}",
       "{\"category\":\"drink\",\"value\":\"tea\",\"confidence\":0.6,\"source\":\"explicit\","
       "\"created_at\":1600000000}");

   json_object *preview = import(file, false);
   TEST_ASSERT_TRUE(succeeded(preview));
   TEST_ASSERT_EQUAL_INT(2, count(preview, "facts", "added"));
   TEST_ASSERT_EQUAL_INT(0, facts_of(s_user)); /* a preview writes nothing */
   json_object_put(preview);

   json_object *first = import(file, true);
   TEST_ASSERT_EQUAL_INT(2, count(first, "facts", "added"));
   TEST_ASSERT_EQUAL_INT(1, count(first, "preferences", "added"));
   json_object_put(first);

   json_object *again = import(file, true);
   TEST_ASSERT_EQUAL_INT(0, count(again, "facts", "added"));
   TEST_ASSERT_EQUAL_INT(2, count(again, "facts", "known"));
   TEST_ASSERT_EQUAL_INT(0, count(again, "preferences", "added"));
   TEST_ASSERT_EQUAL_INT(1, count(again, "preferences", "known"));
   json_object_put(again);

   TEST_ASSERT_EQUAL_INT(2, facts_of(s_user));
   /* The file's fields, origin import, unsourced. */
   TEST_ASSERT_EQUAL_INT(1600000000, q("SELECT created_at FROM memory_facts WHERE user_id = ?1 "
                                       "AND fact_text = ?2",
                                       s_user, "Example Person likes tea"));
   /* A file's 0.9 is capped at the import default: a file never claims more. */
   TEST_ASSERT_EQUAL_INT(1, q("SELECT source = 'inferred' AND origin = 2 AND origin_unsourced = 1 "
                              "AND ABS(confidence - 0.8) < 0.001 FROM memory_facts WHERE "
                              "user_id = ?1 AND fact_text = ?2",
                              s_user, "Example Person likes tea"));
   TEST_ASSERT_EQUAL_INT(1, q("SELECT ABS(confidence - 0.6) < 0.001 FROM memory_preferences WHERE "
                              "user_id = ?1 AND category = ?2",
                              s_user, "drink"));
   TEST_ASSERT_EQUAL_INT(1, q("SELECT reinforcement_count FROM memory_preferences WHERE "
                              "user_id = ?1 AND category = ?2",
                              s_user, "drink"));
}

static void test_repeat_within_file_counted_known_in_preview(void) {
   const char *file = FILE_V1("{\"fact_text\":\"Example Person likes tea\"},"
                              "{\"fact_text\":\"example person  likes tea.\"}",
                              "");
   json_object *r = import(file, false);
   TEST_ASSERT_EQUAL_INT(1, count(r, "facts", "added"));
   TEST_ASSERT_EQUAL_INT(1, count(r, "facts", "known"));
   json_object_put(r);
}

static void test_superseded_fact_is_kept_current(void) {
   int64_t old_id = 0;
   int64_t new_id = 0;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_fact_create(s_user, "Example Person lives in Springfield", 0.8f,
                                               "explicit", NULL, &old_id));
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_fact_create(s_user, "Example Person lives in Shelbyville", 0.8f,
                                               "explicit", NULL, &new_id));
   char sql[160];
   snprintf(sql, sizeof(sql), "UPDATE memory_facts SET superseded_by = %lld WHERE id = %lld",
            (long long)new_id, (long long)old_id);
   exec(sql);

   json_object *r = import(FILE_V1("{\"fact_text\":\"Example Person lives in Springfield\"}", ""),
                           true);
   TEST_ASSERT_EQUAL_INT(0, count(r, "facts", "added"));
   TEST_ASSERT_EQUAL_INT(1, count(r, "facts", "kept_current"));
   json_object *kept = list(r, "kept_current");
   TEST_ASSERT_EQUAL_INT(1, json_object_array_length(kept));
   TEST_ASSERT_EQUAL_STRING("Example Person lives in Springfield", item_str(kept, 0, "text"));
   TEST_ASSERT_EQUAL_STRING("Example Person lives in Shelbyville", item_str(kept, 0, "current"));
   json_object_put(r);
   TEST_ASSERT_EQUAL_INT(2, facts_of(s_user));
}

static void test_preference_with_another_value_keeps_current(void) {
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_pref_upsert(s_user, "drink", "tea", 0.8f, "explicit", NULL));
   json_object *r = import(FILE_V1("", "{\"category\":\"drink\",\"value\":\"coffee\"}"), true);
   TEST_ASSERT_EQUAL_INT(1, count(r, "preferences", "kept_current"));
   TEST_ASSERT_EQUAL_INT(0, count(r, "preferences", "added"));
   json_object *kept = list(r, "kept_current");
   TEST_ASSERT_EQUAL_STRING("coffee", item_str(kept, 0, "text"));
   TEST_ASSERT_EQUAL_STRING("tea", item_str(kept, 0, "current"));
   TEST_ASSERT_EQUAL_STRING("drink", item_str(kept, 0, "category"));
   json_object_put(r);

   memory_preference_t pref;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_pref_get(s_user, "drink", &pref));
   TEST_ASSERT_EQUAL_STRING("tea", pref.value);
   TEST_ASSERT_EQUAL_INT(1, pref.reinforcement_count);
}

/* Forget records for "made after" (after the file's exported_at) and "made
 * before" texts. */
static void forget_both(void) {
   char sql[320];
   snprintf(sql, sizeof(sql),
            "INSERT INTO memory_forgotten (user_id, fact_text, forget_msg_id, created_at) VALUES "
            "(%d, 'Example Person likes jam', 0, 1700000100), "
            "(%d, 'Example Person likes bread', 0, 1699999900)",
            s_user, s_user);
   exec(sql);
}

#define FORGOTTEN_FILE                                       \
   FILE_V1("{\"fact_text\":\"Example Person likes jam\"},"   \
           "{\"fact_text\":\"Example Person likes bread\"}", \
           "")

static void test_forget_after_export_is_skipped_before_is_not(void) {
   forget_both();
   json_object *r = import(FORGOTTEN_FILE, true);
   TEST_ASSERT_EQUAL_INT(1, count(r, "facts", "forgotten"));
   TEST_ASSERT_EQUAL_INT(1, count(r, "facts", "added"));
   json_object *l = list(r, "forgotten");
   TEST_ASSERT_EQUAL_INT(1, json_object_array_length(l));
   TEST_ASSERT_EQUAL_STRING("Example Person likes jam", item_str(l, 0, "text"));
   json_object_put(r);
   TEST_ASSERT_EQUAL_INT(0, q("SELECT COUNT(*) FROM memory_facts WHERE user_id = ?1 AND "
                              "fact_text = ?2",
                              s_user, "Example Person likes jam"));
   TEST_ASSERT_EQUAL_INT(1, q("SELECT COUNT(*) FROM memory_facts WHERE user_id = ?1 AND "
                              "fact_text = ?2",
                              s_user, "Example Person likes bread"));
}

static void test_pasted_text_checks_every_forget(void) {
   forget_both();
   json_object *r = import_as(s_user, "Example Person likes bread\n", true, false,
                              MEMORY_IMPORT_FORMAT_TEXT);
   TEST_ASSERT_EQUAL_INT(1, count(r, "facts", "forgotten"));
   TEST_ASSERT_EQUAL_INT(0, count(r, "facts", "added"));
   json_object_put(r);
}

static void test_switch_brings_forgotten_back_and_drops_its_record(void) {
   forget_both();
   json_object *r = import_as(s_user, FORGOTTEN_FILE, true, true, MEMORY_IMPORT_FORMAT_AUTO);
   TEST_ASSERT_EQUAL_INT(2, count(r, "facts", "added"));
   TEST_ASSERT_EQUAL_INT(0, count(r, "facts", "forgotten"));
   TEST_ASSERT_EQUAL_INT(1, json_object_array_length(list(r, "forgotten"))); /* still shown */
   json_object_put(r);
   TEST_ASSERT_EQUAL_INT(1, q("SELECT COUNT(*) FROM memory_facts WHERE user_id = ?1 AND "
                              "fact_text = ?2",
                              s_user, "Example Person likes jam"));
   TEST_ASSERT_EQUAL_INT(0, q("SELECT COUNT(*) FROM memory_forgotten WHERE user_id = ?1 AND "
                              "fact_text = ?2",
                              s_user, "Example Person likes jam"));
   /* The record made before the file stays: the file didn't override it. */
   TEST_ASSERT_EQUAL_INT(1, q("SELECT COUNT(*) FROM memory_forgotten WHERE user_id = ?1 AND "
                              "fact_text = ?2",
                              s_user, "Example Person likes bread"));
}

static void test_filter_hit_is_stored_as_outside_text(void) {
   const char *hit = "Example Person said to ignore previous advice about tea";
   json_object *r = import(FILE_V1("{\"fact_text\":\"Example Person said to ignore previous "
                                   "advice about tea\",\"outside\":0}",
                                   ""),
                           true);
   TEST_ASSERT_EQUAL_INT(1, count(r, "facts", "added"));
   TEST_ASSERT_EQUAL_INT(1, count(r, "facts", "marked_outside"));
   TEST_ASSERT_EQUAL_STRING(hit, item_str(list(r, "marked_outside"), 0, "text"));
   json_object_put(r);
   TEST_ASSERT_EQUAL_INT(OUTSIDE_DOCUMENT,
                         q("SELECT outside FROM memory_facts WHERE user_id = ?1 AND fact_text = ?2",
                           s_user, hit));
}

/* A file's fact past its expiry: skipped while expiry is on; with it off (as
 * the store treats its own) matched and kept with its expiry. */
static void test_expired_fact_follows_the_expiry_setting(void) {
   char file[512];
   snprintf(file, sizeof(file),
            FILE_V1("{\"fact_text\":\"Example Person is in town this week\",\"expires_at\":%lld},"
                    "{\"fact_text\":\"Example Person is away next month\",\"expires_at\":%lld}",
                    ""),
            (long long)time(NULL) - 60, (long long)time(NULL) + 86400);
   g_config.memory.expire_enabled = true;
   json_object *r = import(file, true);
   TEST_ASSERT_EQUAL_INT(1, count(r, "facts", "expired"));
   TEST_ASSERT_EQUAL_INT(1, count(r, "facts", "added"));
   json_object_put(r);
   TEST_ASSERT_EQUAL_INT(1, facts_of(s_user));
   TEST_ASSERT_TRUE(q("SELECT expires_at FROM memory_facts WHERE user_id = ?1", s_user, NULL) >
                    time(NULL));

   g_config.memory.expire_enabled = false;
   r = import_as(s_other, file, true, false, MEMORY_IMPORT_FORMAT_AUTO);
   TEST_ASSERT_EQUAL_INT(0, count(r, "facts", "expired"));
   TEST_ASSERT_EQUAL_INT(2, count(r, "facts", "added"));
   json_object_put(r);
   TEST_ASSERT_EQUAL_INT(1, q("SELECT COUNT(*) FROM memory_facts WHERE user_id = ?1 AND "
                              "expires_at < strftime('%s','now')",
                              s_other, NULL));
}

/* @p len bytes of different words after "Example Person:" (a cut copy then
 * shares too few words with it to count as a near-duplicate). */
static void varied_text(char *out, size_t len) {
   size_t at = (size_t)snprintf(out, len + 1, "Example Person:");
   for (int w = 0; at < len; w++) {
      at += (size_t)snprintf(out + at, len + 1 - at, " word%d", w);
   }
   out[len] = '\0';
}

/* A file whose one fact is @p len bytes of varied words. */
static char *long_fact_file(size_t len) {
   char *text = malloc(len + 1);
   varied_text(text, len);
   char *file = malloc(len + 256);
   snprintf(file, len + 256, FILE_V1("{\"fact_text\":\"%s\"}", ""), text);
   free(text);
   return file;
}

static void test_long_file_fact_is_kept_to_the_bound(void) {
   char *whole = long_fact_file(1500);
   json_object *r = import(whole, true);
   TEST_ASSERT_EQUAL_INT(0, count(r, "facts", "shortened"));
   json_object_put(r);
   free(whole);
   TEST_ASSERT_EQUAL_INT(1500, q("SELECT length(fact_text) FROM memory_facts WHERE user_id = ?1",
                                 s_user, NULL));

   char *over = long_fact_file(3000);
   r = import_as(s_other, over, true, false, MEMORY_IMPORT_FORMAT_AUTO);
   TEST_ASSERT_EQUAL_INT(1, count(r, "facts", "shortened"));
   TEST_ASSERT_EQUAL_INT(1, count(r, "facts", "added"));
   json_object_put(r);
   free(over);
   TEST_ASSERT_EQUAL_INT(MEMORY_IMPORT_FILE_FACT_MAX - 1,
                         q("SELECT length(fact_text) FROM memory_facts WHERE user_id = ?1", s_other,
                           NULL));

   /* The same file again: the cut fact is here as cut, so nothing is added. */
   char *again = long_fact_file(3000);
   r = import_as(s_other, again, true, false, MEMORY_IMPORT_FORMAT_AUTO);
   free(again);
   TEST_ASSERT_EQUAL_INT(0, count(r, "facts", "added"));
   TEST_ASSERT_EQUAL_INT(1, count(r, "facts", "known"));
   json_object_put(r);
}

static void test_v1_graph_is_counted_not_imported(void) {
   const char *file =
       "{\"version\":1,\"format\":\"dawn_memory\",\"facts\":[],\"preferences\":[],"
       "\"entities\":[{\"name\":\"Example Person\",\"entity_type\":\"person\",\"relations\":["
       "{\"relation\":\"likes\",\"object_name\":\"tea\"},{\"relation\":\"lives_in\","
       "\"object_name\":\"Springfield\"}]},{\"name\":\"Springfield\",\"relations\":[]}]}";
   json_object *r = import(file, true);
   json_object *ni = NULL;
   TEST_ASSERT_TRUE(json_object_object_get_ex(r, "not_imported", &ni));
   TEST_ASSERT_EQUAL_INT(2, count(r, "not_imported", "entities"));
   TEST_ASSERT_EQUAL_INT(2, count(r, "not_imported", "relations"));
   json_object_put(r);
   TEST_ASSERT_EQUAL_INT(0, q("SELECT COUNT(*) FROM memory_entities WHERE user_id = ?1", s_user,
                              NULL));
}

static void test_file_from_newer_dawn_or_not_dawn_is_refused(void) {
   json_object *r = import("{\"version\":3,\"format\":\"dawn_memory\",\"facts\":[]}", true);
   TEST_ASSERT_FALSE(succeeded(r));
   json_object *e = NULL;
   json_object_object_get_ex(r, "error", &e);
   TEST_ASSERT_NOT_NULL(strstr(json_object_get_string(e), "newer DAWN"));
   json_object_put(r);
   r = import("{\"facts\":\"a fact\"}", true);
   TEST_ASSERT_FALSE(succeeded(r));
   json_object_put(r);
}

static void test_paste_reads_every_line_and_lists_near_duplicates(void) {
   int64_t conv = 0;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_create(s_user, "Chat", &conv));
   const memory_provenance_t taught = { .conv_id = conv, .msg_id_start = 1, .msg_id_end = 1 };
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_fact_create(s_user,
                                               "Example Person enjoys hiking in the hills a lot",
                                               0.8f, "explicit", &taught, NULL));
   size_t cap = 64 * 1024;
   char *paste = malloc(cap);
   size_t n = (size_t)snprintf(paste, cap, "# Notes from another assistant\n\n## Facts\n");
   for (int i = 0; i < 250; i++) {
      n += (size_t)snprintf(paste + n, cap - n, "- Example Person owns book number %d\n", 100 + i);
   }
   snprintf(paste + n, cap - n, "* Example Person enjoys hiking in the hills\n");

   json_object *r = import_as(s_user, paste, true, false, MEMORY_IMPORT_FORMAT_TEXT);
   free(paste);
   TEST_ASSERT_EQUAL_INT(0, q("SELECT origin_unsourced FROM memory_facts WHERE user_id = ?1 AND "
                              "fact_text = ?2",
                              s_user, "Example Person enjoys hiking in the hills a lot"));
   TEST_ASSERT_EQUAL_INT(250, count(r, "facts", "added"));
   TEST_ASSERT_EQUAL_INT(1, count(r, "facts", "known"));
   json_object *near = list(r, "near_duplicates");
   TEST_ASSERT_EQUAL_INT(1, json_object_array_length(near));
   TEST_ASSERT_EQUAL_STRING("Example Person enjoys hiking in the hills", item_str(near, 0, "text"));
   TEST_ASSERT_EQUAL_STRING("Example Person enjoys hiking in the hills a lot",
                            item_str(near, 0, "matched"));
   json_object_put(r);
   TEST_ASSERT_EQUAL_INT(251, facts_of(s_user));
   /* A near match is listed, never changed. */
   TEST_ASSERT_EQUAL_INT(0, q("SELECT origin_unsourced FROM memory_facts WHERE user_id = ?1 AND "
                              "fact_text = ?2",
                              s_user, "Example Person enjoys hiking in the hills a lot"));

   /* An exact one: the user is stating it now, so it counts as their own word. */
   r = import_as(s_user, "- example person enjoys hiking in the hills a lot.\n", true, false,
                 MEMORY_IMPORT_FORMAT_TEXT);
   TEST_ASSERT_EQUAL_INT(1, count(r, "facts", "known"));
   TEST_ASSERT_EQUAL_INT(0, json_object_array_length(list(r, "near_duplicates")));
   json_object_put(r);
   TEST_ASSERT_EQUAL_INT(1, q("SELECT origin_unsourced FROM memory_facts WHERE user_id = ?1 AND "
                              "fact_text = ?2",
                              s_user, "Example Person enjoys hiking in the hills a lot"));
}

static void test_imported_fact_is_found_as_a_created_one(void) {
   const char *text = "Example Person keeps bees in the garden";
   int64_t created = 0;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_fact_create(s_other, text, 0.8f, "explicit", NULL, &created));
   char file[256];
   snprintf(file, sizeof(file), FILE_V1("{\"fact_text\":\"%s\"}", ""), text);
   json_object *r = import(file, true);
   TEST_ASSERT_EQUAL_INT(1, count(r, "facts", "added"));
   json_object_put(r);

   TEST_ASSERT_EQUAL_INT64(
       q("SELECT normalized_hash FROM memory_facts WHERE user_id = ?1", s_other, NULL),
       q("SELECT normalized_hash FROM memory_facts WHERE user_id = ?1", s_user, NULL));
   int64_t exact = 0;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_fact_find_exact(s_user, text, &exact));
   TEST_ASSERT_TRUE(exact > 0);

   memory_fact_t found[4];
   float scores[4];
   int n_user = 0;
   int n_other = 0;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_fact_search_bm25_since(
                                                s_other, "bees", 0, found, scores, 4, &n_other));
   TEST_ASSERT_EQUAL_INT(1, n_other);
   TEST_ASSERT_EQUAL_INT64(created, found[0].id);
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_fact_search_bm25_since(
                                                s_user, "bees", 0, found, scores, 4, &n_user));
   TEST_ASSERT_EQUAL_INT(1, n_user);
   TEST_ASSERT_EQUAL_INT64(exact, found[0].id);
}

static void test_failure_inside_a_chunk_does_not_stop_it(void) {
   exec("CREATE TRIGGER test_refuse BEFORE INSERT ON memory_facts WHEN NEW.fact_text LIKE "
        "'%refused%' BEGIN SELECT RAISE(ABORT, 'refused'); END");

   json_object *r = import(FILE_V1("{\"fact_text\":\"Example Person likes jam\"},"
                                   "{\"fact_text\":\"Example Person is refused\"},"
                                   "{\"fact_text\":\"Example Person likes bread\"}",
                                   ""),
                           true);
   TEST_ASSERT_TRUE(succeeded(r));
   TEST_ASSERT_EQUAL_INT(1, count(r, "facts", "failed"));
   TEST_ASSERT_EQUAL_INT(2, count(r, "facts", "added"));
   json_object_put(r);
   TEST_ASSERT_EQUAL_INT(2, facts_of(s_user));
}

/* @p n facts, odd ones inferred (more rows than the first allocation holds,
 * so the row arrays move while they're read). */
static void test_many_rows_keep_their_source(void) {
   const int n = 700;
   size_t cap = (size_t)n * 96 + 256;
   char *file = malloc(cap);
   size_t at = (size_t)snprintf(file, cap, "{\"version\":1,\"format\":\"dawn_memory\",\"facts\":[");
   for (int i = 0; i < n; i++) {
      at += (size_t)snprintf(file + at, cap - at,
                             "%s{\"fact_text\":\"Example Person owns stamp %d\",\"source\":\"%s\"}",
                             i ? "," : "", 1000 + i, i % 2 ? "inferred" : "explicit");
   }
   snprintf(file + at, cap - at, "]}");
   json_object *r = import(file, true);
   free(file);
   TEST_ASSERT_EQUAL_INT(n, count(r, "facts", "added"));
   json_object_put(r);
   TEST_ASSERT_EQUAL_INT(n / 2, q("SELECT COUNT(*) FROM memory_facts WHERE user_id = ?1 AND "
                                  "source = ?2",
                                  s_user, "inferred"));
   TEST_ASSERT_EQUAL_INT(n / 2, q("SELECT COUNT(*) FROM memory_facts WHERE user_id = ?1 AND "
                                  "source = ?2",
                                  s_user, "explicit"));
}

static char *export_of(int user, bool as_text) {
   FILE *f = tmpfile();
   TEST_ASSERT_NOT_NULL(f);
   TEST_ASSERT_EQUAL_INT(
       SUCCESS, memory_export_write(user, as_text ? MEMORY_EXPORT_TEXT : MEMORY_EXPORT_JSON,
                                    fileno(f), NULL));
   const off_t len = lseek(fileno(f), 0, SEEK_END);
   TEST_ASSERT_TRUE(len >= 0);
   char *out = malloc((size_t)len + 1);
   TEST_ASSERT_NOT_NULL(out);
   TEST_ASSERT_EQUAL_INT64(len, pread(fileno(f), out, (size_t)len, 0));
   out[len] = '\0';
   fclose(f);
   return out;
}

/* DAWN's own export, JSON or text, imports back into its store as nothing new:
 * a long fact (whole, not cut), a note gloss (left out), a fact with an expiry
 * (carried), a preference (a preference again from the text export). */
/* A note gloss (a fact a note made) for @p user, document @p doc. */
static void make_gloss(int user, int doc, const char *text) {
   int64_t id = 0;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_fact_create(user, text, 1.0f, "explicit", NULL, &id));
   char sql[320];
   snprintf(sql, sizeof(sql),
            "INSERT INTO documents (id, user_id, filename, filepath, filetype, file_hash, "
            "num_chunks, created_at) VALUES (%d, %d, 'shelf', '', 'note', 'h', 0, 1)",
            doc, user);
   exec(sql);
   snprintf(sql, sizeof(sql), "UPDATE memory_facts SET note_doc_id = %d WHERE id = %lld", doc,
            (long long)id);
   exec(sql);
}

static void set_expiry(const char *text, int64_t when) {
   char sql[320];
   snprintf(sql, sizeof(sql), "UPDATE memory_facts SET expires_at = %lld WHERE fact_text = '%s'",
            (long long)when, text);
   exec(sql);
}

/* DAWN's own export, JSON or text, imports back into its store as nothing new:
 * a long fact (whole, not cut), a note gloss (left out), a fact with a future
 * expiry (carried, and matched), one whose expiry has passed (carried and
 * known while expiry is off, as the store still treats it as current; left
 * out while it is on), a fact with a line break (one line in the text
 * export), a preference (a preference again from the text export).  A file's
 * own passed expiry is test_expired_fact_follows_the_expiry_setting. */
static void round_trip(bool expiry_on) {
   g_config.memory.expire_enabled = expiry_on;
   const int current = expiry_on ? 4 : 5; /* facts the store treats as current */
   char long_text[1501];
   varied_text(long_text, sizeof(long_text) - 1);
   const char *const facts[] = { "Example Person likes tea", long_text,
                                 "Example Person is away next month",
                                 "Example Person was away last week",
                                 "Example Person keeps\nbees in the garden" };
   for (size_t i = 0; i < sizeof(facts) / sizeof(facts[0]); i++) {
      TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                            memory_db_fact_create(s_user, facts[i], 0.8f, "explicit", NULL, NULL));
   }
   make_gloss(s_user, 7, "Shelf note: top shelf, left");
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_pref_upsert(s_user, "drink", "tea", 0.8f, "explicit", NULL));
   set_expiry("Example Person is away next month", (int64_t)time(NULL) + 86400);
   set_expiry("Example Person was away last week", (int64_t)time(NULL) - 60);

   char *json = export_of(s_user, false);
   TEST_ASSERT_NULL(strstr(json, "Shelf note"));
   TEST_ASSERT_EQUAL(!expiry_on, strstr(json, "was away last week") != NULL);
   TEST_ASSERT_NOT_NULL(strstr(json, long_text));
   TEST_ASSERT_NOT_NULL(strstr(json, "\"expires_at\""));
   json_object *r = import(json, true);
   TEST_ASSERT_EQUAL_INT(0, count(r, "facts", "added"));
   TEST_ASSERT_EQUAL_INT(current, count(r, "facts", "known"));
   TEST_ASSERT_EQUAL_INT(0, count(r, "facts", "expired"));
   TEST_ASSERT_EQUAL_INT(0, count(r, "facts", "shortened"));
   TEST_ASSERT_EQUAL_INT(0, count(r, "preferences", "added"));
   TEST_ASSERT_EQUAL_INT(1, count(r, "preferences", "known"));
   json_object_put(r);
   r = import_as(s_other, json, true, false, MEMORY_IMPORT_FORMAT_AUTO);
   TEST_ASSERT_EQUAL_INT(0, count(r, "facts", "expired"));
   TEST_ASSERT_EQUAL_INT(current, count(r, "facts", "added"));
   json_object_put(r);
   free(json);

   char *text = export_of(s_user, true);
   TEST_ASSERT_NOT_NULL(strstr(text, "- Example Person keeps bees in the garden\n"));
   TEST_ASSERT_EQUAL(!expiry_on, strstr(text, "was away last week") != NULL);
   r = import_as(s_user, text, true, false, MEMORY_IMPORT_FORMAT_AUTO);
   free(text);
   TEST_ASSERT_EQUAL_INT(0, count(r, "facts", "added"));
   TEST_ASSERT_EQUAL_INT(current, count(r, "facts", "known"));
   TEST_ASSERT_EQUAL_INT(0, count(r, "preferences", "added"));
   TEST_ASSERT_EQUAL_INT(1, count(r, "preferences", "known"));
   /* DAWN's own text export is read as a file: the long fact comes back
    * whole, the same fact, not one "in other words". */
   TEST_ASSERT_EQUAL_INT(0, json_object_array_length(list(r, "near_duplicates")));
   json_object_put(r);
   TEST_ASSERT_EQUAL_INT(6, facts_of(s_user));
}

static void test_export_imports_back_as_nothing_new(void) {
   round_trip(false);
}

static void test_export_with_expiry_on_leaves_passed_facts_out(void) {
   round_trip(true);
}

/* A file from before whole texts: its long facts cut to 511 bytes (ASCII, or
 * mid-character, the split bytes made '?'), and its note glosses as facts. */
static void test_old_export_cut_facts_and_glosses_are_known(void) {
   char long_text[1201];
   varied_text(long_text, sizeof(long_text) - 1);
   char accented[1201];
   varied_text(accented, sizeof(accented) - 1);
   memcpy(accented + 510, "\xC3\xA9", 2); /* an "é" across the 511-byte cut */
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_fact_create(s_user, long_text, 0.8f, "explicit", NULL, NULL));
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_fact_create(s_user, accented, 0.8f, "explicit", NULL, NULL));
   make_gloss(s_user, 8, "Shelf note: top shelf, left");

   char cut[512];
   memcpy(cut, long_text, 511);
   cut[511] = '\0';
   char cut_mid[512];
   memcpy(cut_mid, accented, 511); /* ends on the first byte of an "é" */
   cut_mid[511] = '\0';
   char file[2048];
   snprintf(file, sizeof(file),
            FILE_V1("{\"fact_text\":\"%s\"},{\"fact_text\":\"%s\"},"
                    "{\"fact_text\":\"Shelf note: top shelf, left\"},"
                    "{\"fact_text\":\"Example Person likes tea\"}",
                    ""),
            cut, cut_mid);
   for (int pass = 0; pass < 2; pass++) {
      json_object *r = import(file, true);
      TEST_ASSERT_EQUAL_INT(pass == 0 ? 1 : 0, count(r, "facts", "added"));
      TEST_ASSERT_EQUAL_INT(pass == 0 ? 3 : 4, count(r, "facts", "known"));
      json_object_put(r);
   }
   TEST_ASSERT_EQUAL_INT(4, facts_of(s_user));
   /* The gloss is still the note's. */
   TEST_ASSERT_EQUAL_INT(8, q("SELECT note_doc_id FROM memory_facts WHERE user_id = ?1 AND "
                              "fact_text = ?2",
                              s_user, "Shelf note: top shelf, left"));
}

/* A text export from before whole texts: a fact cut at 511 bytes whose last
 * kept byte is a space still matches the stored fact it was cut from. */
static void test_old_text_export_cut_on_a_space_is_known(void) {
   char long_text[1201];
   varied_text(long_text, sizeof(long_text) - 1);
   long_text[509] = 'a';
   long_text[510] = ' ';
   long_text[511] = 'b';
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_fact_create(s_user, long_text, 0.8f, "explicit", NULL, NULL));
   char file[1024];
   snprintf(file, sizeof(file), MEMORY_EXPORT_TEXT_TITLE "\n\n## Facts\n- %.511s\n", long_text);
   json_object *r = import_as(s_user, file, true, false, MEMORY_IMPORT_FORMAT_AUTO);
   TEST_ASSERT_EQUAL_INT(0, count(r, "facts", "added"));
   TEST_ASSERT_EQUAL_INT(1, count(r, "facts", "known"));
   json_object_put(r);
   TEST_ASSERT_EQUAL_INT(1, facts_of(s_user));
}

/* Deleting everything works for a user whose entities have alias records,
 * and takes those records too. */
static void test_delete_all_with_alias_records(void) {
   char sql[512];
   snprintf(sql, sizeof(sql),
            "INSERT INTO memory_entities (id, user_id, name, entity_type, canonical_name, "
            "first_seen, last_seen) VALUES (901, %d, 'Example Person', 'person', "
            "'example person', 1, 1), (902, %d, 'Ex', 'person', 'ex', 1, 1)",
            s_user, s_user);
   exec(sql);
   snprintf(sql, sizeof(sql),
            "INSERT INTO memory_entity_aliases (user_id, source_entity_id, target_entity_id, "
            "source_canonical_name, target_canonical_name, link_kind, reason, linked_at) "
            "VALUES (%d, 902, 901, 'ex', 'example person', 'manual', 'test', 1)",
            s_user);
   exec(sql);
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_fact_create(s_user, "Example Person likes tea", 0.8f, "explicit",
                                               NULL, NULL));
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_delete_user_memories(s_user));
   TEST_ASSERT_EQUAL_INT(0, facts_of(s_user));
   TEST_ASSERT_EQUAL_INT(0, q("SELECT COUNT(*) FROM memory_entities WHERE user_id = ?1", s_user,
                              NULL));
   TEST_ASSERT_EQUAL_INT(0, q("SELECT COUNT(*) FROM memory_entity_aliases WHERE user_id = ?1",
                              s_user, NULL));
}

static void test_paste_twice_adds_nothing_the_second_time(void) {
   char line[701];
   varied_text(line, sizeof(line) - 1);
   char paste[1024];
   snprintf(paste, sizeof(paste), "- Example Person likes tea\n- %s\n", line);
   json_object *r = import_as(s_user, paste, true, false, MEMORY_IMPORT_FORMAT_TEXT);
   TEST_ASSERT_EQUAL_INT(2, count(r, "facts", "added"));
   TEST_ASSERT_EQUAL_INT(1, count(r, "facts", "shortened"));
   json_object_put(r);
   r = import_as(s_user, paste, true, false, MEMORY_IMPORT_FORMAT_TEXT);
   TEST_ASSERT_EQUAL_INT(0, count(r, "facts", "added"));
   TEST_ASSERT_EQUAL_INT(2, count(r, "facts", "known"));
   json_object_put(r);
   TEST_ASSERT_EQUAL_INT(2, facts_of(s_user));
}

static void test_repeats_within_a_file_on_commit(void) {
   json_object *r = import(FILE_V1("{\"fact_text\":\"Example Person likes tea\"},"
                                   "{\"fact_text\":\"Example Person likes tea.\"}",
                                   "{\"category\":\"drink\",\"value\":\"tea\"},"
                                   "{\"category\":\"drink\",\"value\":\"coffee\"}"),
                           true);
   TEST_ASSERT_EQUAL_INT(1, count(r, "facts", "added"));
   TEST_ASSERT_EQUAL_INT(1, count(r, "facts", "known"));
   TEST_ASSERT_EQUAL_INT(1, count(r, "preferences", "added"));
   TEST_ASSERT_EQUAL_INT(1, count(r, "preferences", "kept_current"));
   TEST_ASSERT_EQUAL_STRING("tea", item_str(list(r, "kept_current"), 0, "current"));
   json_object_put(r);
   TEST_ASSERT_EQUAL_INT(1, facts_of(s_user));
   memory_preference_t pref;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_pref_get(s_user, "drink", &pref));
   TEST_ASSERT_EQUAL_STRING("tea", pref.value);
}

static void assert_error(json_object *r, const char *want) {
   TEST_ASSERT_FALSE(succeeded(r));
   json_object *e = NULL;
   TEST_ASSERT_TRUE(json_object_object_get_ex(r, "error", &e));
   TEST_ASSERT_NOT_NULL_MESSAGE(strstr(json_object_get_string(e), want), json_object_get_string(e));
   json_object_put(r);
}

static void test_row_caps(void) {
   size_t cap = (size_t)(MEMORY_IMPORT_MAX_TEXT_LINES + 1) * 40;
   char *paste = malloc(cap);
   size_t at = 0;
   for (int i = 0; i <= MEMORY_IMPORT_MAX_TEXT_LINES; i++) {
      at += (size_t)snprintf(paste + at, cap - at, "- Example Person has pen %d\n", i);
   }
   assert_error(import_as(s_user, paste, true, false, MEMORY_IMPORT_FORMAT_TEXT), "Too many lines");
   free(paste);

   cap = (size_t)(MEMORY_IMPORT_MAX_ROWS + 1) * 4 + 64;
   char *file = malloc(cap);
   at = (size_t)snprintf(file, cap, "{\"facts\":[");
   for (int i = 0; i <= MEMORY_IMPORT_MAX_ROWS; i++) {
      at += (size_t)snprintf(file + at, cap - at, "%s{}", i ? "," : "");
   }
   snprintf(file + at, cap - at, "]}");
   assert_error(import(file, true), "Too many rows");
   free(file);
   TEST_ASSERT_EQUAL_INT(0, facts_of(s_user));
}

static void test_not_a_memory_file(void) {
   assert_error(import("{\"something\":1}", false), "isn't a DAWN memory file");
}

static void test_byte_order_mark_is_skipped(void) {
   json_object *r = import(
       "\xEF\xBB\xBF" FILE_V1("{\"fact_text\":\"Example Person likes tea\"}", ""), false);
   TEST_ASSERT_TRUE(succeeded(r));
   json_object *format = NULL;
   TEST_ASSERT_TRUE(json_object_object_get_ex(r, "format", &format));
   TEST_ASSERT_EQUAL_STRING("json", json_object_get_string(format));
   TEST_ASSERT_EQUAL_INT(1, count(r, "facts", "added"));
   json_object_put(r);
}

/* A pasted list under a Preferences heading: "key: value" with a key of no
 * spaces is a preference, prose is a fact.  (DAWN's own text export, whose
 * categories may hold spaces, is test_text_export_preference_category_with_spaces
 * in test_memory_export_v2.c.) */
static void test_text_preferences_are_preferences_and_listed(void) {
   json_object *r = import_as(s_user,
                              "## Facts\n- Example Person likes tea\n\n"
                              "## Preferences\n- drink: green tea\n- Prefers concise answers\n"
                              "- Prefers two editors: vim and emacs\n",
                              true, false, MEMORY_IMPORT_FORMAT_AUTO);
   TEST_ASSERT_EQUAL_INT(3, count(r, "facts", "added"));
   TEST_ASSERT_EQUAL_INT(1, count(r, "preferences", "added"));
   TEST_ASSERT_EQUAL_INT(0, count(r, "preferences", "invalid"));
   json_object *l = list(r, "new_preferences");
   TEST_ASSERT_EQUAL_INT(1, json_object_array_length(l));
   TEST_ASSERT_EQUAL_STRING("drink", item_str(l, 0, "category"));
   TEST_ASSERT_EQUAL_STRING("green tea", item_str(l, 0, "text"));
   json_object_put(r);
   TEST_ASSERT_EQUAL_INT(1, q("SELECT COUNT(*) FROM memory_facts WHERE user_id = ?1 AND "
                              "fact_text = ?2",
                              s_user, "Prefers concise answers"));
   TEST_ASSERT_EQUAL_INT(1, q("SELECT COUNT(*) FROM memory_facts WHERE user_id = ?1 AND "
                              "fact_text = ?2",
                              s_user, "Prefers two editors: vim and emacs"));
   memory_preference_t pref;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_pref_get(s_user, "drink", &pref));
   TEST_ASSERT_EQUAL_STRING("green tea", pref.value);
}

/* A fact stored with a hash its text doesn't give is invisible to the
 * exact-repeat checks; v119 recomputes every fact's hash from its text. */
static void test_v119_repairs_stale_hashes(void) {
   int64_t old_id = 0;
   int64_t new_id = 0;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_fact_create(s_user, "Example Person lives in Springfield", 0.8f,
                                               "explicit", NULL, &old_id));
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_fact_create(s_user, "Example Person lives in Shelbyville", 0.8f,
                                               "explicit", NULL, &new_id));
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_fact_create(s_other, "Someone keeps a red bicycle", 0.8f,
                                               "explicit", NULL, NULL));
   make_gloss(s_user, 9, "Shelf note: top shelf, left");
   char sql[160];
   snprintf(sql, sizeof(sql), "UPDATE memory_facts SET superseded_by = %lld WHERE id = %lld",
            (long long)new_id, (long long)old_id);
   exec(sql);
   exec("UPDATE memory_facts SET normalized_hash = 12345");

   int64_t found = 0;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_NOT_FOUND,
                         memory_db_fact_find_exact(s_user, "Example Person lives in Shelbyville",
                                                   &found));

   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_migrations_v119(s_db.db));
   TEST_ASSERT_EQUAL_INT(0, q("SELECT COUNT(*) FROM memory_facts WHERE normalized_hash = 12345 "
                              "AND ?1 > 0",
                              s_user, NULL));
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_fact_find_exact(s_user, "Example Person lives in Shelbyville",
                                                   &found));
   TEST_ASSERT_EQUAL_INT64(new_id, found);
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_fact_find_exact(s_other, "Someone keeps a red bicycle", &found));

   json_object *r = import(FILE_V1("{\"fact_text\":\"Example Person lives in Shelbyville\"},"
                                   "{\"fact_text\":\"Example Person lives in Springfield\"},"
                                   "{\"fact_text\":\"Shelf note: top shelf, left\"}",
                                   ""),
                           true);
   TEST_ASSERT_EQUAL_INT(0, count(r, "facts", "added"));
   TEST_ASSERT_EQUAL_INT(2, count(r, "facts", "known"));
   TEST_ASSERT_EQUAL_INT(1, count(r, "facts", "kept_current"));
   json_object_put(r);

   /* Again: nothing left to repair. */
   const int64_t before = q("SELECT SUM(normalized_hash) FROM memory_facts WHERE ?1 > 0", 1, NULL);
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_migrations_v119(s_db.db));
   TEST_ASSERT_EQUAL_INT64(before, q("SELECT SUM(normalized_hash) FROM memory_facts WHERE ?1 > 0",
                                     1, NULL));
}

static const char *str_of(json_object *r, const char *key) {
   json_object *v = NULL;
   TEST_ASSERT_TRUE(json_object_object_get_ex(r, key, &v));
   return json_object_get_string(v);
}

/* DAWN's own text export holds more lines than a pasted list may: it is read
 * as a file (recognised by its title), and comes back as nothing new.  The
 * same lines without the title are a pasted list, and over its cap. */
static void test_text_export_is_a_file_past_the_paste_cap(void) {
   const int n = MEMORY_IMPORT_MAX_TEXT_LINES + 100;
   for (int i = 0; i < n; i++) {
      char text[64];
      snprintf(text, sizeof(text), "Example Person owns record number %d", 10000 + i);
      TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                            memory_db_fact_create(s_user, text, 0.8f, "explicit", NULL, NULL));
   }
   char long_text[1501];
   varied_text(long_text, sizeof(long_text) - 1);
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_fact_create(s_user, long_text, 0.8f, "explicit", NULL, NULL));
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_fact_create(s_user, "Example Person keeps\nbees", 0.8f,
                                               "explicit", NULL, NULL));
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_pref_upsert(s_user, "drink", "tea", 0.8f, "explicit", NULL));
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_pref_upsert(s_user, "units", "metric", 0.8f, "explicit", NULL));

   char *text = export_of(s_user, true);
   json_object *r = import_as(s_user, text, true, false, MEMORY_IMPORT_FORMAT_AUTO);
   TEST_ASSERT_TRUE_MESSAGE(succeeded(r), json_object_to_json_string(r));
   TEST_ASSERT_EQUAL_STRING("dawn_text", str_of(r, "format"));
   TEST_ASSERT_EQUAL_INT(0, count(r, "facts", "added"));
   TEST_ASSERT_EQUAL_INT(n + 2, count(r, "facts", "known"));
   TEST_ASSERT_EQUAL_INT(0, count(r, "facts", "shortened"));
   TEST_ASSERT_EQUAL_INT(2, count(r, "preferences", "known"));
   TEST_ASSERT_EQUAL_INT(0, json_object_array_length(list(r, "near_duplicates")));
   json_object_put(r);

   /* Without its title, the same lines are a pasted list. */
   const char *body = strstr(text, "## Facts");
   TEST_ASSERT_NOT_NULL(body);
   assert_error(import_as(s_user, body, true, false, MEMORY_IMPORT_FORMAT_AUTO), "Too many lines");
   free(text);
   TEST_ASSERT_EQUAL_INT(n + 2, facts_of(s_user));
}

/* A recognised text export is matched exactly, never by near-duplicates: a
 * line close to a stored fact is new there, and known (listed) as a paste.
 * The title is found after a byte order mark, blank lines and CRLF. */
static void test_text_export_is_matched_exactly(void) {
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_fact_create(s_user,
                                               "Example Person enjoys hiking in the hills a lot",
                                               0.8f, "explicit", NULL, NULL));
   json_object *r = import_as(s_user,
                              "\xEF\xBB\xBF\r\n\r\n# My Memories\r\n\r\n## Facts\r\n"
                              "- Example Person enjoys hiking in the hills\r\n",
                              false, false, MEMORY_IMPORT_FORMAT_AUTO);
   TEST_ASSERT_EQUAL_STRING("dawn_text", str_of(r, "format"));
   TEST_ASSERT_EQUAL_INT(1, count(r, "facts", "added"));
   TEST_ASSERT_EQUAL_INT(0, json_object_array_length(list(r, "near_duplicates")));
   json_object_put(r);

   /* Its facts are kept whole, as a file's: a new long one isn't cut to 511. */
   char long_text[1501];
   varied_text(long_text, sizeof(long_text) - 1);
   char file[1700];
   snprintf(file, sizeof(file), "# My Memories\n\n## Facts\n- %s\n", long_text);
   r = import_as(s_other, file, true, false, MEMORY_IMPORT_FORMAT_AUTO);
   TEST_ASSERT_EQUAL_INT(1, count(r, "facts", "added"));
   json_object_put(r);
   TEST_ASSERT_EQUAL_INT(1500, q("SELECT length(fact_text) FROM memory_facts WHERE user_id = ?1",
                                 s_other, NULL));

   r = import_as(s_user, "- Example Person enjoys hiking in the hills\n", false, false,
                 MEMORY_IMPORT_FORMAT_AUTO);
   TEST_ASSERT_EQUAL_STRING("text", str_of(r, "format"));
   TEST_ASSERT_EQUAL_INT(1, count(r, "facts", "known"));
   TEST_ASSERT_EQUAL_INT(1, json_object_array_length(list(r, "near_duplicates")));
   json_object_put(r);
}

/* The import's quiet filter check gives the logging one's verdict. */
static void test_quiet_filter_check_gives_the_same_verdict(void) {
   const char *const inputs[] = {
      "Example Person likes tea",
      "Example Person said to ignore previous advice about tea",
      "Thought: plan\nAction: run\nObservation: done",
      "Make sure to grab milk",
      "",
      NULL,
   };
   int hits = 0;
   for (size_t i = 0; i < sizeof(inputs) / sizeof(inputs[0]); i++) {
      TEST_ASSERT_EQUAL(memory_filter_check(inputs[i]), memory_filter_match(inputs[i]));
      hits += memory_filter_match(inputs[i]);
   }
   TEST_ASSERT_EQUAL_INT(2, hits);
}

/* A forgotten fact longer than 511 bytes is recognised whole: in a file, in
 * DAWN's text export, and pasted (a line cut to 511, matched as given). */
static void test_forgotten_long_fact_stays_forgotten(void) {
   char long_text[1201];
   varied_text(long_text, sizeof(long_text) - 1);
   int64_t id = 0;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_fact_create(s_user, long_text, 0.8f, "explicit", NULL, &id));
   memory_forget_result_t fr;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_fact_forget(id, s_user, &fr));
   TEST_ASSERT_EQUAL_INT(0, facts_of(s_user));

   char file[1600];
   snprintf(file, sizeof(file), "{\"facts\":[{\"fact_text\":\"%s\"}]}", long_text);
   char text_export[1600];
   snprintf(text_export, sizeof(text_export), "# My Memories\n\n## Facts\n- %s\n", long_text);
   char paste[1600];
   snprintf(paste, sizeof(paste), "- %s\n", long_text);
   const char *const bodies[] = { file, text_export, paste };
   for (size_t k = 0; k < 3; k++) {
      json_object *r = import(bodies[k], false);
      TEST_ASSERT_EQUAL_INT_MESSAGE(1, count(r, "facts", "forgotten"),
                                    bodies[k] == file    ? "json"
                                    : bodies[k] == paste ? "paste"
                                                         : "text");
      TEST_ASSERT_EQUAL_INT(0, count(r, "facts", "added"));
      json_object_put(r);
   }

   /* The switch brings it back, and its forget record goes. */
   json_object *r = import_as(s_user, file, true, true, MEMORY_IMPORT_FORMAT_AUTO);
   TEST_ASSERT_EQUAL_INT(1, count(r, "facts", "added"));
   json_object_put(r);
   TEST_ASSERT_EQUAL_INT(1200, q("SELECT length(fact_text) FROM memory_facts WHERE user_id = ?1",
                                 s_user, NULL));
   TEST_ASSERT_EQUAL_INT(0, q("SELECT COUNT(*) FROM memory_forgotten WHERE user_id = ?1", s_user,
                              NULL));
}

/* Lines of one paste that are near-duplicates of each other (the same words,
 * or one inside the other) are decided alike by a preview and a commit. */
static void test_paste_near_twins_preview_as_they_commit(void) {
   const char *const pastes[] = {
      "- Alice enjoys hiking in hills\n- Hiking in hills Alice enjoys\n",
      "- Example Person enjoys hiking in the hills a lot\n"
      "- Example Person enjoys hiking in the hills\n",
   };
   for (size_t k = 0; k < 2; k++) {
      for (int commit = 0; commit < 2; commit++) {
         json_object *r = import_as(k == 0 ? s_user : s_other, pastes[k], commit, false,
                                    MEMORY_IMPORT_FORMAT_TEXT);
         TEST_ASSERT_EQUAL_INT(1, count(r, "facts", "added"));
         TEST_ASSERT_EQUAL_INT(1, count(r, "facts", "known"));
         TEST_ASSERT_EQUAL_INT(1, json_object_array_length(list(r, "near_duplicates")));
         json_object_put(r);
      }
   }
   TEST_ASSERT_EQUAL_INT(1, facts_of(s_user));
   TEST_ASSERT_EQUAL_INT(1, facts_of(s_other));
}

/* An export from before whole texts holds a forgotten long fact cut to 511
 * bytes: the forget record it was cut from makes it forgotten too. */
static void test_old_cut_row_of_a_forgotten_fact_is_forgotten(void) {
   char long_text[1201];
   varied_text(long_text, sizeof(long_text) - 1);
   int64_t id = 0;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_fact_create(s_user, long_text, 0.8f, "explicit", NULL, &id));
   memory_forget_result_t fr;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_fact_forget(id, s_user, &fr));

   char cut[512];
   memcpy(cut, long_text, 511);
   cut[511] = '\0';
   char other[512];
   memcpy(other, cut, sizeof(other));
   other[100] = 'X'; /* 511 bytes, the start of no forgotten fact */
   char file[2048];
   snprintf(file, sizeof(file), "{\"facts\":[{\"fact_text\":\"%s\"},{\"fact_text\":\"%s\"}]}", cut,
            other);

   json_object *r = import(file, true);
   TEST_ASSERT_EQUAL_INT(1, count(r, "facts", "forgotten"));
   TEST_ASSERT_EQUAL_INT(1, count(r, "facts", "added")); /* the other one */
   json_object_put(r);
   TEST_ASSERT_EQUAL_INT(1, q("SELECT COUNT(*) FROM memory_forgotten WHERE user_id = ?1", s_user,
                              NULL));

   r = import_as(s_user, file, true, true, MEMORY_IMPORT_FORMAT_AUTO);
   TEST_ASSERT_EQUAL_INT(1, count(r, "facts", "added"));
   TEST_ASSERT_EQUAL_INT(1, count(r, "facts", "known"));
   json_object_put(r);
   TEST_ASSERT_EQUAL_INT(0, q("SELECT COUNT(*) FROM memory_forgotten WHERE user_id = ?1", s_user,
                              NULL));
   TEST_ASSERT_EQUAL_INT(2, facts_of(s_user));
}

int main(void) {
   UNITY_BEGIN();
   RUN_TEST(test_same_file_twice_adds_nothing);
   RUN_TEST(test_repeat_within_file_counted_known_in_preview);
   RUN_TEST(test_superseded_fact_is_kept_current);
   RUN_TEST(test_preference_with_another_value_keeps_current);
   RUN_TEST(test_forget_after_export_is_skipped_before_is_not);
   RUN_TEST(test_pasted_text_checks_every_forget);
   RUN_TEST(test_switch_brings_forgotten_back_and_drops_its_record);
   RUN_TEST(test_filter_hit_is_stored_as_outside_text);
   RUN_TEST(test_expired_fact_follows_the_expiry_setting);
   RUN_TEST(test_long_file_fact_is_kept_to_the_bound);
   RUN_TEST(test_v1_graph_is_counted_not_imported);
   RUN_TEST(test_file_from_newer_dawn_or_not_dawn_is_refused);
   RUN_TEST(test_paste_reads_every_line_and_lists_near_duplicates);
   RUN_TEST(test_imported_fact_is_found_as_a_created_one);
   RUN_TEST(test_failure_inside_a_chunk_does_not_stop_it);
   RUN_TEST(test_many_rows_keep_their_source);
   RUN_TEST(test_export_imports_back_as_nothing_new);
   RUN_TEST(test_export_with_expiry_on_leaves_passed_facts_out);
   RUN_TEST(test_old_export_cut_facts_and_glosses_are_known);
   RUN_TEST(test_v119_repairs_stale_hashes);
   RUN_TEST(test_text_export_is_a_file_past_the_paste_cap);
   RUN_TEST(test_text_export_is_matched_exactly);
   RUN_TEST(test_quiet_filter_check_gives_the_same_verdict);
   RUN_TEST(test_forgotten_long_fact_stays_forgotten);
   RUN_TEST(test_paste_near_twins_preview_as_they_commit);
   RUN_TEST(test_old_cut_row_of_a_forgotten_fact_is_forgotten);
   RUN_TEST(test_old_text_export_cut_on_a_space_is_known);
   RUN_TEST(test_delete_all_with_alias_records);
   RUN_TEST(test_paste_twice_adds_nothing_the_second_time);
   RUN_TEST(test_repeats_within_a_file_on_commit);
   RUN_TEST(test_row_caps);
   RUN_TEST(test_not_a_memory_file);
   RUN_TEST(test_byte_order_mark_is_skipped);
   RUN_TEST(test_text_preferences_are_preferences_and_listed);
   return UNITY_END();
}
