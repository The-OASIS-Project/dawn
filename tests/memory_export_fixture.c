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
 * The memory export and Replace tests' shared store: a user's memory with
 * every kind of row (seed), written by hand where the store's own writers
 * would hide what is tested, and the comparison of two version 2 files by
 * content (each row a line, its references as what they name, ids left out).
 * Made-up data only.  The tests set fixture_now in setUp.
 */

#define AUTH_DB_INTERNAL_ALLOWED

#include "memory_export_fixture.h"

#include <json-c/json.h>
#include <sqlite3.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "auth/auth_db_internal.h"
#include "config/dawn_config.h"
#include "dawn_error.h"
#include "memory/memory_db.h"
#include "unity.h"

/* A day (seconds). */
#define DAY 86400

int64_t fixture_now;

void exec(const char *sql) {
   char *err = NULL;
   TEST_ASSERT_EQUAL_INT_MESSAGE(SQLITE_OK, sqlite3_exec(s_db.db, sql, NULL, NULL, &err), err);
}

void execf(const char *fmt, ...) {
   char sql[1024];
   va_list ap;
   va_start(ap, fmt);
   vsnprintf(sql, sizeof(sql), fmt, ap);
   va_end(ap);
   exec(sql);
}

int64_t last_id(void) {
   return sqlite3_last_insert_rowid(s_db.db);
}

/* An entity of @p user: its canonical name as extraction stores it (lower
 * case), written here by hand so the test checks the import's own key. */
int64_t entity(int user, const char *name, const char *type, int64_t alias_of, bool self) {
   char canonical[MEMORY_ENTITY_NAME_MAX]; /* the store's key is cut there */
   size_t i = 0;
   for (; name[i] && i < sizeof(canonical) - 1; i++) {
      canonical[i] = (char)(name[i] >= 'A' && name[i] <= 'Z' ? name[i] + 32 : name[i]);
   }
   canonical[i] = '\0';
   char alias[32] = "NULL";
   if (alias_of > 0) {
      snprintf(alias, sizeof(alias), "%lld", (long long)alias_of);
   }
   execf("INSERT INTO memory_entities (user_id, name, entity_type, canonical_name, first_seen, "
         "last_seen, mention_count, canonical_id, is_user_self) VALUES (%d, '%s', '%s', '%s', "
         "%lld, %lld, %d, %s, %d)",
         user, name, type, canonical, (long long)(fixture_now - 90 * DAY),
         (long long)(fixture_now - DAY), (int)(strlen(name) % 7) + 2, alias, self ? 1 : 0);
   return last_id();
}

/* A fact of @p user, with its hash and keyword row (as the store makes it). */
int64_t fact(int user, const char *text, float confidence, int64_t subject) {
   int64_t id = 0;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_fact_create(user, text, confidence, "explicit", NULL, &id));
   char subj[32] = "NULL";
   if (subject > 0) {
      snprintf(subj, sizeof(subj), "%lld", (long long)subject);
   }
   execf("UPDATE memory_facts SET created_at = %lld, subject_entity_id = %s WHERE id = %lld",
         (long long)(fixture_now - 60 * DAY + id), subj, (long long)id);
   return id;
}

/* Fact @p old replaced (or merged, @p kind 0) by @p keeper. */
void supersede(int64_t old, int64_t keeper, int kind) {
   execf("UPDATE memory_facts SET superseded_by = %lld, superseded_kind = %d, superseded_at = %lld "
         "WHERE id = %lld",
         (long long)keeper, kind, (long long)(fixture_now - 10 * DAY + old), (long long)old);
}

/* A text of @p len bytes, of words, ending "@p tag". */
char *long_text(size_t len, const char *tag) {
   char *t = malloc(len + 1);
   TEST_ASSERT_NOT_NULL(t);
   static const char *const words[] = { "river ", "stone ", "lantern ", "harbor ", "meadow " };
   size_t at = 0;
   for (int w = 0; at < len; w++) {
      const char *word = words[w % 5];
      for (size_t k = 0; word[k] && at < len; k++) {
         t[at++] = word[k];
      }
   }
   t[len] = '\0';
   memcpy(t + len - strlen(tag), tag, strlen(tag));
   return t;
}

/* @p user's store with every kind of row: history chains of depth 2, a value
 * that changed back, a merge link, a fact over 511 bytes, an expiring and a
 * tainted fact, an alias of the user's own entity and of another, contacts on
 * an alias, identical closed relations, a literal object, a dangling fact
 * reference, an entity nothing names, a summary over 4,096 bytes, text to
 * escape (a quote, a backslash, a newline, a tab, multi-byte characters) in a
 * fact, a preference, an entity name and a contact label, confidences 0 and a
 * third, and rows the export leaves out (a note gloss, history under it,
 * another user's rows). */
seeded_t seed(int user) {
   seeded_t s;
   s.self = entity(user, "Example Owner", "person", 0, true);
   s.corp = entity(user, "Example Corp", "org", 0, false);
   s.corp_alias = entity(user, "ExampleCo", "org", s.corp, false);
   s.self_alias = entity(user, "Owner Nick", "person", s.self, false);
   s.pal = entity(user, "Example Pal", "person", 0, false);
   s.unnamed = entity(user, "Quiet Lighthouse", "place", 0, false);
   s.odd = entity(user, "Odd " ODD " Place", "place", 0, false);

   /* Lisbon now; Rome before it; Porto before that. */
   const int64_t lisbon = fact(user, "Example Owner lives in Lisbon", 0.95f, s.self);
   const int64_t rome = fact(user, "Example Owner lives in Rome", 0.9f, s.self);
   const int64_t porto = fact(user, "Example Owner lives in Porto", 0.85f, s.self);
   supersede(rome, lisbon, MEMORY_SUPERSEDED_REPLACED);
   supersede(porto, rome, MEMORY_SUPERSEDED_REPLACED);
   /* Jazz, then rock, then jazz again. */
   const int64_t jazz = fact(user, "Example Pal likes jazz", 0.7f, s.pal);
   const int64_t rock = fact(user, "Example Pal likes rock", 0.7f, s.pal);
   /* As the nightly decay leaves a confidence: a double product, not a float. */
   execf("UPDATE memory_facts SET confidence = %.17g WHERE id = %lld", (double)0.7f * (double)0.95f,
         (long long)rock);
   const int64_t jazz_before = fact(user, "Example Pal likes jazz", 0.6f, s.pal);
   supersede(rock, jazz, MEMORY_SUPERSEDED_REPLACED);
   supersede(jazz_before, rock, MEMORY_SUPERSEDED_REPLACED);
   /* A duplicate merged into the one kept, which names it. */
   const int64_t kept = fact(user, "Example Owner works at Example Corp", 1.0f, s.self);
   const int64_t dup = fact(user, "Example Owner is employed by Example Corp", 0.8f, s.self);
   supersede(dup, kept, MEMORY_SUPERSEDED_MERGED);
   execf("UPDATE memory_facts SET merged_from_id = %lld WHERE id = %lld", (long long)dup,
         (long long)kept);
   char *long_fact = long_text(769, " end of a long fact");
   fact(user, long_fact, 0.8f, 0);
   free(long_fact);
   /* Longer than an outside file may bring (extraction and consolidation
    * store what the model wrote): kept whole by the user's own backup. */
   char *longer = long_text(3000, " end of a longer fact");
   fact(user, longer, 0.8f, 0);
   free(longer);
   char long_name[301];
   memset(long_name, 'z', sizeof(long_name) - 1);
   memcpy(long_name, "Example Long", 12);
   long_name[sizeof(long_name) - 1] = '\0';
   s.long_named = entity(user, long_name, "thing", 0, false);
   fact(user, "Example Owner owns the long-named thing", 0.8f, s.long_named);
   char *long_value = long_text(300, " end of a long value");
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_pref_upsert(user, "a category longer than thirty-one bytes",
                                               long_value, 0.7f, "inferred", NULL));
   execf("INSERT INTO memory_relations (user_id, subject_entity_id, relation, object_value, "
         "confidence, created_at, mention_count, outside) VALUES (%d, %lld, 'remembers', '%s', "
         "0.7, %lld, 1, 0)",
         user, (long long)s.self, long_value, (long long)(fixture_now - 15 * DAY));
   free(long_value);
   const int64_t trip = fact(user, "Example Owner flies to Oslo next week", 1.0f, s.self);
   execf("UPDATE memory_facts SET expires_at = %lld WHERE id = %lld",
         (long long)(fixture_now + 9 * DAY), (long long)trip);
   /* Escaping, and the confidence edges (0, a third, and 1 above). */
   fact(user, "Example Owner visited the " ODD " place", 0.33333334f, s.odd);
   fact(user, "Example Owner may like rain", 0.0f, s.self);
   const int64_t heard = fact(user, "Example Pal mentioned a new bakery", 0.6f, s.pal);
   execf("UPDATE memory_facts SET origin = 1, outside = 8, source = 'inferred' WHERE id = %lld",
         (long long)heard);
   /* A note gloss, and a history row under it: neither is exported. */
   const int64_t gloss = fact(user, "Shelf note: top shelf, left", 1.0f, 0);
   execf("INSERT INTO documents (id, user_id, filename, filepath, filetype, file_hash, num_chunks, "
         "created_at) VALUES (%d, %d, 'shelf', '', 'note', 'h', 0, 1)",
         500 + user, user);
   execf("UPDATE memory_facts SET note_doc_id = %d WHERE id = %lld", 500 + user, (long long)gloss);
   s.gloss_keeper_history = fact(user, "Shelf note: bottom shelf", 1.0f, 0);
   supersede(s.gloss_keeper_history, gloss, MEMORY_SUPERSEDED_REPLACED);

   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_pref_upsert(user, "seat", "window", 0.9f, "explicit", NULL));
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_pref_upsert(user, "favorite drink", "green tea", 0.75f,
                                               "inferred", NULL));
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_pref_upsert(user, "note style", "lists " ODD,
                                                                  0.7f, "explicit", NULL));
   execf("UPDATE memory_preferences SET created_at = %lld, updated_at = %lld, "
         "reinforcement_count = 3 WHERE user_id = %d AND category = 'seat'",
         (long long)(fixture_now - 40 * DAY), (long long)(fixture_now - 2 * DAY), user);

   execf("INSERT INTO memory_summaries (user_id, session_id, summary, topics, sentiment, "
         "created_at, message_count, duration_seconds, consolidated, outside) VALUES (%d, 's1', "
         "'Planned a trip to Oslo.', 'travel', 'positive', %lld, 14, 600, 1, 0)",
         user, (long long)(fixture_now - 3 * DAY));
   /* Past the store's summary retention: the nightly prune removes it, so
    * the export leaves it out (a restore wouldn't bring it back). */
   execf("INSERT INTO memory_summaries (user_id, session_id, summary, topics, sentiment, "
         "created_at, outside) VALUES (%d, 's0', 'Planned a trip long ago.', '', 'neutral', %lld, "
         "0)",
         user, (long long)(fixture_now - (g_config.memory.summary_retention_days + 5) * DAY));
   /* Topics and sentiment as the store's writer always fills them (it writes
    * "" and "neutral" for none). */
   char *long_summary = long_text(4400, " end of a long summary");
   char sql[4800];
   snprintf(sql, sizeof(sql),
            "INSERT INTO memory_summaries (user_id, session_id, summary, topics, sentiment, "
            "created_at, outside) VALUES (%d, 's2', '%s', '', 'neutral', %lld, 2)",
            user, long_summary, (long long)(fixture_now - 2 * DAY));
   free(long_summary);
   exec(sql);

   const char *rel = "INSERT INTO memory_relations (user_id, subject_entity_id, relation, "
                     "object_entity_id, object_value, fact_id, confidence, created_at, "
                     "valid_from, valid_to, mention_count, closed_by_fact_id, "
                     "merged_from_fact_id, outside) VALUES ";
   execf("%s(%d, %lld, 'works_at', %lld, NULL, %lld, 0.95, %lld, %lld, NULL, 4, NULL, %lld, 0)",
         rel, user, (long long)s.self, (long long)s.corp, (long long)kept,
         (long long)(fixture_now - 50 * DAY), (long long)(fixture_now - 400 * DAY), (long long)dup);
   execf("%s(%d, %lld, 'lives_in', NULL, 'Rome', %lld, 0.9, %lld, NULL, %lld, 1, %lld, NULL, 0)",
         rel, user, (long long)s.self, (long long)rome, (long long)(fixture_now - 55 * DAY),
         (long long)(fixture_now - 20 * DAY), (long long)lisbon);
   for (int k = 0; k < 2; k++) { /* identical in every key column */
      execf("%s(%d, %lld, 'visited', NULL, 'Paris', NULL, 0.7, %lld, %lld, %lld, 1, NULL, NULL, "
            "0)",
            rel, user, (long long)s.self, (long long)(fixture_now - 45 * DAY),
            (long long)(fixture_now - 300 * DAY), (long long)(fixture_now - 290 * DAY));
   }
   execf("%s(%d, %lld, 'located_in', NULL, 'Lisbon', NULL, 0.8, %lld, NULL, NULL, 2, NULL, NULL, "
         "0)",
         rel, user, (long long)s.corp_alias, (long long)(fixture_now - 30 * DAY));
   /* A fact reference to a row that is gone (as some stores have). */
   exec("PRAGMA foreign_keys = OFF");
   execf("%s(%d, %lld, 'knows', %lld, NULL, 999999, 0.6, %lld, NULL, NULL, 1, NULL, NULL, 8)", rel,
         user, (long long)s.self_alias, (long long)s.pal, (long long)(fixture_now - 25 * DAY));
   exec("PRAGMA foreign_keys = ON");

   execf("INSERT INTO contacts (user_id, entity_id, field_type, value, label, created_at) VALUES "
         "(%d, %lld, 'phone', '555-0100', 'mobile " ODD "', %lld), "
         "(%d, %lld, 'email', 'pal@example.com', '', %lld), "
         /* A field the model's save_contact may store beyond the WebUI's three. */
         "(%d, %lld, 'fax', '555-0199', '', %lld)",
         user, (long long)s.self_alias, (long long)(fixture_now - 70 * DAY), user, (long long)s.pal,
         (long long)(fixture_now - 65 * DAY), user, (long long)s.pal,
         (long long)(fixture_now - 64 * DAY));
   return s;
}

/* Another user's rows: never in the first user's export. */
void seed_someone_else(int user) {
   const int64_t e = entity(user, "Elsewhere Person", "person", 0, false);
   fact(user, "Elsewhere Person keeps goats", 0.9f, e);
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_pref_upsert(user, "elsewhere", "goats", 0.9f, "explicit", NULL));
}

/* @p user's export as a string (heap). */
char *export_of(int user, memory_export_format_t format) {
   FILE *f = tmpfile();
   TEST_ASSERT_NOT_NULL(f);
   TEST_ASSERT_EQUAL_INT(SUCCESS, memory_export_write(user, format, fileno(f), NULL));
   const off_t len = lseek(fileno(f), 0, SEEK_END);
   TEST_ASSERT_TRUE(len > 0);
   char *out = malloc((size_t)len + 1);
   TEST_ASSERT_NOT_NULL(out);
   TEST_ASSERT_EQUAL_INT64(len, pread(fileno(f), out, (size_t)len, 0));
   out[len] = '\0';
   fclose(f);
   return out;
}

/* ---------------------------------------------------------------------------
 * The comparison
 * ------------------------------------------------------------------------- */

const char *const fixture_lists[] = {
   "entities", "facts", "preferences", "summaries", "relations", "contacts", NULL,
};

/* Members that name a row: which list the id is in. */
static const char *ref_list(const char *key) {
   static const char *const entity_refs[] = { "alias_of", "subject", "object", "entity", NULL };
   static const char *const fact_refs[] = { "superseded_by", "merged_from",      "fact",
                                            "closed_by",     "merged_from_fact", NULL };
   for (int i = 0; entity_refs[i]; i++) {
      if (strcmp(key, entity_refs[i]) == 0) {
         return "entities";
      }
   }
   for (int i = 0; fact_refs[i]; i++) {
      if (strcmp(key, fact_refs[i]) == 0) {
         return "facts";
      }
   }
   return NULL;
}

/* The content row @p id of @p list stands for: an entity's name, a fact's
 * text (with what replaced it, for a history row). */
static const char *named(json_object *root, const char *list, int64_t id) {
   json_object *rows = NULL;
   TEST_ASSERT_TRUE(json_object_object_get_ex(root, list, &rows));
   for (size_t i = 0; i < json_object_array_length(rows); i++) {
      json_object *row = json_object_array_get_idx(rows, i);
      json_object *v = NULL;
      if (json_object_object_get_ex(row, "id", &v) && json_object_get_int64(v) == id) {
         json_object_object_get_ex(row, strcmp(list, "entities") == 0 ? "name" : "fact_text", &v);
         return json_object_get_string(v);
      }
   }
   TEST_FAIL_MESSAGE("a reference names no row of the file");
   return NULL;
}

static int cmp_str(const void *a, const void *b) {
   return strcmp(*(char *const *)a, *(char *const *)b);
}

/* List @p list of @p root as sorted content lines (heap, @p n_out of them). */
char **content_lines(json_object *root, const char *list, size_t *n_out) {
   json_object *rows = NULL;
   TEST_ASSERT_TRUE_MESSAGE(json_object_object_get_ex(root, list, &rows), list);
   const size_t n = json_object_array_length(rows);
   char **lines = calloc(n + 1, sizeof(char *));
   TEST_ASSERT_NOT_NULL(lines);
   for (size_t i = 0; i < n; i++) {
      json_object *row = json_object_array_get_idx(rows, i);
      json_object *line = json_object_new_object();
      json_object_object_foreach(row, key, val) {
         if (strcmp(key, "id") == 0) {
            continue;
         }
         const char *to = ref_list(key);
         if (to) {
            json_object_object_add(
                line, key, json_object_new_string(named(root, to, json_object_get_int64(val))));
         } else {
            json_object_object_add(line, key, json_object_get(val));
         }
      }
      /* Members in the writer's order, the same for both files. */
      lines[i] = strdup(json_object_to_json_string_ext(line, JSON_C_TO_STRING_PLAIN));
      json_object_put(line);
   }
   qsort(lines, n, sizeof(char *), cmp_str);
   *n_out = n;
   return lines;
}

void free_lines(char **lines, size_t n) {
   for (size_t i = 0; i < n; i++) {
      free(lines[i]);
   }
   free(lines);
}

/* Lines of @p a not in @p b (both sorted), counted; the first printed. */
int missing_from(char **a, size_t na, char **b, size_t nb, const char *what) {
   int missing = 0;
   size_t j = 0;
   for (size_t i = 0; i < na; i++) {
      while (j < nb && strcmp(b[j], a[i]) < 0) {
         j++;
      }
      if (j < nb && strcmp(b[j], a[i]) == 0) {
         j++;
         continue;
      }
      if (missing++ == 0) {
         fprintf(stderr, "%s: %s\n", what, a[i]);
      }
   }
   return missing;
}

void fixture_assert_same_memory(const char *first,
                                const char *second,
                                const char *lost_list,
                                int lost_n,
                                bool every_kind) {
   json_object *a = json_tokener_parse(first);
   json_object *b = json_tokener_parse(second);
   TEST_ASSERT_NOT_NULL(a);
   TEST_ASSERT_NOT_NULL(b);
   for (int l = 0; fixture_lists[l]; l++) {
      const int expected = lost_list && strcmp(lost_list, fixture_lists[l]) == 0 ? lost_n : 0;
      size_t na = 0;
      size_t nb = 0;
      char **la = content_lines(a, fixture_lists[l], &na);
      char **lb = content_lines(b, fixture_lists[l], &nb);
      if (every_kind) {
         TEST_ASSERT_TRUE_MESSAGE(na > 0, fixture_lists[l]); /* every kind is seeded */
      }
      const int lost = missing_from(la, na, lb, nb, "lost");
      const int gained = missing_from(lb, nb, la, na, "gained");
      TEST_ASSERT_EQUAL_INT_MESSAGE(expected, lost, fixture_lists[l]);
      TEST_ASSERT_EQUAL_INT_MESSAGE(0, gained, fixture_lists[l]);
      TEST_ASSERT_EQUAL_INT_MESSAGE(expected, (int)(na - nb), fixture_lists[l]);
      free_lines(la, na);
      free_lines(lb, nb);
   }
   json_object_put(a);
   json_object_put(b);
}
