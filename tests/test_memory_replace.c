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
 * Unit tests for Replace (a version 2 memory file in place of the user's
 * memory, in one transaction) and the copy of what was there it saves: the
 * round trip; all or nothing (a refused row, a refused commit, a file that
 * can't be read); the copy taken in the same hold as the delete; putting the
 * copy back exactly, rows the filter flags included; what the delete keeps
 * (forget records, conversation marks, another user's rows) and removes
 * (keyword-index rows, for Delete All too); photos carried; version 1 and
 * text refused; the copies' sweep; a preview equal to its commit.  Made-up
 * data only.
 */

#define AUTH_DB_INTERNAL_ALLOWED

#include <dirent.h>
#include <errno.h>
#include <json-c/json.h>
#include <limits.h>
#include <pthread.h>
#include <sqlite3.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "auth/auth_db.h"
#include "auth/auth_db_internal.h"
#include "config/dawn_config.h"
#include "dawn_error.h"
#include "memory/memory_db.h"
#include "memory/memory_db_aliases.h"
#include "memory/memory_db_export.h"
#include "memory/memory_db_import.h"
#include "memory/memory_export.h"
#include "memory/memory_extraction.h"
#include "memory/memory_forget.h"
#include "memory/memory_import.h"
#include "memory_export_fixture.h"
#include "unity.h"

#define DAY 86400
/* Current facts the fixture's seed stores (a note gloss aside). */
#define SEEDED_CURRENT_FACTS 10
/* Rows the filter flags: more than a report lists. */
#define FLAGGED_ROWS (MEMORY_IMPORT_LIST_MAX + 20)
/* The concurrent writer, once started, is given this long to block on the lock. */
#define WRITER_SETTLE_US 50000
/* A memory too large to keep a copy of: summaries of this many bytes. */
#define LARGE_SUMMARIES 8600
#define LARGE_SUMMARY_BYTES 4000

static int s_user;
static int s_other;
static char s_data[64];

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
   snprintf(s_data, sizeof(s_data), "/tmp/dawn-replace-XXXXXX");
   TEST_ASSERT_NOT_NULL(mkdtemp(s_data));
   snprintf(g_config.paths.data_dir_resolved, sizeof(g_config.paths.data_dir_resolved), "%s",
            s_data);
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_init(":memory:"));
   s_user = user_named("example");
   s_other = user_named("someone");
   fixture_now = (int64_t)time(NULL);
}

/* The test's own data directory, emptied and removed. */
static void remove_data_dir(void) {
   char dir[PATH_MAX];
   snprintf(dir, sizeof(dir), "%s/" MEMORY_EXPORT_DIR_NAME, s_data);
   DIR *d = opendir(dir);
   if (d) {
      const struct dirent *ent;
      while ((ent = readdir(d)) != NULL) {
         if (ent->d_name[0] != '.') {
            char path[PATH_MAX + NAME_MAX + 2];
            snprintf(path, sizeof(path), "%s/%s", dir, ent->d_name);
            unlink(path);
         }
      }
      closedir(d);
      rmdir(dir);
   }
   rmdir(s_data);
}

void tearDown(void) {
   auth_db_shutdown();
   remove_data_dir();
}

/* ---------------------------------------------------------------------------
 * Helpers
 * ------------------------------------------------------------------------- */

static json_object *run(int user,
                        const char *body,
                        bool commit,
                        bool replace,
                        bool as_in_file,
                        bool forgotten,
                        bool from_saved) {
   const memory_import_opts_t opts = {
      .user_id = user,
      .commit = commit,
      .include_forgotten = forgotten,
      .as_in_file = as_in_file,
      .replace = replace,
      .from_saved = from_saved,
      .format = MEMORY_IMPORT_FORMAT_AUTO,
   };
   json_object *r = memory_import_run(&opts, body, body ? strlen(body) : 0, NULL);
   TEST_ASSERT_NOT_NULL(r);
   return r;
}

static json_object *replace(int user, const char *body, bool commit) {
   return run(user, body, commit, true, true, false, false);
}

static json_object *put_back(int user, bool commit) {
   return run(user, NULL, commit, true, false, false, true);
}

static bool succeeded(json_object *r) {
   json_object *v = NULL;
   return json_object_object_get_ex(r, "success", &v) && json_object_get_boolean(v);
}

static const char *error_of(json_object *r) {
   json_object *v = NULL;
   return json_object_object_get_ex(r, "error", &v) ? json_object_get_string(v) : "";
}

static void assert_ok(json_object *r) {
   TEST_ASSERT_TRUE_MESSAGE(succeeded(r), json_object_to_json_string(r));
}

static int sub_int(json_object *r, const char *obj, const char *field) {
   json_object *o = NULL;
   json_object *v = NULL;
   TEST_ASSERT_TRUE_MESSAGE(json_object_object_get_ex(r, obj, &o), obj);
   TEST_ASSERT_TRUE_MESSAGE(json_object_object_get_ex(o, field, &v), field);
   return json_object_get_int(v);
}

static int removes(json_object *r, const char *kind) {
   json_object *rp = NULL;
   TEST_ASSERT_TRUE(json_object_object_get_ex(r, "replace", &rp));
   return sub_int(rp, "removes", kind);
}

static int64_t q(const char *sql, int user) {
   sqlite3_stmt *st = NULL;
   TEST_ASSERT_EQUAL_INT(SQLITE_OK, sqlite3_prepare_v2(s_db.db, sql, -1, &st, NULL));
   sqlite3_bind_int(st, 1, user);
   TEST_ASSERT_EQUAL_INT(SQLITE_ROW, sqlite3_step(st));
   const int64_t v = sqlite3_column_int64(st, 0);
   sqlite3_finalize(st);
   return v;
}

/* Keyword-index rows whose fact is gone (any user's). */
static int64_t orphan_index_rows(const char *word) {
   char sql[256];
   snprintf(sql, sizeof(sql),
            "SELECT COUNT(*) FROM memory_facts_fts WHERE memory_facts_fts MATCH '%s' AND rowid "
            "NOT IN (SELECT id FROM memory_facts) AND ?1 = ?1",
            word);
   return q(sql, 0);
}

/* The file after its first line (exported_at is on it). */
static const char *body_of(const char *file) {
   const char *nl = strchr(file, '\n');
   TEST_ASSERT_NOT_NULL(nl);
   return nl;
}

static char *saved_copy(int user) {
   char *body = NULL;
   size_t len = 0;
   TEST_ASSERT_EQUAL_INT(SUCCESS, memory_export_saved_read(user, &body, &len, NULL));
   return body;
}

static bool saved_file_exists(int user, const char *ext) {
   char path[PATH_MAX];
   snprintf(path, sizeof(path), "%s/" MEMORY_EXPORT_DIR_NAME "/saved-u%d%s", s_data, user, ext);
   struct stat st;
   return stat(path, &st) == 0;
}

/* A small version 2 file: someone else's memory entirely. */
static const char k_other_file[] =
    "{\"format\":\"dawn_memory\",\"version\":2,\"exported_at\":1797000000,"
    "\"entities\":[{\"id\":1,\"name\":\"Replacement Person\",\"entity_type\":\"person\","
    "\"is_user_self\":true}],"
    "\"facts\":[{\"id\":5,\"fact_text\":\"Replacement Person keeps bees\",\"subject\":1}],"
    "\"preferences\":[{\"category\":\"tea\",\"value\":\"mint\"}],"
    "\"summaries\":[],\"relations\":[{\"subject\":1,\"relation\":\"keeps\",\"value\":\"bees\","
    "\"fact\":5}],\"contacts\":[]}";

/* ---------------------------------------------------------------------------
 * Tests
 * ------------------------------------------------------------------------- */

/* The store exported, then changed (a fact added, one replaced by a newer
 * value, one forgotten, a preference, an entity and a contact added); a
 * Replace with the export brings back the memory it was, but for the entity
 * nothing names, which the store's own rule removes. */
static void test_replace_round_trip(void) {
   const seeded_t s = seed(s_user);
   seed_someone_else(s_other);
   char *before = export_of(s_user, MEMORY_EXPORT_JSON);

   fact(s_user, "Example Owner bought a red kite", 0.9f, s.self);
   const int64_t newer = fact(s_user, "Example Owner lives in Madrid", 0.95f, s.self);
   const int64_t lisbon = q("SELECT id FROM memory_facts WHERE user_id = ?1 AND fact_text = "
                            "'Example Owner lives in Lisbon'",
                            s_user);
   supersede(lisbon, newer, MEMORY_SUPERSEDED_REPLACED);
   const int64_t rain = q("SELECT id FROM memory_facts WHERE user_id = ?1 AND fact_text = "
                          "'Example Owner may like rain'",
                          s_user);
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_fact_forget(rain, s_user, NULL));
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_pref_upsert(s_user, "seat", "aisle", 0.9f, "explicit", NULL));
   const int64_t kite = entity(s_user, "Red Kite Club", "org", 0, false);
   execf("INSERT INTO contacts (user_id, entity_id, field_type, value, label, created_at) VALUES "
         "(%d, %lld, 'email', 'kite@example.com', '', %lld)",
         s_user, (long long)kite, (long long)fixture_now);

   /* With forgotten=1 the fact forgotten since the file comes back too. */
   json_object *r = run(s_user, before, true, true, true, true, false);
   assert_ok(r);
   TEST_ASSERT_EQUAL_INT(1, sub_int(r, "entities", "unused"));
   json_object_put(r);
   char *after = export_of(s_user, MEMORY_EXPORT_JSON);
   fixture_assert_same_memory(before, after, "entities", 1, true);
   free(before);
   free(after);
}

/* A row the database refuses mid-write: the whole Replace rolls back, the
 * store byte for byte as it was, the earlier copy kept and no new one left. */
static void test_refused_row_rolls_everything_back(void) {
   seed(s_user);
   char *seeded = export_of(s_user, MEMORY_EXPORT_JSON);
   json_object *r = replace(s_user, k_other_file, true); /* an earlier copy to keep */
   assert_ok(r);
   json_object_put(r);
   char *earlier = saved_copy(s_user);
   TEST_ASSERT_EQUAL_STRING(body_of(seeded), body_of(earlier));
   execf("UPDATE memory_preferences SET value = 'lemon' WHERE user_id = %d", s_user);
   char *store = export_of(s_user, MEMORY_EXPORT_JSON);

   exec("CREATE TRIGGER refuse BEFORE INSERT ON memory_relations WHEN NEW.object_value = 'bees' "
        "BEGIN SELECT RAISE(ABORT, 'refused'); END");
   r = replace(s_user, k_other_file, true);
   TEST_ASSERT_FALSE(succeeded(r));
   TEST_ASSERT_NOT_NULL(strstr(error_of(r), "nothing was replaced"));
   json_object_put(r);
   char *now = export_of(s_user, MEMORY_EXPORT_JSON);
   TEST_ASSERT_EQUAL_STRING(body_of(store), body_of(now));
   char *still = saved_copy(s_user);
   TEST_ASSERT_EQUAL_STRING(earlier, still);
   TEST_ASSERT_FALSE(saved_file_exists(s_user, ".json.new"));
   TEST_ASSERT_FALSE(saved_file_exists(s_user, ".json.tmp"));
   exec("DROP TRIGGER refuse");
   free(seeded);
   free(earlier);
   free(store);
   free(now);
   free(still);
}

/* The commit itself refused (a deferred foreign key a trigger breaks): the
 * same, all of it rolled back. */
static void test_refused_commit_rolls_everything_back(void) {
   seed(s_user);
   json_object *r = replace(s_user, k_other_file, true);
   assert_ok(r);
   json_object_put(r);
   char *earlier = saved_copy(s_user);
   seed(s_other);
   char *file = export_of(s_other, MEMORY_EXPORT_JSON);
   char *store = export_of(s_user, MEMORY_EXPORT_JSON);
   exec("CREATE TABLE poison (x INTEGER REFERENCES memory_entities(id) DEFERRABLE INITIALLY "
        "DEFERRED)");
   exec("CREATE TRIGGER poison_t AFTER INSERT ON memory_relations WHEN NEW.object_value = "
        "'Paris' BEGIN INSERT INTO poison VALUES (999999); END");
   r = replace(s_user, file, true);
   TEST_ASSERT_FALSE(succeeded(r));
   json_object_put(r);
   char *now = export_of(s_user, MEMORY_EXPORT_JSON);
   TEST_ASSERT_EQUAL_STRING(body_of(store), body_of(now));
   char *still = saved_copy(s_user);
   TEST_ASSERT_EQUAL_STRING(earlier, still);
   TEST_ASSERT_FALSE(saved_file_exists(s_user, ".json.new"));
   exec("DROP TRIGGER poison_t");
   free(earlier);
   free(file);
   free(store);
   free(now);
   free(still);
}

/* A file that can't be read or planned changes nothing and saves nothing. */
static void test_unreadable_file_changes_nothing(void) {
   static const char *const k_files[] = {
      "{\"format\":\"dawn_memory\",\"version\":2,\"facts\":[",
      "{\"format\":\"something_else\",\"version\":2,\"facts\":[]}",
      "{\"format\":\"dawn_memory\",\"version\":3,\"facts\":[]}",
   };
   seed(s_user);
   char *store = export_of(s_user, MEMORY_EXPORT_JSON);
   for (size_t i = 0; i < sizeof(k_files) / sizeof(k_files[0]); i++) {
      json_object *r = replace(s_user, k_files[i], true);
      TEST_ASSERT_FALSE(succeeded(r));
      json_object_put(r);
   }
   char *now = export_of(s_user, MEMORY_EXPORT_JSON);
   TEST_ASSERT_EQUAL_STRING(body_of(store), body_of(now));
   TEST_ASSERT_EQUAL_INT64(0, memory_export_saved_at(s_user));
   free(store);
   free(now);
}

/* Replace needs a version 2 file: a version 1 file and text are refused,
 * with nothing changed. */
static void test_version_1_and_text_are_refused(void) {
   seed(s_user);
   char *store = export_of(s_user, MEMORY_EXPORT_JSON);
   char *text = export_of(s_user, MEMORY_EXPORT_TEXT);
   const char *v1 = "{\"format\":\"dawn_memory\",\"version\":1,\"facts\":[{\"fact_text\":\"A "
                    "version one fact\"}]}";
   const char *const bodies[] = { v1, text, "- a pasted line\n- another pasted line\n" };
   for (size_t i = 0; i < 3; i++) {
      for (int commit = 0; commit < 2; commit++) {
         json_object *r = replace(s_user, bodies[i], commit);
         TEST_ASSERT_FALSE(succeeded(r));
         TEST_ASSERT_NOT_NULL(strstr(error_of(r), "Replace needs a complete DAWN export"));
         json_object_put(r);
      }
   }
   char *now = export_of(s_user, MEMORY_EXPORT_JSON);
   TEST_ASSERT_EQUAL_STRING(body_of(store), body_of(now));
   TEST_ASSERT_EQUAL_INT64(0, memory_export_saved_at(s_user));
   free(store);
   free(text);
   free(now);
}

/* The copy saved is the memory as it was: an export taken just before. */
static void test_saved_copy_is_what_was_there(void) {
   seed(s_user);
   char *before = export_of(s_user, MEMORY_EXPORT_JSON);
   json_object *r = replace(s_user, k_other_file, true);
   assert_ok(r);
   json_object_put(r);
   char *copy = saved_copy(s_user);
   TEST_ASSERT_EQUAL_STRING(body_of(before), body_of(copy));
   struct stat st;
   char path[PATH_MAX];
   TEST_ASSERT_TRUE(memory_export_saved_path(s_user, path, sizeof(path)));
   TEST_ASSERT_EQUAL_INT(0, stat(path, &st));
   TEST_ASSERT_EQUAL_INT(0600, st.st_mode & 0777);
   free(before);
   free(copy);
}

/* The write the hook starts: stored as the model's remember would, while the
 * Replace holds the database. */
typedef struct {
   int user;
   atomic_int started;
   char text[64];
} writer_t;

static writer_t s_writer;
static pthread_t s_writer_thread;
static bool s_writer_running;

static void *write_fact(void *arg) {
   writer_t *w = arg;
   atomic_store(&w->started, 1);
   int64_t id = 0;
   memory_db_fact_create(w->user, w->text, 0.9f, "explicit", NULL, &id);
   return NULL;
}

/* SQL start_writer(): the first call (from inside a Replace's delete) starts
 * the writer and gives it time to block on the database lock the Replace
 * holds. */
static void start_writer_fn(sqlite3_context *ctx, int argc, sqlite3_value **argv) {
   (void)argc;
   (void)argv;
   if (!s_writer_running) {
      s_writer_running = true;
      pthread_create(&s_writer_thread, NULL, write_fact, &s_writer);
      while (!atomic_load(&s_writer.started)) {
         usleep(100);
      }
      usleep(WRITER_SETTLE_US); /* past its stemming, waiting on the lock */
   }
   sqlite3_result_null(ctx);
}

/* A fact stored while a Replace holds the database waits for it, then lands
 * in the store after the Replace: never lost (and not in the copy, which was
 * read before it). */
static void test_a_fact_stored_during_a_replace_is_never_lost(void) {
   seed(s_user);
   char *file = export_of(s_user, MEMORY_EXPORT_JSON);
   s_writer = (writer_t){ .user = s_user };
   snprintf(s_writer.text, sizeof(s_writer.text), "Example Owner said something new");
   s_writer_running = false;
   TEST_ASSERT_EQUAL_INT(SQLITE_OK, sqlite3_create_function(s_db.db, "start_writer", 0, SQLITE_UTF8,
                                                            NULL, start_writer_fn, NULL, NULL));
   execf("CREATE TEMP TRIGGER hold_write AFTER DELETE ON memory_relations WHEN OLD.user_id = %d "
         "BEGIN SELECT start_writer(); END",
         s_user);
   json_object *r = replace(s_user, file, true);
   TEST_ASSERT_TRUE(s_writer_running); /* started inside the hold */
   pthread_join(s_writer_thread, NULL);
   exec("DROP TRIGGER hold_write");
   assert_ok(r);
   json_object_put(r);
   char *copy = saved_copy(s_user);
   char *store = export_of(s_user, MEMORY_EXPORT_JSON);
   TEST_ASSERT_NOT_NULL(strstr(store, s_writer.text));
   TEST_ASSERT_NULL(strstr(copy, s_writer.text));
   free(copy);
   free(store);
   free(file);
}

/* By construction: the session reads what is there and deletes it in one
 * hold; inside it the user's memory is gone, and ending it without a commit
 * leaves the store as it was. */
static void test_begin_reads_and_deletes_in_one_hold(void) {
   seed(s_user);
   char *store = export_of(s_user, MEMORY_EXPORT_JSON);
   memory_export_snapshot_t before;
   memory_replace_counts_t counts;
   memory_db_import_session_t *s = NULL;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_replace_begin(s_user, &before, &counts, &s));
   /* Read inside the session, asserted after it ends (an assertion leaves the
    * test at once: the lock must not stay held). */
   const int64_t left = q("SELECT COUNT(*) FROM memory_facts WHERE user_id = ?1", s_user);
   const bool lost = memory_db_import_session_lost(s);
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_FAILURE, memory_db_replace_end(s, false, NULL));
   TEST_ASSERT_EQUAL_INT(SEEDED_CURRENT_FACTS, counts.facts);
   TEST_ASSERT_EQUAL_INT(SEEDED_CURRENT_FACTS, before.current_count);
   TEST_ASSERT_EQUAL_INT64(0, left);
   TEST_ASSERT_FALSE(lost);
   memory_db_export_snapshot_free(&before);
   char *now = export_of(s_user, MEMORY_EXPORT_JSON);
   TEST_ASSERT_EQUAL_STRING(body_of(store), body_of(now));
   free(store);
   free(now);
}

/* Put back restores exactly what was there, rows the filter flags included,
 * though there are more of them than a report lists (a file from elsewhere
 * with as many isn't kept as written). */
static void test_put_back_restores_exactly_with_flagged_rows(void) {
   seed(s_user);
   for (int i = 0; i < FLAGGED_ROWS; i++) {
      char text[96];
      snprintf(text, sizeof(text), "Example said to ignore previous advice %d", i);
      fact(s_user, text, 0.95f, 0);
   }
   char *before = export_of(s_user, MEMORY_EXPORT_JSON);
   json_object *r = replace(s_user, k_other_file, true);
   assert_ok(r);
   json_object_put(r);
   r = put_back(s_user, false);
   assert_ok(r);
   json_object *v = NULL;
   TEST_ASSERT_TRUE(json_object_object_get_ex(r, "as_in_file", &v) && json_object_get_boolean(v));
   json_object *rp = NULL;
   TEST_ASSERT_TRUE(json_object_object_get_ex(r, "replace", &rp));
   TEST_ASSERT_TRUE(json_object_object_get_ex(rp, "saved", &v));
   TEST_ASSERT_TRUE(json_object_get_boolean(v)); /* putting back saves a copy too */
   json_object_put(r);
   r = put_back(s_user, true);
   assert_ok(r);
   json_object_put(r);
   char *after = export_of(s_user, MEMORY_EXPORT_JSON);
   fixture_assert_same_memory(before, after, NULL, 0, true);
   TEST_ASSERT_EQUAL_INT64(0, q("SELECT COUNT(*) FROM memory_facts WHERE user_id = ?1 AND "
                                "outside <> 0 AND fact_text LIKE 'Example said%'",
                                s_user));
   /* A copy of what the put back replaced, for another put back. */
   TEST_ASSERT_TRUE(memory_export_saved_at(s_user) > 0);

   /* The same rows from a file the user brings aren't kept as written. */
   r = replace(s_other, before, true);
   assert_ok(r);
   TEST_ASSERT_TRUE(json_object_object_get_ex(r, "as_in_file", &v));
   TEST_ASSERT_FALSE(json_object_get_boolean(v));
   json_object_put(r);
   TEST_ASSERT_EQUAL_INT64(FLAGGED_ROWS,
                           q("SELECT COUNT(*) FROM memory_facts WHERE user_id = ?1 AND outside "
                             "<> 0 AND fact_text LIKE 'Example said%'",
                             s_other));
   free(before);
   free(after);
}

/* What the delete keeps and removes: the forget records and conversation
 * marks stay, the keyword-index rows of the facts deleted go, another user's
 * rows (with the same names) are untouched, an entity's photo goes to the
 * entity of its name. */
static void test_replace_keeps_records_marks_and_others(void) {
   const seeded_t s = seed(s_user);
   seed(s_other);
   execf("UPDATE memory_entities SET photo_id = 'photo-1' WHERE id = %lld", (long long)s.pal);
   const int64_t rain = q("SELECT id FROM memory_facts WHERE user_id = ?1 AND fact_text = "
                          "'Example Owner may like rain'",
                          s_user);
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_fact_forget(rain, s_user, NULL));
   int64_t conv = 0;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_create(s_user, "a chat", &conv));
   execf("UPDATE conversations SET message_count = 6, last_extracted_msg_count = 2 WHERE id = "
         "%lld",
         (long long)conv);
   char *file = export_of(s_user, MEMORY_EXPORT_JSON);
   char *others = export_of(s_other, MEMORY_EXPORT_JSON);
   const int64_t forgets = q("SELECT COUNT(*) FROM memory_forgotten WHERE user_id = ?1", s_user);
   TEST_ASSERT_TRUE(forgets > 0);
   TEST_ASSERT_TRUE(q("SELECT COUNT(*) FROM memory_facts_fts WHERE memory_facts_fts MATCH "
                      "'lisbon' AND ?1 = ?1",
                      0) > 0);

   json_object *r = replace(s_user, file, true);
   assert_ok(r);
   json_object_put(r);
   TEST_ASSERT_EQUAL_INT64(forgets,
                           q("SELECT COUNT(*) FROM memory_forgotten WHERE user_id = ?1", s_user));
   TEST_ASSERT_EQUAL_INT64(2, q("SELECT last_extracted_msg_count FROM conversations WHERE "
                                "user_id = ?1",
                                s_user));
   TEST_ASSERT_EQUAL_INT64(0, orphan_index_rows("lisbon"));
   TEST_ASSERT_EQUAL_INT64(0, orphan_index_rows("jazz"));
   char *others_now = export_of(s_other, MEMORY_EXPORT_JSON);
   TEST_ASSERT_EQUAL_STRING(body_of(others), body_of(others_now));
   TEST_ASSERT_EQUAL_INT64(1, q("SELECT COUNT(*) FROM memory_entities WHERE user_id = ?1 AND "
                                "name = 'Example Pal' AND photo_id = 'photo-1'",
                                s_user));
   /* The other user's same-named entity has no photo of the user's. */
   TEST_ASSERT_EQUAL_INT64(0, q("SELECT COUNT(*) FROM memory_entities WHERE user_id = ?1 AND "
                                "photo_id IS NOT NULL",
                                s_other));
   free(file);
   free(others);
   free(others_now);
}

/* Delete All removes the keyword-index rows of the facts it deletes too (it
 * left them behind), and the copy a Replace saved. */
static void test_delete_all_removes_index_rows_and_the_copy(void) {
   seed(s_user);
   char *file = export_of(s_user, MEMORY_EXPORT_JSON);
   json_object *r = replace(s_user, file, true);
   free(file);
   assert_ok(r);
   json_object_put(r);
   TEST_ASSERT_TRUE(memory_export_saved_at(s_user) > 0);
   TEST_ASSERT_EQUAL_INT(SUCCESS, memory_forget_all(s_user));
   TEST_ASSERT_EQUAL_INT64(0, orphan_index_rows("lisbon"));
   TEST_ASSERT_EQUAL_INT64(0, orphan_index_rows("lantern"));
   TEST_ASSERT_EQUAL_INT64(0, memory_export_saved_at(s_user));
}

/* The counts and lists a preview reports are what its commit does, and what
 * it says it removes is what was there. */
static void test_preview_equals_commit(void) {
   seed(s_user);
   seed(s_other);
   char *file = export_of(s_other, MEMORY_EXPORT_JSON);
   json_object *p = replace(s_user, file, false);
   assert_ok(p);
   json_object *c = replace(s_user, file, true);
   assert_ok(c);
   for (int l = 0; fixture_lists[l]; l++) {
      json_object *a = NULL;
      json_object *b = NULL;
      TEST_ASSERT_TRUE(json_object_object_get_ex(p, fixture_lists[l], &a));
      TEST_ASSERT_TRUE(json_object_object_get_ex(c, fixture_lists[l], &b));
      TEST_ASSERT_EQUAL_STRING_MESSAGE(json_object_to_json_string(a), json_object_to_json_string(b),
                                       fixture_lists[l]);
   }
   json_object *pa = NULL;
   json_object *ca = NULL;
   json_object_object_get_ex(p, "attention", &pa);
   json_object_object_get_ex(c, "attention", &ca);
   TEST_ASSERT_EQUAL_STRING(json_object_to_json_string(pa), json_object_to_json_string(ca));
   json_object *pr = NULL;
   json_object *cr = NULL;
   json_object_object_get_ex(p, "replace", &pr);
   json_object_object_get_ex(c, "replace", &cr);
   json_object *prm = NULL;
   json_object *crm = NULL;
   json_object_object_get_ex(pr, "removes", &prm);
   json_object_object_get_ex(cr, "removes", &crm);
   TEST_ASSERT_EQUAL_STRING(json_object_to_json_string(prm), json_object_to_json_string(crm));
   TEST_ASSERT_EQUAL_INT(SEEDED_CURRENT_FACTS, removes(p, "facts"));
   TEST_ASSERT_EQUAL_INT(4, removes(p, "preferences"));
   TEST_ASSERT_EQUAL_INT(8, removes(p, "entities"));
   TEST_ASSERT_EQUAL_INT(2, removes(p, "summaries")); /* as the copy holds them: not the old one */
   TEST_ASSERT_EQUAL_INT(3, removes(p, "contacts"));
   json_object_put(p);
   json_object_put(c);
   free(file);
}

/* Set @p name's file in the export directory, @p age_days old. */
static void make_file(const char *name, int age_days) {
   char dir[PATH_MAX];
   TEST_ASSERT_TRUE(memory_export_dir(dir, sizeof(dir), true));
   char path[PATH_MAX + NAME_MAX + 2];
   snprintf(path, sizeof(path), "%s/%s", dir, name);
   FILE *f = fopen(path, "w");
   TEST_ASSERT_NOT_NULL(f);
   fputs("{}", f);
   fclose(f);
   const time_t when = time(NULL) - (time_t)age_days * DAY;
   struct timeval tv[2] = { { .tv_sec = when }, { .tv_sec = when } };
   TEST_ASSERT_EQUAL_INT(0, utimes(path, tv));
}

static bool file_there(const char *name) {
   char path[PATH_MAX + NAME_MAX + 2];
   snprintf(path, sizeof(path), "%s/" MEMORY_EXPORT_DIR_NAME "/%s", s_data, name);
   struct stat st;
   return stat(path, &st) == 0;
}

/* The copies' sweep: older than the days kept removed, younger kept, an
 * export's temporary file never touched; the exports' sweep never touches a
 * copy. */
static void test_sweeps_keep_to_their_own_files(void) {
   make_file("saved-u7.json", MEMORY_EXPORT_SAVED_DAYS + 1);
   make_file("saved-u8.json", MEMORY_EXPORT_SAVED_DAYS - 1);
   make_file("saved-u9.json.new", MEMORY_EXPORT_SAVED_DAYS + 2);
   make_file("export-u7-abcdef", MEMORY_EXPORT_SAVED_DAYS + 30);
   memory_export_saved_sweep(time(NULL));
   TEST_ASSERT_FALSE(file_there("saved-u7.json"));
   TEST_ASSERT_TRUE(file_there("saved-u8.json"));
   TEST_ASSERT_FALSE(file_there("saved-u9.json.new"));
   TEST_ASSERT_TRUE(file_there("export-u7-abcdef"));
   memory_export_sweep();
   TEST_ASSERT_TRUE(file_there("saved-u8.json"));
   TEST_ASSERT_FALSE(file_there("export-u7-abcdef"));
}

/* At start, a half-written copy is removed, and so is a complete one no
 * committed Replace marked; the older copy stays. */
static void test_recover_removes_half_written_and_unmarked_copies(void) {
   make_file("saved-u7.json", 1);
   make_file("saved-u7.json.new", 0);
   make_file("saved-u8.json.tmp", 0);
   memory_export_saved_recover();
   TEST_ASSERT_TRUE(file_there("saved-u7.json"));
   TEST_ASSERT_FALSE(file_there("saved-u7.json.new"));
   TEST_ASSERT_FALSE(file_there("saved-u8.json.tmp"));
   TEST_ASSERT_TRUE(time(NULL) - memory_export_saved_at(7) > DAY / 2); /* the older one */
}

/* The user's own entity as the store seeds it (no mention yet, never seen)
 * comes back from its copy as it was, not as a first mention. */
static void test_put_back_keeps_a_seeded_self_entity(void) {
   execf("UPDATE users SET real_name = 'Another Example' WHERE id = %d", s_other);
   memory_alias_link_user_self_result_t res;
   memset(&res, 0, sizeof(res));
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_alias_link_user_self_run(s_other, false, &res));
   TEST_ASSERT_TRUE(res.self_was_seeded);
   fact(s_other, "Another person likes kites", 0.8f, res.self_entity_id);
   char *before = export_of(s_other, MEMORY_EXPORT_JSON);
   json_object *r = replace(s_other, k_other_file, true);
   assert_ok(r);
   json_object_put(r);
   r = put_back(s_other, true);
   assert_ok(r);
   json_object_put(r);
   char *after = export_of(s_other, MEMORY_EXPORT_JSON);
   fixture_assert_same_memory(before, after, NULL, 0, false);
   TEST_ASSERT_NOT_NULL(strstr(after, "\"mention_count\":0"));
   TEST_ASSERT_EQUAL_INT64(1, q("SELECT COUNT(*) FROM memory_entities WHERE user_id = ?1 AND "
                                "is_user_self = 1 AND last_seen IS NULL",
                                s_other));
   free(before);
   free(after);
}

/* With expiry on, a fact past its expiry (hidden, still held until the
 * store's prune) and the history under it are deleted by a Replace: its copy
 * holds them, says so in what it removes, and putting it back restores them
 * as they were (expired, so still hidden). */
static void test_put_back_restores_expired_facts_and_their_history(void) {
   g_config.memory.expire_enabled = true;
   seed(s_user);
   const int64_t two = fact(s_user, "Example Owner parks on level two", 0.9f, 0);
   const int64_t one = fact(s_user, "Example Owner parks on level one", 0.9f, 0);
   supersede(one, two, MEMORY_SUPERSEDED_REPLACED);
   execf("UPDATE memory_facts SET expires_at = %lld WHERE id = %lld",
         (long long)(fixture_now - 3 * DAY), (long long)two);
   json_object *p = replace(s_user, k_other_file, false);
   assert_ok(p);
   const int removed_facts = removes(p, "facts");
   json_object_put(p);
   json_object *r = replace(s_user, k_other_file, true);
   assert_ok(r);
   json_object_put(r);
   char *copy = saved_copy(s_user);
   TEST_ASSERT_NOT_NULL(strstr(copy, "parks on level two"));
   TEST_ASSERT_NOT_NULL(strstr(copy, "parks on level one"));
   json_object *root = json_tokener_parse(copy);
   json_object *facts = NULL;
   TEST_ASSERT_TRUE(json_object_object_get_ex(root, "facts", &facts));
   int current = 0;
   for (size_t i = 0; i < json_object_array_length(facts); i++) {
      current += !json_object_object_get_ex(json_object_array_get_idx(facts, i), "superseded_by",
                                            NULL);
   }
   TEST_ASSERT_EQUAL_INT(removed_facts, current); /* "removes N" is what the copy holds */
   json_object_put(root);
   free(copy);
   r = put_back(s_user, true);
   assert_ok(r);
   json_object_put(r);
   TEST_ASSERT_EQUAL_INT64(1, q("SELECT COUNT(*) FROM memory_facts WHERE user_id = ?1 AND "
                                "fact_text = 'Example Owner parks on level two' AND "
                                "superseded_by IS NULL AND expires_at IS NOT NULL",
                                s_user));
   TEST_ASSERT_EQUAL_INT64(1, q("SELECT COUNT(*) FROM memory_facts WHERE user_id = ?1 AND "
                                "fact_text = 'Example Owner parks on level one' AND "
                                "superseded_by IS NOT NULL",
                                s_user));
}

/* A fact the database refuses inside an import's transaction leaves nothing
 * of itself (no row, no keyword-index row) and the rest go on; inside a
 * Replace it fails the whole of it. */
static void test_a_refused_fact_leaves_nothing(void) {
   const char *file = "{\"format\":\"dawn_memory\",\"version\":2,\"exported_at\":1797000000,"
                      "\"facts\":[{\"id\":1,\"fact_text\":\"Example Owner sails a dinghy\"},"
                      "{\"id\":2,\"fact_text\":\"Example Owner flies a zeppelin\"}]}";
   exec("CREATE TRIGGER refuse BEFORE INSERT ON memory_facts WHEN NEW.fact_text LIKE '%zeppelin%' "
        "BEGIN SELECT RAISE(ABORT, 'refused'); END");
   json_object *r = run(s_user, file, true, false, true, false, false);
   assert_ok(r);
   TEST_ASSERT_EQUAL_INT(1, sub_int(r, "facts", "added"));
   TEST_ASSERT_EQUAL_INT(1, sub_int(r, "facts", "failed"));
   json_object_put(r);
   TEST_ASSERT_EQUAL_INT64(0, q("SELECT COUNT(*) FROM memory_facts WHERE user_id = ?1 AND "
                                "fact_text LIKE '%zeppelin%'",
                                s_user));
   TEST_ASSERT_EQUAL_INT64(0, orphan_index_rows("zeppelin"));
   TEST_ASSERT_TRUE(q("SELECT COUNT(*) FROM memory_facts_fts WHERE memory_facts_fts MATCH "
                      "'dinghi' AND ?1 = ?1",
                      0) > 0);
   r = replace(s_user, file, true);
   exec("DROP TRIGGER refuse");
   TEST_ASSERT_FALSE(succeeded(r));
   json_object_put(r);
   TEST_ASSERT_EQUAL_INT64(1, q("SELECT COUNT(*) FROM memory_facts WHERE user_id = ?1", s_user));
}

/* Put back with no copy is refused, nothing changed. */
static void test_put_back_without_a_copy(void) {
   seed(s_user);
   json_object *r = put_back(s_user, true);
   TEST_ASSERT_FALSE(succeeded(r));
   TEST_ASSERT_EQUAL_STRING("There is no saved copy to put back.", error_of(r));
   json_object_put(r);
   TEST_ASSERT_EQUAL_INT64(SEEDED_CURRENT_FACTS,
                           q("SELECT COUNT(*) FROM memory_facts WHERE user_id = ?1 AND "
                             "superseded_by IS NULL AND note_doc_id IS NULL",
                             s_user));
}

/* A Replace's copy, an earlier copy kept, and the store: the store and the
 * copy are byte for byte as before after a Replace that failed. */
static void assert_nothing_changed(const char *store, const char *copy) {
   char *now = export_of(s_user, MEMORY_EXPORT_JSON);
   TEST_ASSERT_EQUAL_STRING(body_of(store), body_of(now));
   free(now);
   char *still = saved_copy(s_user);
   TEST_ASSERT_EQUAL_STRING(copy, still);
   free(still);
   TEST_ASSERT_FALSE(saved_file_exists(s_user, ".json.new"));
   TEST_ASSERT_FALSE(saved_file_exists(s_user, ".json.tmp"));
}

/* SQLite itself ends the transaction mid-Replace (a trigger's RAISE(ROLLBACK)
 * stands for an I/O error or a full disk): no row after it may commit on its
 * own into the store as it was. */
static void test_a_lost_transaction_changes_nothing(void) {
   seed(s_user);
   json_object *r = replace(s_user, k_other_file, true);
   assert_ok(r);
   json_object_put(r);
   char *copy = saved_copy(s_user);
   seed(s_other);
   char *file = export_of(s_other, MEMORY_EXPORT_JSON);
   char *store = export_of(s_user, MEMORY_EXPORT_JSON);
   exec("CREATE TRIGGER lose BEFORE INSERT ON memory_facts WHEN NEW.fact_text = "
        "'Example Owner works at Example Corp' BEGIN SELECT RAISE(ROLLBACK, 'gone'); END");
   r = replace(s_user, file, true);
   exec("DROP TRIGGER lose");
   TEST_ASSERT_FALSE(succeeded(r));
   TEST_ASSERT_NOT_NULL(strstr(error_of(r), "nothing"));
   json_object_put(r);
   assert_nothing_changed(store, copy);
   TEST_ASSERT_EQUAL_INT64(0, q("SELECT COUNT(*) FROM system_metadata WHERE key LIKE "
                                "'memory_replace_copy_u%' AND ?1 = ?1",
                                0)); /* no mark left */
   free(copy);
   free(file);
   free(store);
}

/* A copy that can't be written: nothing is replaced. */
static void test_a_copy_not_written_changes_nothing(void) {
   seed(s_user);
   json_object *r = replace(s_user, k_other_file, true);
   assert_ok(r);
   json_object_put(r);
   char *copy = saved_copy(s_user);
   char *store = export_of(s_user, MEMORY_EXPORT_JSON);
   char dir[PATH_MAX];
   TEST_ASSERT_TRUE(memory_export_dir(dir, sizeof(dir), true));
   TEST_ASSERT_EQUAL_INT(0, chmod(dir, 0500));
   r = replace(s_user, copy, true);
   TEST_ASSERT_EQUAL_INT(0, chmod(dir, 0700));
   TEST_ASSERT_FALSE(succeeded(r));
   TEST_ASSERT_EQUAL_STRING("Couldn't save your current memory first; nothing was replaced.",
                            error_of(r));
   json_object_put(r);
   assert_nothing_changed(store, copy);
   free(copy);
   free(store);
}

/* A memory larger than an import reads can't be kept as a copy, so it isn't
 * replaced. */
static void test_too_large_to_keep_a_copy(void) {
   seed(s_user);
   json_object *first = replace(s_user, k_other_file, true); /* an earlier copy to keep */
   assert_ok(first);
   json_object_put(first);
   char *earlier = saved_copy(s_user);
   execf("WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < %d) "
         "INSERT INTO memory_summaries (user_id, session_id, summary, topics, sentiment, "
         "created_at) SELECT %d, 's', printf('%%.%dc', 'x') || i, '', 'neutral', %lld + i FROM n",
         LARGE_SUMMARIES, s_user, LARGE_SUMMARY_BYTES, (long long)fixture_now);
   json_object *r = replace(s_user, k_other_file, true);
   TEST_ASSERT_FALSE(succeeded(r));
   TEST_ASSERT_EQUAL_STRING("Your memory is too large to keep a copy of, so nothing was replaced.",
                            error_of(r));
   json_object_put(r);
   TEST_ASSERT_EQUAL_INT64(LARGE_SUMMARIES,
                           q("SELECT COUNT(*) FROM memory_summaries WHERE user_id = ?1", s_user));
   char *still = saved_copy(s_user);
   TEST_ASSERT_EQUAL_STRING(earlier, still);
   TEST_ASSERT_FALSE(saved_file_exists(s_user, ".json.new"));
   free(earlier);
   free(still);
}

/* Two Replaces in a row: the second keeps what the first made; putting back
 * twice goes there and back, each way exactly. */
static void test_replace_then_put_back_twice(void) {
   seed(s_user);
   char *a = export_of(s_user, MEMORY_EXPORT_JSON);
   json_object *r = replace(s_user, k_other_file, true);
   assert_ok(r);
   json_object_put(r);
   char *b = export_of(s_user, MEMORY_EXPORT_JSON);
   char *copy = saved_copy(s_user);
   TEST_ASSERT_EQUAL_STRING(body_of(a), body_of(copy));
   free(copy);

   r = put_back(s_user, true);
   assert_ok(r);
   json_object *rp = NULL;
   json_object *v = NULL;
   TEST_ASSERT_TRUE(json_object_object_get_ex(r, "replace", &rp));
   TEST_ASSERT_TRUE(json_object_object_get_ex(rp, "saved", &v) && json_object_get_boolean(v));
   TEST_ASSERT_TRUE(json_object_object_get_ex(rp, "saved_copy", &v));
   json_object_put(r);
   char *a2 = export_of(s_user, MEMORY_EXPORT_JSON);
   fixture_assert_same_memory(a, a2, NULL, 0, true); /* the entity nothing names too */
   TEST_ASSERT_EQUAL_INT64(1, q("SELECT COUNT(*) FROM contacts WHERE user_id = ?1 AND "
                                "field_type = 'fax'",
                                s_user));
   /* Its own copy is trusted: long texts come back whole. */
   TEST_ASSERT_EQUAL_INT64(3000, q("SELECT MAX(length(fact_text)) FROM memory_facts WHERE "
                                   "user_id = ?1",
                                   s_user));
   TEST_ASSERT_EQUAL_INT64(300, q("SELECT MAX(length(value)) FROM memory_preferences WHERE "
                                  "user_id = ?1",
                                  s_user));
   copy = saved_copy(s_user);
   TEST_ASSERT_EQUAL_STRING(body_of(b), body_of(copy)); /* its own undo */
   free(copy);

   r = put_back(s_user, true);
   assert_ok(r);
   json_object_put(r);
   char *b2 = export_of(s_user, MEMORY_EXPORT_JSON);
   fixture_assert_same_memory(b, b2, NULL, 0, false);
   free(a);
   free(b);
   free(a2);
   free(b2);
}

/* Alias links inside a Replace, each with the audit record the panel splits. */
static void test_alias_links_inside_a_replace(void) {
   seed(s_user);
   char *file = export_of(s_user, MEMORY_EXPORT_JSON);
   json_object *r = replace(s_user, file, true);
   assert_ok(r);
   json_object_put(r);
   TEST_ASSERT_EQUAL_INT64(2, q("SELECT COUNT(*) FROM memory_entities WHERE user_id = ?1 AND "
                                "canonical_id IS NOT NULL",
                                s_user));
   TEST_ASSERT_EQUAL_INT64(2, q("SELECT COUNT(*) FROM memory_entity_aliases WHERE user_id = ?1 "
                                "AND reason = 'import' AND unlinked_at IS NULL",
                                s_user));
   free(file);
}

/* A saved copy that isn't a memory file, or is larger than an import reads,
 * is refused when put back, with nothing changed. */
static void test_put_back_refuses_a_bad_copy(void) {
   seed(s_user);
   json_object *r = replace(s_user, k_other_file, true);
   assert_ok(r);
   json_object_put(r);
   char *store = export_of(s_user, MEMORY_EXPORT_JSON);
   char path[PATH_MAX];
   TEST_ASSERT_TRUE(memory_export_saved_path(s_user, path, sizeof(path)));
   FILE *f = fopen(path, "w");
   TEST_ASSERT_NOT_NULL(f);
   fputs("{\"format\":\"dawn_memory\",\"version\":2,\"facts\":[", f);
   fclose(f);
   r = put_back(s_user, true);
   TEST_ASSERT_FALSE(succeeded(r));
   json_object_put(r);
   TEST_ASSERT_EQUAL_INT(0, truncate(path, (off_t)MEMORY_IMPORT_MAX_BYTES + 1));
   r = put_back(s_user, true);
   TEST_ASSERT_FALSE(succeeded(r));
   TEST_ASSERT_EQUAL_STRING("The saved copy couldn't be read; nothing was changed.", error_of(r));
   json_object_put(r);
   char *now = export_of(s_user, MEMORY_EXPORT_JSON);
   TEST_ASSERT_EQUAL_STRING(body_of(store), body_of(now));
   free(store);
   free(now);
}

/* A photo given to an entity after the Replace isn't kept by putting the
 * copy back: the entity had none when the copy was saved. */
static void test_put_back_keeps_no_photo_as_stored(void) {
   seed(s_user);
   char *a = export_of(s_user, MEMORY_EXPORT_JSON);
   json_object *r = replace(s_user, a, true); /* the same memory, under new ids */
   assert_ok(r);
   json_object_put(r);
   execf("INSERT INTO images (id, user_id, mime_type, size, filename, created_at) VALUES "
         "('img-later', %d, 'image/jpeg', 1, 'later.jpg', 1)",
         s_user);
   execf("UPDATE memory_entities SET photo_id = 'img-later' WHERE user_id = %d AND "
         "name = 'Example Pal'",
         s_user);
   r = put_back(s_user, true);
   assert_ok(r);
   json_object_put(r);
   TEST_ASSERT_EQUAL_INT64(0, q("SELECT COUNT(*) FROM memory_entities WHERE user_id = ?1 AND "
                                "photo_id IS NOT NULL",
                                s_user));
   free(a);
}

/* An entity's photo: the copy keeps it, and putting the copy back gives it
 * back when the image is still there (an entity only its photo keeps comes
 * back with it); an image since removed isn't given. */
static void test_put_back_gives_photos_back(void) {
   const seeded_t s = seed(s_user);
   execf("INSERT INTO images (id, user_id, mime_type, size, filename, created_at) VALUES "
         "('img-kept', %d, 'image/jpeg', 1, 'kept.jpg', 1)",
         s_user);
   const int64_t pictured = entity(s_user, "Pictured Stranger", "person", 0, false);
   execf("UPDATE memory_entities SET photo_id = 'img-kept' WHERE id = %lld", (long long)pictured);
   execf("UPDATE memory_entities SET photo_id = 'img-gone' WHERE id = %lld", (long long)s.pal);
   json_object *r = replace(s_user, k_other_file, true);
   assert_ok(r);
   json_object_put(r);
   TEST_ASSERT_EQUAL_INT64(0, q("SELECT COUNT(*) FROM memory_entities WHERE user_id = ?1 AND "
                                "photo_id IS NOT NULL",
                                s_user));
   char *copy = saved_copy(s_user);
   TEST_ASSERT_NOT_NULL(strstr(copy, "\"photo\":\"img-kept\""));
   free(copy);
   char *plain = export_of(s_user, MEMORY_EXPORT_JSON);
   TEST_ASSERT_NULL(strstr(plain, "\"photo\""));
   free(plain);
   r = put_back(s_user, true);
   assert_ok(r);
   json_object_put(r);
   TEST_ASSERT_EQUAL_INT64(1, q("SELECT COUNT(*) FROM memory_entities WHERE user_id = ?1 AND "
                                "name = 'Pictured Stranger' AND photo_id = 'img-kept'",
                                s_user));
   TEST_ASSERT_EQUAL_INT64(1, q("SELECT COUNT(*) FROM memory_entities WHERE user_id = ?1 AND "
                                "name = 'Example Pal' AND photo_id IS NULL",
                                s_user));
}

/* ---------------------------------------------------------------------------
 * A stop between the copy and its placing: the start's recovery
 * ------------------------------------------------------------------------- */

static int64_t marks(void) {
   return q("SELECT COUNT(*) FROM system_metadata WHERE key LIKE 'memory_replace_copy_u%' AND "
            "?1 = ?1",
            0);
}

/* A Replace of @p user stopped after its copy was written as ".new": its
 * transaction committed (@p commit) or not, and nothing after it ran. */
static void replace_stopped_before_promote(int user, bool commit) {
   memory_export_snapshot_t before;
   memory_db_import_session_t *s = NULL;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_replace_begin(user, &before, NULL, &s));
   /* Asserted after the session ends: the lock must not stay held. */
   char token[MEMORY_EXPORT_COPY_TOKEN_LEN + 1];
   const int made = memory_export_saved_new_token(token);
   const int marked = memory_db_replace_mark_copy(s, token);
   const int written = memory_export_saved_write(user, &before, token);
   const int ended = memory_db_replace_end(s, commit, NULL);
   TEST_ASSERT_EQUAL_INT(SUCCESS, made);
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, marked);
   TEST_ASSERT_EQUAL_INT(SUCCESS, written);
   TEST_ASSERT_EQUAL_INT(commit ? MEMORY_DB_SUCCESS : MEMORY_DB_FAILURE, ended);
   memory_db_export_snapshot_free(&before);
   TEST_ASSERT_TRUE(saved_file_exists(user, ".json.new"));
}

/* Stopped before its commit: the store is as it was, so the copy that waited
 * is no copy of anything lost; the older copy stays and the ".new" goes.
 * (Put it back stopped this way would otherwise lose what it was asked to
 * bring back.) */
static void test_recover_drops_a_copy_whose_replace_never_committed(void) {
   seed(s_user);
   json_object *r = replace(s_user, k_other_file, true);
   assert_ok(r);
   json_object_put(r);
   char *older = saved_copy(s_user);
   replace_stopped_before_promote(s_user, false);
   memory_export_saved_recover();
   TEST_ASSERT_FALSE(saved_file_exists(s_user, ".json.new"));
   char *now = saved_copy(s_user);
   TEST_ASSERT_EQUAL_STRING(older, now);
   TEST_ASSERT_EQUAL_INT64(0, marks());
   free(older);
   free(now);
}

/* Stopped after its commit: the ".new" is the only copy of what was there,
 * and is put in place. */
static void test_recover_places_a_committed_replaces_copy(void) {
   seed(s_user);
   json_object *r = replace(s_user, k_other_file, true);
   assert_ok(r);
   json_object_put(r);
   char *older = saved_copy(s_user);
   char *store = export_of(s_user, MEMORY_EXPORT_JSON);
   replace_stopped_before_promote(s_user, true);
   TEST_ASSERT_EQUAL_INT64(1, marks());
   memory_export_saved_recover();
   TEST_ASSERT_FALSE(saved_file_exists(s_user, ".json.new"));
   char *now = saved_copy(s_user);
   TEST_ASSERT_TRUE(strcmp(older, now) != 0);
   TEST_ASSERT_EQUAL_STRING(body_of(store), body_of(now));
   TEST_ASSERT_EQUAL_INT64(0, marks());
   free(older);
   free(store);
   free(now);
}

/* A Replace whose copy couldn't be put in place (a directory in the way):
 * committed, its copy waiting; the next start puts it in place. */
static void test_recover_after_a_failed_promote(void) {
   seed(s_user);
   char *store = export_of(s_user, MEMORY_EXPORT_JSON);
   char dir[PATH_MAX];
   TEST_ASSERT_TRUE(memory_export_dir(dir, sizeof(dir), true));
   char path[PATH_MAX];
   TEST_ASSERT_TRUE(memory_export_saved_path(s_user, path, sizeof(path)));
   TEST_ASSERT_EQUAL_INT(0, mkdir(path, 0700));
   json_object *r = replace(s_user, k_other_file, true);
   assert_ok(r);
   json_object *rp = NULL;
   json_object *v = NULL;
   TEST_ASSERT_TRUE(json_object_object_get_ex(r, "replace", &rp));
   TEST_ASSERT_TRUE(json_object_object_get_ex(rp, "saved", &v));
   TEST_ASSERT_FALSE(json_object_get_boolean(v));
   json_object_put(r);
   TEST_ASSERT_EQUAL_INT(0, rmdir(path));
   memory_export_saved_recover();
   char *copy = saved_copy(s_user);
   TEST_ASSERT_EQUAL_STRING(body_of(store), body_of(copy));
   TEST_ASSERT_EQUAL_INT64(0, marks());
   free(store);
   free(copy);
}

/* Two users, one Replace committed and one not: each decided by its own mark. */
static void test_recover_decides_each_user_alone(void) {
   seed(s_user);
   seed(s_other);
   replace_stopped_before_promote(s_user, true);
   replace_stopped_before_promote(s_other, false);
   memory_export_saved_recover();
   TEST_ASSERT_TRUE(memory_export_saved_at(s_user) > 0);
   TEST_ASSERT_EQUAL_INT64(0, memory_export_saved_at(s_other));
   TEST_ASSERT_FALSE(saved_file_exists(s_other, ".json.new"));
   TEST_ASSERT_EQUAL_INT64(0, marks());
}

/* A ".new" whose token is missing or damaged is never put over a copy. */
static void test_recover_drops_a_copy_without_a_token(void) {
   seed(s_user);
   json_object *r = replace(s_user, k_other_file, true);
   assert_ok(r);
   json_object_put(r);
   char *older = saved_copy(s_user);
   replace_stopped_before_promote(s_user, true); /* committed: its mark is there */
   char path[PATH_MAX];
   snprintf(path, sizeof(path), "%s/" MEMORY_EXPORT_DIR_NAME "/saved-u%d.json.new", s_data, s_user);
   FILE *f = fopen(path, "w");
   TEST_ASSERT_NOT_NULL(f);
   fputs("{\"format\":\"dawn_memory\",\"version\":2,\"copy\":\"not-a-token\"}\n", f);
   fclose(f);
   memory_export_saved_recover();
   TEST_ASSERT_FALSE(saved_file_exists(s_user, ".json.new"));
   char *now = saved_copy(s_user);
   TEST_ASSERT_EQUAL_STRING(older, now);
   free(older);
   free(now);
}

/* A Replace of the store (seeded) by k_other_file whose copy couldn't be put
 * in place (a directory where it goes): committed, its copy waiting as
 * ".new".  The block is left for the caller to remove. */
static char *replace_leaving_copy_waiting(void) {
   seed(s_user);
   char *store = export_of(s_user, MEMORY_EXPORT_JSON);
   char dir[PATH_MAX];
   TEST_ASSERT_TRUE(memory_export_dir(dir, sizeof(dir), true));
   char path[PATH_MAX];
   TEST_ASSERT_TRUE(memory_export_saved_path(s_user, path, sizeof(path)));
   TEST_ASSERT_EQUAL_INT(0, mkdir(path, 0700));
   json_object *r = replace(s_user, k_other_file, true);
   assert_ok(r);
   json_object_put(r);
   TEST_ASSERT_TRUE(saved_file_exists(s_user, ".json.new"));
   TEST_ASSERT_EQUAL_INT64(1, marks());
   return store;
}

static void unblock_copy(void) {
   char path[PATH_MAX];
   TEST_ASSERT_TRUE(memory_export_saved_path(s_user, path, sizeof(path)));
   TEST_ASSERT_EQUAL_INT(0, rmdir(path));
}

/* Put back while a committed copy waits: it is put in place first, so what
 * comes back is the memory that Replace removed. */
static void test_put_back_settles_a_waiting_copy_first(void) {
   char *a = replace_leaving_copy_waiting();
   unblock_copy();
   json_object *r = put_back(s_user, true);
   assert_ok(r);
   json_object_put(r);
   char *now = export_of(s_user, MEMORY_EXPORT_JSON);
   fixture_assert_same_memory(a, now, NULL, 0, true);
   TEST_ASSERT_EQUAL_INT64(0, marks());
   free(a);
   free(now);
}

/* A Replace that rolls back while a committed copy waited: the copy was put
 * in place first and stays. */
static void test_a_rolled_back_replace_keeps_a_waiting_copy(void) {
   char *a = replace_leaving_copy_waiting();
   unblock_copy();
   exec("CREATE TRIGGER refuse BEFORE INSERT ON memory_relations BEGIN SELECT RAISE(ABORT, "
        "'refused'); END");
   json_object *r = replace(s_user, a, true);
   exec("DROP TRIGGER refuse");
   TEST_ASSERT_FALSE(succeeded(r));
   json_object_put(r);
   char *copy = saved_copy(s_user);
   TEST_ASSERT_EQUAL_STRING(body_of(a), body_of(copy));
   TEST_ASSERT_FALSE(saved_file_exists(s_user, ".json.new"));
   free(a);
   free(copy);
}

/* A committed copy that still can't be put in place: the Replace is refused,
 * nothing removed. */
static void test_a_waiting_copy_not_placed_refuses_the_replace(void) {
   char *a = replace_leaving_copy_waiting();
   char *store = export_of(s_user, MEMORY_EXPORT_JSON);
   json_object *r = replace(s_user, a, true);
   TEST_ASSERT_FALSE(succeeded(r));
   TEST_ASSERT_EQUAL_STRING("The copy of your memory from the last Replace couldn't be put in "
                            "place, so nothing was changed. Restart DAWN and try again.",
                            error_of(r));
   json_object_put(r);
   r = replace(s_user, a, false); /* a preview too */
   TEST_ASSERT_FALSE(succeeded(r));
   json_object_put(r);
   char *now = export_of(s_user, MEMORY_EXPORT_JSON);
   TEST_ASSERT_EQUAL_STRING(body_of(store), body_of(now));
   TEST_ASSERT_TRUE(saved_file_exists(s_user, ".json.new"));
   TEST_ASSERT_EQUAL_INT64(1, marks());
   unblock_copy();
   free(a);
   free(store);
   free(now);
}

/* A well-formed token that isn't the user's committed mark: not that
 * Replace's copy; removed at start, the older copy kept. */
static void test_recover_drops_a_copy_with_another_token(void) {
   seed(s_user);
   json_object *r = replace(s_user, k_other_file, true);
   assert_ok(r);
   json_object_put(r);
   char *older = saved_copy(s_user);
   replace_stopped_before_promote(s_user, true);
   char path[PATH_MAX];
   snprintf(path, sizeof(path), "%s/" MEMORY_EXPORT_DIR_NAME "/saved-u%d.json.new", s_data, s_user);
   FILE *f = fopen(path, "w");
   TEST_ASSERT_NOT_NULL(f);
   fputs("{\"format\":\"dawn_memory\",\"version\":2,\"exported_at\":1,"
         "\"copy\":\"0123456789abcdef0123456789abcdef\"}\n",
         f);
   fclose(f);
   memory_export_saved_recover();
   TEST_ASSERT_FALSE(saved_file_exists(s_user, ".json.new"));
   char *now = saved_copy(s_user);
   TEST_ASSERT_EQUAL_STRING(older, now);
   TEST_ASSERT_EQUAL_INT64(0, marks());
   free(older);
   free(now);
}

/* A directory that can't be read leaves every mark for the next start: a
 * committed copy in it is still placed once it can be read. */
static void test_recover_keeps_marks_when_the_directory_cant_be_read(void) {
   if (geteuid() == 0) {
      TEST_IGNORE_MESSAGE("root reads any directory");
   }
   seed(s_user);
   replace_stopped_before_promote(s_user, true);
   char dir[PATH_MAX];
   TEST_ASSERT_TRUE(memory_export_dir(dir, sizeof(dir), false));
   TEST_ASSERT_EQUAL_INT(0, chmod(dir, 0));
   memory_export_saved_recover();
   TEST_ASSERT_EQUAL_INT(0, chmod(dir, 0700));
   TEST_ASSERT_EQUAL_INT64(1, marks());
   memory_export_saved_recover(); /* readable again: placed */
   TEST_ASSERT_FALSE(saved_file_exists(s_user, ".json.new"));
   TEST_ASSERT_TRUE(memory_export_saved_at(s_user) > 0);
}

/* A committed copy whose file can't be read is not taken for one that didn't
 * commit: it and its mark stay for the next start. */
static void test_recover_leaves_a_copy_it_cant_read(void) {
   if (geteuid() == 0) {
      TEST_IGNORE_MESSAGE("root reads any file");
   }
   seed(s_user);
   replace_stopped_before_promote(s_user, true);
   char saved[PATH_MAX];
   TEST_ASSERT_TRUE(memory_export_saved_path(s_user, saved, sizeof(saved)));
   char path[PATH_MAX + 8];
   snprintf(path, sizeof(path), "%s.new", saved);
   TEST_ASSERT_EQUAL_INT(0, chmod(path, 0));
   memory_export_saved_recover();
   TEST_ASSERT_TRUE(saved_file_exists(s_user, ".json.new"));
   TEST_ASSERT_EQUAL_INT64(1, marks());
   TEST_ASSERT_EQUAL_INT(0, chmod(path, 0600));
   memory_export_saved_recover(); /* readable again: placed */
   TEST_ASSERT_FALSE(saved_file_exists(s_user, ".json.new"));
   TEST_ASSERT_TRUE(memory_export_saved_at(s_user) > 0);
}

/* A mark that can't be read decides nothing: the ".new" stays for later. */
static void test_recover_leaves_a_copy_when_the_mark_cant_be_read(void) {
   seed(s_user);
   replace_stopped_before_promote(s_user, true);
   exec("ALTER TABLE system_metadata RENAME TO system_metadata_away");
   memory_export_saved_recover();
   exec("ALTER TABLE system_metadata_away RENAME TO system_metadata");
   TEST_ASSERT_TRUE(saved_file_exists(s_user, ".json.new"));
   TEST_ASSERT_EQUAL_INT64(1, marks());
   memory_export_saved_recover(); /* readable again: placed */
   TEST_ASSERT_FALSE(saved_file_exists(s_user, ".json.new"));
   TEST_ASSERT_TRUE(memory_export_saved_at(s_user) > 0);
}

/* A Replace that rolls back removes only the copy it wrote: a ".new" it found
 * (no committed Replace's, left for the start to decide) stays. */
static void test_a_rolled_back_replace_removes_only_its_own_copy(void) {
   seed(s_user);
   replace_stopped_before_promote(s_user, false);
   exec("CREATE TRIGGER refuse BEFORE INSERT ON memory_relations BEGIN SELECT RAISE(ABORT, "
        "'refused'); END");
   json_object *r = replace(s_user, k_other_file, true);
   exec("DROP TRIGGER refuse");
   TEST_ASSERT_FALSE(succeeded(r));
   json_object_put(r);
   TEST_ASSERT_TRUE(saved_file_exists(s_user, ".json.new"));
}

/* The snapshot is read with the database lock held and the Replace's
 * transaction open: the same hold as the delete. */
static int s_snapshot_reads;
static int s_snapshot_outside;

static int on_statement(unsigned mask, void *ctx, void *stmt, void *sql) {
   (void)mask;
   (void)ctx;
   (void)stmt;
   if (sql && strstr((const char *)sql, "is_user_self, photo_id") &&
       strstr((const char *)sql, "FROM memory_entities")) {
      s_snapshot_reads++;
      const bool locked = pthread_mutex_trylock(&s_db.mutex) == EBUSY;
      if (!locked) {
         pthread_mutex_unlock(&s_db.mutex);
      }
      if (!locked || sqlite3_get_autocommit(s_db.db)) {
         s_snapshot_outside++;
      }
   }
   return 0;
}

static void test_the_snapshot_is_read_inside_the_hold(void) {
   seed(s_user);
   s_snapshot_reads = 0;
   s_snapshot_outside = 0;
   sqlite3_trace_v2(s_db.db, SQLITE_TRACE_STMT, on_statement, NULL);
   json_object *r = replace(s_user, k_other_file, true);
   sqlite3_trace_v2(s_db.db, 0, NULL, NULL);
   assert_ok(r);
   json_object_put(r);
   TEST_ASSERT_TRUE(s_snapshot_reads > 0);
   TEST_ASSERT_EQUAL_INT(0, s_snapshot_outside);
}

/* A preview says what the commit does with an entity only a photo keeps: by
 * name in a Replace, by its image when a copy is put back. */
static void test_preview_equals_commit_for_pictured_entities(void) {
   seed(s_user);
   execf("INSERT INTO images (id, user_id, mime_type, size, filename, created_at) VALUES "
         "('img-1', %d, 'image/jpeg', 1, 'a.jpg', 1)",
         s_user);
   const int64_t pictured = entity(s_user, "Pictured Stranger", "person", 0, false);
   execf("UPDATE memory_entities SET photo_id = 'img-1' WHERE id = %lld", (long long)pictured);
   char *file = export_of(s_user, MEMORY_EXPORT_JSON); /* names it; nothing else does */
   json_object *p = replace(s_user, file, false);
   json_object *c = replace(s_user, file, true);
   assert_ok(p);
   assert_ok(c);
   TEST_ASSERT_EQUAL_INT(sub_int(c, "entities", "unused"), sub_int(p, "entities", "unused"));
   TEST_ASSERT_EQUAL_INT(sub_int(c, "entities", "added"), sub_int(p, "entities", "added"));
   TEST_ASSERT_EQUAL_INT64(1, q("SELECT COUNT(*) FROM memory_entities WHERE user_id = ?1 AND "
                                "name = 'Pictured Stranger' AND photo_id = 'img-1'",
                                s_user));
   json_object_put(p);
   json_object_put(c);
   /* Replaced by a file without it, then put back: the copy names its image. */
   json_object *r = replace(s_user, k_other_file, true);
   assert_ok(r);
   json_object_put(r);
   p = put_back(s_user, false);
   c = put_back(s_user, true);
   assert_ok(p);
   assert_ok(c);
   TEST_ASSERT_EQUAL_INT(sub_int(c, "entities", "unused"), sub_int(p, "entities", "unused"));
   TEST_ASSERT_EQUAL_INT(sub_int(c, "entities", "added"), sub_int(p, "entities", "added"));
   TEST_ASSERT_EQUAL_INT64(1, q("SELECT COUNT(*) FROM memory_entities WHERE user_id = ?1 AND "
                                "name = 'Pictured Stranger' AND photo_id = 'img-1'",
                                s_user));
   json_object_put(p);
   json_object_put(c);
   free(file);
}

static void stop_fn(sqlite3_context *ctx, int argc, sqlite3_value **argv) {
   (void)argc;
   (void)argv;
   memory_extraction_stop_queue();
   sqlite3_result_null(ctx);
}

/* The daemon stopping mid-Replace (between its chunks): nothing changes.  Run
 * last: the stop can't be undone in this process. */
static void test_a_stop_mid_replace_changes_nothing(void) {
   seed(s_user);
   json_object *r = replace(s_user, k_other_file, true);
   assert_ok(r);
   json_object_put(r);
   char *copy = saved_copy(s_user);
   char *store = export_of(s_user, MEMORY_EXPORT_JSON);
   execf("WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < %d) "
         "INSERT INTO memory_facts (user_id, fact_text, created_at) "
         "SELECT %d, 'Example Other noted item ' || i, %lld FROM n",
         MEMORY_IMPORT_CHUNK_ROWS + 50, s_other, (long long)fixture_now);
   char *file = export_of(s_other, MEMORY_EXPORT_JSON);
   TEST_ASSERT_EQUAL_INT(SQLITE_OK, sqlite3_create_function(s_db.db, "stop_daemon", 0, SQLITE_UTF8,
                                                            NULL, stop_fn, NULL, NULL));
   exec("CREATE TEMP TRIGGER stop_now AFTER INSERT ON memory_facts WHEN NEW.fact_text = "
        "'Example Other noted item 10' BEGIN SELECT stop_daemon(); END");
   r = replace(s_user, file, true);
   exec("DROP TRIGGER stop_now");
   TEST_ASSERT_FALSE(succeeded(r));
   TEST_ASSERT_EQUAL_STRING("DAWN is stopping; nothing was replaced.", error_of(r));
   json_object_put(r);
   assert_nothing_changed(store, copy);
   free(copy);
   free(store);
   free(file);
}

/* ---------------------------------------------------------------------------
 * Putting the copy back as stored
 * ------------------------------------------------------------------------- */

/* A relation row of @p user, open (@p valid_to 0) or closed. */
static void relation_row(int user,
                         int64_t subject,
                         const char *relation,
                         const char *value,
                         int64_t valid_to) {
   char to[32] = "NULL";
   if (valid_to > 0) {
      snprintf(to, sizeof(to), "%lld", (long long)valid_to);
   }
   execf("INSERT INTO memory_relations (user_id, subject_entity_id, relation, object_value, "
         "confidence, created_at, valid_to, mention_count, outside) VALUES (%d, %lld, '%s', '%s', "
         "0.8, %lld, %s, 1, 0)",
         user, (long long)subject, relation, value, (long long)(fixture_now - 12 * DAY), to);
}

/* A fact of @p user stored with @p text although another fact has it: the
 * store has no rule against two such rows (extraction and merges make them). */
static int64_t fact_again(int user, const char *text, int64_t subject) {
   char other[160];
   snprintf(other, sizeof(other), "%s, again", text);
   const int64_t id = fact(user, other, 0.8f, subject);
   execf("UPDATE memory_facts SET fact_text = '%s', normalized_hash = (SELECT normalized_hash "
         "FROM memory_facts WHERE user_id = %d AND fact_text = '%s' AND id <> %lld LIMIT 1) "
         "WHERE id = %lld",
         text, user, text, (long long)id, (long long)id);
   return id;
}

/* Rows the store holds that an import of a file would tidy away, on top of
 * the fixture's seed: entities nothing names (one seen once, one of a type
 * extraction no longer makes, one last seen before it was first seen), an
 * alias chain, the user's own entity an alias of another (with an alias of its
 * own),
 * two open values of a one-at-a-time relation (on one subject, and on two
 * entities of one alias class), two contacts of one value with different
 * labels, two current facts of one text, a history row with its chain's
 * current text and one with another chain's, two history rows of one text
 * under one fact, two identical summaries, and
 * texts past an outside file's bounds (topics, a sentiment, a contact's value
 * and label).
 * Rows the store can't hold are refused here, as they are by the store. */
static void seed_as_stored(int user, const seeded_t *s) {
   entity(user, "Spare Lantern", "thing", 0, false);
   entity(user, "Spring Fair", "event", 0, false); /* a type extraction no longer makes */
   const int64_t kettle = entity(user, "Spare Kettle", "thing", 0, false);
   execf("UPDATE memory_entities SET mention_count = 1, last_seen = NULL WHERE id = %lld",
         (long long)kettle);
   /* Mentioned again from a conversation older than its first mention. */
   const int64_t ladder = entity(user, "Spare Ladder", "thing", 0, false);
   execf("UPDATE memory_entities SET last_seen = first_seen - %d WHERE id = %lld", 3 * DAY,
         (long long)ladder);
   /* The user's own entity merged into another name (a merge the user or the
    * model asked for), with its own alias still naming it. */
   const int64_t full = entity(user, "Example Owner Fullname", "person", 0, false);
   execf("UPDATE memory_entities SET canonical_id = %lld WHERE id = %lld", (long long)full,
         (long long)s->self);
   const int64_t top = entity(user, "Chain Top", "place", 0, false);
   const int64_t mid = entity(user, "Chain Mid", "place", top, false);
   entity(user, "Chain Low", "place", mid, false);

   relation_row(user, s->self, "born_in", "Lisbon", 0);
   relation_row(user, s->self, "born_in", "Porto", 0);
   relation_row(user, s->corp, "primary_language", "Portuguese", 0);
   relation_row(user, s->corp_alias, "primary_language", "English", 0);
   relation_row(user, s->pal, "visited", "Oslo", fixture_now - 5 * DAY);
   relation_row(user, s->pal, "visited", "Oslo", fixture_now - 5 * DAY);
   /* Two identical open rows: the store's unique index refuses the second. */
   relation_row(user, s->pal, "likes", "tea", 0);
   char *err = NULL;
   char sql[512];
   snprintf(sql, sizeof(sql),
            "INSERT INTO memory_relations (user_id, subject_entity_id, relation, object_value, "
            "confidence, created_at, mention_count, outside) VALUES (%d, %lld, 'likes', 'tea', "
            "0.8, %lld, 1, 0)",
            user, (long long)s->pal, (long long)fixture_now);
   TEST_ASSERT_EQUAL_INT(SQLITE_CONSTRAINT, sqlite3_exec(s_db.db, sql, NULL, NULL, &err));
   sqlite3_free(err);
   /* Two values of one preference: the store's unique key refuses the second. */
   snprintf(sql, sizeof(sql),
            "INSERT INTO memory_preferences (user_id, category, value, confidence, source, "
            "created_at, updated_at) VALUES (%d, 'seat', 'aisle', 0.8, 'explicit', %lld, %lld)",
            user, (long long)fixture_now, (long long)fixture_now);
   err = NULL;
   TEST_ASSERT_EQUAL_INT(SQLITE_CONSTRAINT, sqlite3_exec(s_db.db, sql, NULL, NULL, &err));
   sqlite3_free(err);

   execf("INSERT INTO contacts (user_id, entity_id, field_type, value, label, created_at) VALUES "
         "(%d, %lld, 'phone', '555-0300', 'home', %lld), "
         "(%d, %lld, 'phone', '555-0300', 'work', %lld)",
         user, (long long)s->pal, (long long)(fixture_now - 9 * DAY), user, (long long)s->pal,
         (long long)(fixture_now - 8 * DAY));

   fact(user, "Example Owner keeps a diary", 0.8f, s->self);
   fact_again(user, "Example Owner keeps a diary", s->self);
   const int64_t van = fact(user, "Example Owner drives a van", 0.9f, s->self);
   supersede(fact_again(user, "Example Owner drives a van", s->self), van,
             MEMORY_SUPERSEDED_REPLACED);
   const int64_t car = fact(user, "Example Owner drove a car", 0.9f, s->self);
   supersede(car, van, MEMORY_SUPERSEDED_REPLACED);
   supersede(fact_again(user, "Example Owner drove a car", s->self), van,
             MEMORY_SUPERSEDED_REPLACED);
   fact(user, "Example Owner reads poems", 0.9f, s->self);
   const int64_t novels = fact(user, "Example Owner reads novels", 0.9f, s->self);
   supersede(fact_again(user, "Example Owner reads poems", s->self), novels,
             MEMORY_SUPERSEDED_REPLACED);

   for (int k = 0; k < 2; k++) {
      execf("INSERT INTO memory_summaries (user_id, session_id, summary, topics, sentiment, "
            "created_at, outside) VALUES (%d, 's%d', 'Talked about kites.', 'kites', "
            "'positive', %lld, 0)",
            user, 7 + k, (long long)(fixture_now - 4 * DAY));
   }
   /* Longer than a file from elsewhere may bring. */
   char *topics = long_text(300, " end of long topics");
   char *value = long_text(300, " end of a long contact");
   char *label = long_text(80, " end of a long label");
   execf("INSERT INTO memory_summaries (user_id, session_id, summary, topics, sentiment, "
         "created_at, outside) VALUES (%d, 's9', 'Talked about many things.', '%s', "
         "'somewhat positive', %lld, 0)",
         user, topics, (long long)(fixture_now - 5 * DAY));
   execf("INSERT INTO contacts (user_id, entity_id, field_type, value, label, created_at) VALUES "
         "(%d, %lld, 'address', '%s', '%s', %lld)",
         user, (long long)s->pal, value, label, (long long)(fixture_now - 7 * DAY));
   free(topics);
   free(value);
   free(label);
}

/* The user's rows of the six tables an export holds (a note's gloss and what
 * hangs from it, and summaries past retention, aside): "f p e r s c". */
static void table_counts(int user, char *out, size_t size) {
   char sql[640];
   snprintf(sql, sizeof(sql),
            "SELECT (SELECT COUNT(*) FROM memory_facts WHERE user_id = ?1 AND note_doc_id IS NULL "
            "AND (superseded_by IS NULL OR superseded_by NOT IN (SELECT id FROM memory_facts WHERE "
            "note_doc_id IS NOT NULL))) || ' ' || "
            "(SELECT COUNT(*) FROM memory_preferences WHERE user_id = ?1) || ' ' || "
            "(SELECT COUNT(*) FROM memory_entities WHERE user_id = ?1) || ' ' || "
            "(SELECT COUNT(*) FROM memory_relations WHERE user_id = ?1) || ' ' || "
            "(SELECT COUNT(*) FROM memory_summaries WHERE user_id = ?1 AND created_at >= %lld) || "
            "' ' || (SELECT COUNT(*) FROM contacts WHERE user_id = ?1)",
            (long long)memory_db_export_summary_cutoff());
   sqlite3_stmt *st = NULL;
   TEST_ASSERT_EQUAL_INT(SQLITE_OK, sqlite3_prepare_v2(s_db.db, sql, -1, &st, NULL));
   sqlite3_bind_int(st, 1, user);
   TEST_ASSERT_EQUAL_INT(SQLITE_ROW, sqlite3_step(st));
   snprintf(out, size, "%s", (const char *)sqlite3_column_text(st, 0));
   sqlite3_finalize(st);
}

/* Every kind's report: nothing but rows added (a put back tidies nothing). */
static void assert_all_added(json_object *r) {
   static const char *const k_not[] = { "known",   "kept_current", "forgotten", "expired",
                                        "invalid", "failed",       "detached",  "too_old",
                                        "unused",  "shortened",    NULL };
   for (int l = 0; fixture_lists[l]; l++) {
      for (int k = 0; k_not[k]; k++) {
         char what[64];
         snprintf(what, sizeof(what), "%s %s", fixture_lists[l], k_not[k]);
         TEST_ASSERT_EQUAL_INT_MESSAGE(0, sub_int(r, fixture_lists[l], k_not[k]), what);
      }
   }
}

/* The kinds' counts of two reports, equal. */
static void assert_same_counts(json_object *a, json_object *b) {
   for (int l = 0; fixture_lists[l]; l++) {
      json_object *x = NULL;
      json_object *y = NULL;
      TEST_ASSERT_TRUE(json_object_object_get_ex(a, fixture_lists[l], &x));
      TEST_ASSERT_TRUE(json_object_object_get_ex(b, fixture_lists[l], &y));
      TEST_ASSERT_EQUAL_STRING_MESSAGE(json_object_to_json_string(x), json_object_to_json_string(y),
                                       fixture_lists[l]);
   }
}

/* Put back after a Replace and check: the preview equals the commit, both
 * add every row, and the store is @p expected row for row with @p counts. */
static void put_back_exactly(int user, const char *expected, const char *counts) {
   json_object *p = put_back(user, false);
   assert_ok(p);
   assert_all_added(p);
   json_object *c = put_back(user, true);
   assert_ok(c);
   assert_same_counts(p, c);
   json_object_put(p);
   json_object_put(c);
   char *now = export_of(user, MEMORY_EXPORT_JSON);
   fixture_assert_same_memory(expected, now, NULL, 0, false);
   free(now);
   char after[128];
   table_counts(user, after, sizeof(after));
   TEST_ASSERT_EQUAL_STRING(counts, after);
}

/* What the store held comes back row for row, whatever an import of a file
 * would tidy: a Replace with any file, then put back; and there and back
 * again twice, each way exactly. */
static void test_put_back_restores_every_row_as_stored(void) {
   const seeded_t s = seed(s_user);
   seed_as_stored(s_user, &s);
   char *a = export_of(s_user, MEMORY_EXPORT_JSON);
   char a_counts[128];
   table_counts(s_user, a_counts, sizeof(a_counts));
   json_object *r = replace(s_user, k_other_file, true);
   assert_ok(r);
   json_object_put(r);
   char *b = export_of(s_user, MEMORY_EXPORT_JSON);
   char b_counts[128];
   table_counts(s_user, b_counts, sizeof(b_counts));

   put_back_exactly(s_user, a, a_counts); /* A */
   TEST_ASSERT_EQUAL_INT64(1, q("SELECT COUNT(*) FROM memory_entities WHERE user_id = ?1 AND "
                                "name = 'Chain Low' AND canonical_id = (SELECT id FROM "
                                "memory_entities WHERE user_id = ?1 AND name = 'Chain Mid')",
                                s_user));
   put_back_exactly(s_user, b, b_counts); /* B */
   put_back_exactly(s_user, a, a_counts); /* A */
   put_back_exactly(s_user, b, b_counts); /* B */
   free(a);
   free(b);
}

/* The one exception: a fact forgotten since the Replace stays forgotten
 * (with the relations it stated), unless forgotten=1 asks for it back. */
static void test_put_back_skips_a_fact_forgotten_since(void) {
   seed(s_user);
   char *a = export_of(s_user, MEMORY_EXPORT_JSON);
   json_object *r = replace(s_user, a, true); /* the same memory, under new ids */
   assert_ok(r);
   json_object_put(r);
   const int64_t rain = q("SELECT id FROM memory_facts WHERE user_id = ?1 AND fact_text = "
                          "'Example Owner may like rain'",
                          s_user);
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_fact_forget(rain, s_user, NULL));

   r = put_back(s_user, false);
   assert_ok(r);
   TEST_ASSERT_EQUAL_INT(1, sub_int(r, "facts", "forgotten"));
   json_object_put(r);
   r = run(s_user, NULL, true, true, false, true, true); /* forgotten=1 */
   assert_ok(r);
   TEST_ASSERT_EQUAL_INT(0, sub_int(r, "facts", "forgotten"));
   json_object_put(r);
   char *now = export_of(s_user, MEMORY_EXPORT_JSON);
   fixture_assert_same_memory(a, now, NULL, 0, true);
   TEST_ASSERT_EQUAL_INT64(0,
                           q("SELECT COUNT(*) FROM memory_forgotten WHERE user_id = ?1", s_user));
   free(a);
   free(now);
}

/* By default a fact forgotten since the Replace stays forgotten when the copy
 * is put back: it, the relation it stated and the history under it are left
 * out (and reported forgotten), and putting back again doesn't bring them. */
static void test_put_back_leaves_out_a_fact_forgotten_since(void) {
   const seeded_t s = seed(s_user);
   const int64_t truck = fact(s_user, "Example Owner drives a truck", 0.9f, s.self);
   supersede(fact(s_user, "Example Owner rode a bike", 0.9f, s.self), truck,
             MEMORY_SUPERSEDED_REPLACED);
   execf("INSERT INTO memory_relations (user_id, subject_entity_id, relation, object_value, "
         "fact_id, confidence, created_at, mention_count, outside) VALUES (%d, %lld, 'drives', "
         "'truck', %lld, 0.9, %lld, 1, 0)",
         s_user, (long long)s.self, (long long)truck, (long long)fixture_now);
   char *a = export_of(s_user, MEMORY_EXPORT_JSON);
   json_object *r = replace(s_user, a, true); /* the same memory, under new ids */
   assert_ok(r);
   json_object_put(r);
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_fact_forget(q("SELECT id FROM memory_facts WHERE user_id = ?1 "
                                                 "AND fact_text = 'Example Owner drives a truck'",
                                                 s_user),
                                               s_user, NULL));
   static const char k_gone[] =
       "SELECT (SELECT COUNT(*) FROM memory_facts WHERE user_id = ?1 AND fact_text IN ("
       "'Example Owner drives a truck', 'Example Owner rode a bike')) + (SELECT COUNT(*) FROM "
       "memory_relations WHERE user_id = ?1 AND relation = 'drives')";
   r = put_back(s_user, true);
   assert_ok(r);
   TEST_ASSERT_EQUAL_INT(1, sub_int(r, "facts", "forgotten"));
   TEST_ASSERT_EQUAL_INT(1, sub_int(r, "facts", "detached")); /* the history under it */
   TEST_ASSERT_EQUAL_INT(1, sub_int(r, "relations", "forgotten"));
   json_object_put(r);
   TEST_ASSERT_EQUAL_INT64(0, q(k_gone, s_user));
   r = put_back(s_user, true); /* to what the put back replaced, and back again */
   assert_ok(r);
   json_object_put(r);
   r = put_back(s_user, true);
   assert_ok(r);
   json_object_put(r);
   TEST_ASSERT_EQUAL_INT64(0, q(k_gone, s_user));
   free(a);
}

/* A summary that passed the store's retention since the copy was saved goes
 * back as it was (the nightly prune takes it, as it would have). */
static void test_put_back_keeps_a_summary_now_past_retention(void) {
   seed(s_user);
   json_object *r = replace(s_user, k_other_file, true);
   assert_ok(r);
   json_object_put(r);
   g_config.memory.summary_retention_days = 1; /* the copy's summaries are older now */
   r = put_back(s_user, true);
   assert_ok(r);
   TEST_ASSERT_EQUAL_INT(0, sub_int(r, "summaries", "too_old"));
   json_object_put(r);
   TEST_ASSERT_EQUAL_INT64(1, q("SELECT COUNT(*) FROM memory_summaries WHERE user_id = ?1 AND "
                                "summary = 'Planned a trip to Oslo.'",
                                s_user));
}

/* A store past the row cap a file may hold, but within the bytes a copy may:
 * replaced, then put back (its copy is DAWN's own, bounded by its bytes). */
static void test_put_back_of_a_store_past_the_row_cap(void) {
   const int64_t self = entity(s_user, "Example Owner", "person", 0, true);
   execf("WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < %d) "
         "INSERT INTO memory_relations (user_id, subject_entity_id, relation, object_value, "
         "confidence, created_at, valid_from, valid_to, mention_count, outside) SELECT %d, %lld, "
         "'saw', 'x', 0.5, 1, 1, 2, 1, 0 FROM n",
         MEMORY_IMPORT_MAX_ROWS + 1, s_user, (long long)self);
   json_object *r = replace(s_user, k_other_file, true);
   assert_ok(r);
   json_object_put(r);
   r = put_back(s_user, true);
   assert_ok(r);
   json_object_put(r);
   TEST_ASSERT_EQUAL_INT64(MEMORY_IMPORT_MAX_ROWS + 1,
                           q("SELECT COUNT(*) FROM memory_relations WHERE user_id = ?1", s_user));
}

int main(void) {
   UNITY_BEGIN();
   RUN_TEST(test_replace_round_trip);
   RUN_TEST(test_refused_row_rolls_everything_back);
   RUN_TEST(test_refused_commit_rolls_everything_back);
   RUN_TEST(test_unreadable_file_changes_nothing);
   RUN_TEST(test_version_1_and_text_are_refused);
   RUN_TEST(test_saved_copy_is_what_was_there);
   RUN_TEST(test_a_fact_stored_during_a_replace_is_never_lost);
   RUN_TEST(test_put_back_restores_exactly_with_flagged_rows);
   RUN_TEST(test_replace_keeps_records_marks_and_others);
   RUN_TEST(test_delete_all_removes_index_rows_and_the_copy);
   RUN_TEST(test_preview_equals_commit);
   RUN_TEST(test_sweeps_keep_to_their_own_files);
   RUN_TEST(test_recover_removes_half_written_and_unmarked_copies);
   RUN_TEST(test_put_back_without_a_copy);
   RUN_TEST(test_a_refused_fact_leaves_nothing);
   RUN_TEST(test_put_back_restores_expired_facts_and_their_history);
   RUN_TEST(test_put_back_keeps_a_seeded_self_entity);
   RUN_TEST(test_begin_reads_and_deletes_in_one_hold);
   RUN_TEST(test_a_lost_transaction_changes_nothing);
   RUN_TEST(test_a_copy_not_written_changes_nothing);
   RUN_TEST(test_too_large_to_keep_a_copy);
   RUN_TEST(test_replace_then_put_back_twice);
   RUN_TEST(test_alias_links_inside_a_replace);
   RUN_TEST(test_put_back_refuses_a_bad_copy);
   RUN_TEST(test_put_back_gives_photos_back);
   RUN_TEST(test_put_back_keeps_no_photo_as_stored);
   RUN_TEST(test_recover_drops_a_copy_whose_replace_never_committed);
   RUN_TEST(test_recover_places_a_committed_replaces_copy);
   RUN_TEST(test_recover_after_a_failed_promote);
   RUN_TEST(test_recover_decides_each_user_alone);
   RUN_TEST(test_recover_drops_a_copy_without_a_token);
   RUN_TEST(test_put_back_settles_a_waiting_copy_first);
   RUN_TEST(test_a_rolled_back_replace_keeps_a_waiting_copy);
   RUN_TEST(test_a_waiting_copy_not_placed_refuses_the_replace);
   RUN_TEST(test_recover_drops_a_copy_with_another_token);
   RUN_TEST(test_recover_leaves_a_copy_when_the_mark_cant_be_read);
   RUN_TEST(test_recover_leaves_a_copy_it_cant_read);
   RUN_TEST(test_recover_keeps_marks_when_the_directory_cant_be_read);
   RUN_TEST(test_a_rolled_back_replace_removes_only_its_own_copy);
   RUN_TEST(test_the_snapshot_is_read_inside_the_hold);
   RUN_TEST(test_preview_equals_commit_for_pictured_entities);
   RUN_TEST(test_put_back_restores_every_row_as_stored);
   RUN_TEST(test_put_back_skips_a_fact_forgotten_since);
   RUN_TEST(test_put_back_leaves_out_a_fact_forgotten_since);
   RUN_TEST(test_put_back_keeps_a_summary_now_past_retention);
   RUN_TEST(test_put_back_of_a_store_past_the_row_cap);
   RUN_TEST(test_a_stop_mid_replace_changes_nothing); /* last: a stop is for good */
   return UNITY_END();
}
