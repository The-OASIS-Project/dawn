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
 * Lifecycle tests for the memory→note bridge (Phase 9).  Drives the bridge
 * against a real in-memory v61 schema via auth_db_init.  The embedding engine
 * is stubbed (no-op), so these exercise the fact/note_doc_id lifecycle, not
 * cosine retrieval (that is covered end-to-end by the live 809 re-run): gloss
 * create + note_doc_id link, delete, rename-replaces (delete+create, no
 * duplicate), and two-notes-two-glosses, plus the memory-disabled no-op.
 */

#include <sqlite3.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "auth/auth_db.h"
#define AUTH_DB_INTERNAL_ALLOWED /* test seeds documents rows via the shared s_db handle */
#include "auth/auth_db_internal.h"
#include "config/dawn_config.h"
#include "dawn_error.h"
#include "memory/memory_db.h"
#include "memory/memory_note_bridge.h"
#include "memory/memory_stem.h"
#include "memory/memory_types.h"
#include "unity.h"

/* Single g_config definition for the linked auth/memory chain. */
dawn_config_t g_config;

/* Embedding-engine stubs — the bridge calls embed_and_store; memory_db_facts
 * calls invalidate_cache.  No-ops keep the lifecycle tests DB-only. */
int memory_embeddings_embed_and_store(int user_id, int64_t fact_id, const char *text) {
   (void)user_id;
   (void)fact_id;
   (void)text;
   return SUCCESS;
}
void memory_embeddings_invalidate_cache(void) {
}
void memory_embeddings_invalidate_all(void) {
}
void memory_embeddings_invalidate_entity_cache(void) {
}
void memory_embeddings_invalidate_entity_cache_for_user(int user_id) {
   (void)user_id;
}
void memory_embeddings_invalidate_cache_for_user(int user_id) {
   (void)user_id;
}
float memory_embeddings_l2_norm(const float *vec, int dims) {
   (void)vec;
   (void)dims;
   return 0.0f;
}
float memory_embeddings_cosine_with_norms(const float *a,
                                          const float *b,
                                          int dims,
                                          float na,
                                          float nb) {
   (void)a;
   (void)b;
   (void)dims;
   (void)na;
   (void)nb;
   return 0.0f;
}

/* A forget's embedding scan finds nothing: no embeddings here. */
bool memory_embeddings_available(void) {
   return false;
}

int memory_embeddings_band_neighbors(int user_id,
                                     const float *query_vec,
                                     int query_dims,
                                     float low,
                                     float high,
                                     const int64_t *skip,
                                     int n_skip,
                                     int64_t *out_ids,
                                     float *out_scores,
                                     int max,
                                     int *out_count,
                                     int *out_in_band) {
   (void)user_id;
   (void)query_vec;
   (void)query_dims;
   (void)low;
   (void)high;
   (void)skip;
   (void)n_skip;
   (void)out_ids;
   (void)out_scores;
   (void)max;
   *out_count = 0;
   *out_in_band = 0;
   return 0;
}

void setUp(void) {
   memset(&g_config, 0, sizeof(g_config));
   g_config.memory.enabled = true;
   auth_db_init(":memory:");
   memory_stem_init();
   auth_db_create_user("tester", "hash", true); /* user id 1 */
   auth_db_create_user("other", "hash", false); /* user id 2 */
}

void tearDown(void) {
   auth_db_shutdown();
}

/* Seed a minimal documents row so note_doc_id's FK (foreign_keys=ON) is
 * satisfiable — in production the note always exists before the gloss links. */
static void seed_doc(int64_t doc_id) {
   char sql[256];
   snprintf(sql, sizeof(sql),
            "INSERT INTO documents (id, user_id, filename, filepath, filetype, file_hash, "
            "num_chunks, created_at) VALUES (%lld, 1, 'note', 'note', 'note', 'h', 1, 0)",
            (long long)doc_id);
   char *err = NULL;
   if (sqlite3_exec(s_db.db, sql, NULL, NULL, &err) != SQLITE_OK) {
      TEST_FAIL_MESSAGE(err ? err : "seed_doc failed");
   }
}

static bool gloss_text_of(int64_t fact_id, char *out, size_t out_len) {
   memory_fact_t f;
   if (memory_db_fact_get(fact_id, 1, &f) != MEMORY_DB_SUCCESS)
      return false;
   snprintf(out, out_len, "%s", f.fact_text);
   return true;
}

/* ---- tests ------------------------------------------------------------- */

void test_upsert_creates_gloss_linked_to_note(void) {
   seed_doc(100);
   TEST_ASSERT_EQUAL_INT(SUCCESS, memory_note_bridge_upsert_gloss(1, 100, "Public Bio"));

   int64_t fact_id = 0;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_fact_find_by_note_doc_id(1, 100, &fact_id));
   TEST_ASSERT_GREATER_THAN(0, fact_id);

   char text[MEMORY_FACT_TEXT_MAX];
   TEST_ASSERT_TRUE(gloss_text_of(fact_id, text, sizeof(text)));
   TEST_ASSERT_NOT_NULL(strstr(text, "Public Bio"));
   TEST_ASSERT_NOT_NULL(strstr(text, "document_read"));
}

void test_delete_removes_gloss(void) {
   seed_doc(100);
   TEST_ASSERT_EQUAL_INT(SUCCESS, memory_note_bridge_upsert_gloss(1, 100, "Public Bio"));
   int64_t before = 0;
   memory_db_fact_find_by_note_doc_id(1, 100, &before);
   TEST_ASSERT_GREATER_THAN(0, before);

   TEST_ASSERT_EQUAL_INT(SUCCESS, memory_note_bridge_delete_gloss(1, 100));

   int64_t after = 0;
   memory_db_fact_find_by_note_doc_id(1, 100, &after);
   TEST_ASSERT_EQUAL_INT64(0, after);
   /* old fact row is gone, not just unlinked */
   memory_fact_t f;
   TEST_ASSERT_NOT_EQUAL(MEMORY_DB_SUCCESS, memory_db_fact_get(before, 1, &f));
}

void test_rename_replaces_gloss_no_duplicate(void) {
   seed_doc(100);
   TEST_ASSERT_EQUAL_INT(SUCCESS, memory_note_bridge_upsert_gloss(1, 100, "Public Bio"));
   int64_t first = 0;
   memory_db_fact_find_by_note_doc_id(1, 100, &first);
   TEST_ASSERT_GREATER_THAN(0, first);

   /* Rename: upsert again for the SAME note with a new label. */
   TEST_ASSERT_EQUAL_INT(SUCCESS, memory_note_bridge_upsert_gloss(1, 100, "Dragon Con Bio"));
   int64_t second = 0;
   memory_db_fact_find_by_note_doc_id(1, 100, &second);
   TEST_ASSERT_GREATER_THAN(0, second);

   /* Fresh row (delete+create), old one gone → exactly one gloss for the note. */
   TEST_ASSERT_NOT_EQUAL(first, second);
   memory_fact_t old;
   TEST_ASSERT_NOT_EQUAL(MEMORY_DB_SUCCESS, memory_db_fact_get(first, 1, &old));

   char text[MEMORY_FACT_TEXT_MAX];
   TEST_ASSERT_TRUE(gloss_text_of(second, text, sizeof(text)));
   TEST_ASSERT_NOT_NULL(strstr(text, "Dragon Con Bio"));
   TEST_ASSERT_NULL(strstr(text, "Public Bio"));
   memory_fact_t renamed;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_fact_get(second, 1, &renamed));
   TEST_ASSERT_EQUAL_INT(OUTSIDE_NONE, renamed.outside);
}

void test_two_notes_two_distinct_glosses(void) {
   seed_doc(100);
   seed_doc(200);
   TEST_ASSERT_EQUAL_INT(SUCCESS, memory_note_bridge_upsert_gloss(1, 100, "Public Bio"));
   TEST_ASSERT_EQUAL_INT(SUCCESS, memory_note_bridge_upsert_gloss(1, 200, "Dragon Con Bio"));

   int64_t a = 0, b = 0;
   memory_db_fact_find_by_note_doc_id(1, 100, &a);
   memory_db_fact_find_by_note_doc_id(1, 200, &b);
   TEST_ASSERT_GREATER_THAN(0, a);
   TEST_ASSERT_GREATER_THAN(0, b);
   TEST_ASSERT_NOT_EQUAL(a, b);
}

/* A gloss must not be able to link to another user's note (the setter's
 * ownership guard).  Seed a note owned by user 2, then have user 1 try to
 * bridge it: the upsert must fail and leave no orphan gloss for user 1. */
void test_cross_user_note_link_refused(void) {
   /* documents row owned by user 2 */
   char *err = NULL;
   if (sqlite3_exec(s_db.db,
                    "INSERT INTO documents (id, user_id, filename, filepath, filetype, file_hash, "
                    "num_chunks, created_at) VALUES (300, 2, 'note', 'note', 'note', 'h', 1, 0)",
                    NULL, NULL, &err) != SQLITE_OK) {
      TEST_FAIL_MESSAGE(err ? err : "seed failed");
   }

   TEST_ASSERT_EQUAL_INT(FAILURE, memory_note_bridge_upsert_gloss(1, 300, "Public Bio"));

   int64_t fact_id = 0;
   memory_db_fact_find_by_note_doc_id(1, 300, &fact_id);
   TEST_ASSERT_EQUAL_INT64(0, fact_id); /* no orphan gloss left behind */
}

void test_disabled_memory_is_noop(void) {
   g_config.memory.enabled = false;
   TEST_ASSERT_EQUAL_INT(SUCCESS, memory_note_bridge_upsert_gloss(1, 100, "Public Bio"));
   int64_t fact_id = 0;
   memory_db_fact_find_by_note_doc_id(1, 100, &fact_id);
   TEST_ASSERT_EQUAL_INT64(0, fact_id); /* nothing created */
}

/* ---- fact cache load order (memory_db_fact_foreach_embedding) ---- */

static void add_fact(int64_t id,
                     int user,
                     float confidence,
                     long created_ago_days,
                     long used_ago_days, /* -1: never used */
                     int64_t note_doc_id,
                     const char *extra_sets,
                     const char *blob) {
   const long now = (long)time(NULL);
   char used[32] = "NULL";
   if (used_ago_days >= 0) {
      snprintf(used, sizeof(used), "%ld", now - used_ago_days * 86400);
   }
   char note[32] = "NULL";
   if (note_doc_id > 0) {
      snprintf(note, sizeof(note), "%lld", (long long)note_doc_id);
   }
   char sql[768];
   snprintf(sql, sizeof(sql),
            "INSERT INTO memory_facts (id, user_id, fact_text, confidence, created_at, "
            "last_accessed, embedding, embedding_norm, note_doc_id) VALUES (%lld, %d, 'fact %lld', "
            "%f, %ld, %s, %s, 1.0, %s)",
            (long long)id, user, (long long)id, confidence, now - created_ago_days * 86400, used,
            blob, note);
   char *err = NULL;
   if (sqlite3_exec(s_db.db, sql, NULL, NULL, &err) != SQLITE_OK) {
      TEST_FAIL_MESSAGE(err ? err : "add_fact failed");
   }
   if (extra_sets) {
      snprintf(sql, sizeof(sql), "UPDATE memory_facts SET %s WHERE id = %lld", extra_sets,
               (long long)id);
      if (sqlite3_exec(s_db.db, sql, NULL, NULL, &err) != SQLITE_OK) {
         TEST_FAIL_MESSAGE(err ? err : "add_fact update failed");
      }
   }
}

typedef struct {
   int64_t ids[16];
   int n;
   int total;
} load_seen_t;

static int record_row(const memory_fact_embedding_row_t *row, int total, void *ctx) {
   load_seen_t *seen = (load_seen_t *)ctx;
   seen->ids[seen->n++] = row->id;
   seen->total = total;
   return SUCCESS;
}

static bool seen_has(const load_seen_t *seen, int64_t id) {
   for (int i = 0; i < seen->n; i++) {
      if (seen->ids[i] == id) {
         return true;
      }
   }
   return false;
}

#define VEC2 "x'0000803F00000000'" /* 2 floats: {1, 0} */

void test_cache_load_order_live_first_then_score(void) {
   g_config.memory.expire_enabled = true;
   seed_doc(100);
   add_fact(1, 1, 0.3f, 3 * 365, 10, 0, NULL, VEC2);       /* used 10 days ago: kept first */
   add_fact(2, 1, 0.2f, 400, -1, 100, NULL, VEC2);         /* a note link: kept first */
   add_fact(3, 1, 0.9f, 2 * 365, -1, 0, NULL, VEC2);       /* 0.9 / (1 + 2) = 0.3 */
   add_fact(4, 1, 0.5f, 0, -1, 0, NULL, VEC2);             /* 0.5 / 1 = 0.5 */
   add_fact(5, 1, 1.0f, 0, -1, 0, "expires_at = 1", VEC2); /* expired */
   add_fact(6, 1, 1.0f, 0, -1, 0, NULL, "x'0000803F0000000000000000'"); /* 3 dims */
   add_fact(7, 1, 1.0f, 0, -1, 0, "superseded_by = 4", VEC2);           /* superseded */
   add_fact(8, 2, 1.0f, 0, -1, 0, NULL, VEC2);                          /* another user's */

   /* Everything fits: all four current facts, in no particular order. */
   load_seen_t seen = { 0 };
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_fact_foreach_embedding(1, 2, 10, record_row, &seen));
   TEST_ASSERT_EQUAL_INT(4, seen.n);
   TEST_ASSERT_EQUAL_INT(4, seen.total);
   TEST_ASSERT_TRUE(seen_has(&seen, 1) && seen_has(&seen, 2) && seen_has(&seen, 3) &&
                    seen_has(&seen, 4));

   /* Over the ceiling the best are kept: live first (1, 2), then by score
    * (4 at 0.5 before 3 at 0.3).  The total still counts them all. */
   memset(&seen, 0, sizeof(seen));
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_fact_foreach_embedding(1, 2, 3, record_row, &seen));
   TEST_ASSERT_EQUAL_INT(3, seen.n);
   TEST_ASSERT_EQUAL_INT(4, seen.total);
   TEST_ASSERT_TRUE(seen_has(&seen, 1) && seen_has(&seen, 2) && seen_has(&seen, 4));

   memset(&seen, 0, sizeof(seen));
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_fact_foreach_embedding(1, 2, 2, record_row, &seen));
   TEST_ASSERT_EQUAL_INT(2, seen.n);
   TEST_ASSERT_TRUE(seen_has(&seen, 1) && seen_has(&seen, 2)); /* live beats score */
}

/* A gloss reads as "noted" whatever its source, through both the by-id read
 * and the shared list projection; other facts read by their source. */
void test_kind_word(void) {
   seed_doc(100);
   TEST_ASSERT_EQUAL_INT(SUCCESS, memory_note_bridge_upsert_gloss(1, 100, "Public Bio"));
   int64_t gloss = 0;
   memory_db_fact_find_by_note_doc_id(1, 100, &gloss);
   int64_t told = 0;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_fact_create(1, "The dog is Ash.", 0.9f,
                                                                  "explicit", NULL, &told));

   memory_fact_t f;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_fact_get(gloss, 1, &f));
   TEST_ASSERT_EQUAL_INT64(100, f.note_doc_id);
   TEST_ASSERT_EQUAL_STRING("explicit", f.source);
   TEST_ASSERT_EQUAL_INT(MEMORY_ORIGIN_NOTE, f.origin);
   TEST_ASSERT_EQUAL_STRING("noted", memory_fact_kind_word(&f));
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_fact_get(told, 1, &f));
   TEST_ASSERT_EQUAL_INT64(0, f.note_doc_id);
   TEST_ASSERT_EQUAL_STRING("told", memory_fact_kind_word(&f));

   memory_fact_t listed[4];
   int n = 0;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_fact_list(1, listed, 4, 0, &n));
   TEST_ASSERT_EQUAL_INT(2, n);
   for (int i = 0; i < n; i++) {
      TEST_ASSERT_EQUAL_STRING(listed[i].id == gloss ? "noted" : "told",
                               memory_fact_kind_word(&listed[i]));
   }

   memset(&f, 0, sizeof(f));
   snprintf(f.source, sizeof(f.source), "inferred");
   TEST_ASSERT_EQUAL_STRING("inferred", memory_fact_kind_word(&f));
   f.outside = OUTSIDE_WEB;
   TEST_ASSERT_EQUAL_STRING("inferred, outside", memory_fact_kind_word(&f));
   f.outside = OUTSIDE_UNKNOWN; /* stored before the kind was kept: not outside */
   TEST_ASSERT_EQUAL_STRING("inferred", memory_fact_kind_word(&f));
   snprintf(f.source, sizeof(f.source), "world");
   TEST_ASSERT_EQUAL_STRING("world", memory_fact_kind_word(&f));
   snprintf(f.source, sizeof(f.source), "explicit");
   f.origin = MEMORY_ORIGIN_IMPORT;
   TEST_ASSERT_EQUAL_STRING("imported", memory_fact_kind_word(&f));
   f.origin = MEMORY_ORIGIN_REQUESTED;
   f.outside = OUTSIDE_EMAIL;
   TEST_ASSERT_EQUAL_STRING("remembered on request, outside", memory_fact_kind_word(&f));
   f.origin = MEMORY_ORIGIN_NOTE;
   f.outside = OUTSIDE_NONE;
   TEST_ASSERT_EQUAL_STRING("noted", memory_fact_kind_word(&f));
   f.origin = MEMORY_ORIGIN_CONVERSATION;
   snprintf(f.source, sizeof(f.source), "whatever");
   TEST_ASSERT_NULL(memory_fact_kind_word(&f));
   TEST_ASSERT_NULL(memory_fact_kind_word(NULL));
}

/* A research report's gloss carries the research's outside kind. */
void test_research_gloss_is_outside(void) {
   seed_doc(100);
   TEST_ASSERT_EQUAL_INT(SUCCESS,
                         memory_note_bridge_upsert_gloss_from(1, 100, "Report", OUTSIDE_RESEARCH));
   int64_t gloss = 0;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_fact_find_by_note_doc_id(1, 100, &gloss));
   memory_fact_t f;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_fact_get(gloss, 1, &f));
   TEST_ASSERT_EQUAL_INT(OUTSIDE_RESEARCH, f.outside);
   TEST_ASSERT_EQUAL_STRING("noted, outside", memory_fact_kind_word(&f));

   /* Renamed or edited as an ordinary note, it stays one outside text made. */
   TEST_ASSERT_EQUAL_INT(SUCCESS, memory_note_bridge_upsert_gloss(1, 100, "Report v2"));
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_fact_find_by_note_doc_id(1, 100, &gloss));
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_fact_get(gloss, 1, &f));
   TEST_ASSERT_EQUAL_INT(OUTSIDE_RESEARCH, f.outside);
}

/* The keyword search reads its score from the column after the shared ones:
 * a column added before the score would read as a score (or as zero) and
 * flatten keyword ranking.  Two facts matching the query to different degrees
 * score above zero and apart. */
void test_bm25_reads_its_score(void) {
   int64_t id = 0;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_fact_create(1, "The dog Ash likes long walks in the park.", 0.9f,
                                               "explicit", NULL, &id));
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_fact_create(1, "Ash the dog walks to the dog park daily.", 0.9f,
                                               "explicit", NULL, &id));
   memory_fact_t facts[4];
   float scores[4] = { 0 };
   int n = 0;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS,
                         memory_db_fact_search_bm25_since(1, "dog park", 0, facts, scores, 4, &n));
   TEST_ASSERT_EQUAL_INT(2, n);
   TEST_ASSERT_TRUE(scores[0] > 0.0f && scores[1] > 0.0f);
   TEST_ASSERT_TRUE(scores[0] != scores[1]);
   TEST_ASSERT_EQUAL_STRING("told", memory_fact_kind_word(&facts[0]));
}

int main(void) {
   UNITY_BEGIN();
   RUN_TEST(test_upsert_creates_gloss_linked_to_note);
   RUN_TEST(test_delete_removes_gloss);
   RUN_TEST(test_rename_replaces_gloss_no_duplicate);
   RUN_TEST(test_two_notes_two_distinct_glosses);
   RUN_TEST(test_cross_user_note_link_refused);
   RUN_TEST(test_disabled_memory_is_noop);
   RUN_TEST(test_cache_load_order_live_first_then_score);
   RUN_TEST(test_kind_word);
   RUN_TEST(test_bm25_reads_its_score);
   RUN_TEST(test_research_gloss_is_outside);
   return UNITY_END();
}
