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
 * The memory graph on a real schema: what is live, aliases on their
 * canonical entity, the selection under a small budget, relations only
 * between sent entities, the version, nearest-neighbour pairing, and two
 * requests answered from one build.
 */

#define AUTH_DB_INTERNAL_ALLOWED

#include <math.h>
#include <pthread.h>
#include <sqlite3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "auth/auth_db.h"
#include "auth/auth_db_internal.h"
#include "config/dawn_config.h"
#include "dawn_error.h"
#include "memory/memory_db.h"
#include "memory/memory_db_provenance.h"
#include "memory/memory_graph.h"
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
   s_user = user_named("jonathan");
   s_other = user_named("mallory");
}

void tearDown(void) {
   auth_db_shutdown();
}

/* Run @p sql with ?1.. bound to @p v (0: NULL); the new row's id. */
static int64_t insert(const char *sql, const int64_t *v, int n) {
   sqlite3_stmt *st = NULL;
   TEST_ASSERT_EQUAL_INT(SQLITE_OK, sqlite3_prepare_v2(s_db.db, sql, -1, &st, NULL));
   for (int i = 0; i < n; i++) {
      if (v[i] != 0) {
         sqlite3_bind_int64(st, i + 1, v[i]);
      } else {
         sqlite3_bind_null(st, i + 1);
      }
   }
   TEST_ASSERT_EQUAL_INT(SQLITE_DONE, sqlite3_step(st));
   sqlite3_finalize(st);
   return sqlite3_last_insert_rowid(s_db.db);
}

static void update(const char *sql, int64_t a, int64_t b) {
   const int64_t v[] = { a, b };
   (void)insert(sql, v, 2);
}

/* An entity of @p user, an alias of @p canonical when > 0; its id. */
static int64_t entity(int user, const char *name, int64_t canonical, bool self) {
   static int64_t seen = 0;
   sqlite3_stmt *st = NULL;
   TEST_ASSERT_EQUAL_INT(SQLITE_OK,
                         sqlite3_prepare_v2(s_db.db,
                                            "INSERT INTO memory_entities (user_id, name, "
                                            "entity_type, canonical_name, last_seen, "
                                            "is_user_self) VALUES (?1, ?2, 'person', ?2, ?3, ?4)",
                                            -1, &st, NULL));
   sqlite3_bind_int(st, 1, user);
   sqlite3_bind_text(st, 2, name, -1, SQLITE_STATIC);
   sqlite3_bind_int64(st, 3, 1000 + seen++);
   sqlite3_bind_int(st, 4, self ? 1 : 0);
   TEST_ASSERT_EQUAL_INT(SQLITE_DONE, sqlite3_step(st));
   sqlite3_finalize(st);
   const int64_t id = sqlite3_last_insert_rowid(s_db.db);
   if (canonical > 0) {
      update("UPDATE memory_entities SET canonical_id = ?1 WHERE id = ?2", canonical, id);
   }
   return id;
}

/* A fact of @p user about @p subject (0: none), from @p conv (0: none). */
static int64_t fact(int user, int64_t subject, int64_t conv, double confidence, int created) {
   sqlite3_stmt *st = NULL;
   TEST_ASSERT_EQUAL_INT(SQLITE_OK,
                         sqlite3_prepare_v2(s_db.db,
                                            "INSERT INTO memory_facts (user_id, fact_text, "
                                            "confidence, created_at, subject_entity_id, "
                                            "source_conversation_id) VALUES (?1, 'x', ?2, ?3, "
                                            "NULLIF(?4, 0), NULLIF(?5, 0))",
                                            -1, &st, NULL));
   sqlite3_bind_int(st, 1, user);
   sqlite3_bind_double(st, 2, confidence);
   sqlite3_bind_int(st, 3, created);
   sqlite3_bind_int64(st, 4, subject);
   sqlite3_bind_int64(st, 5, conv);
   TEST_ASSERT_EQUAL_INT(SQLITE_DONE, sqlite3_step(st));
   sqlite3_finalize(st);
   return sqlite3_last_insert_rowid(s_db.db);
}

static int64_t relation(int user, int64_t a, int64_t b) {
   const int64_t v[] = { user, a, b };
   return insert("INSERT INTO memory_relations (user_id, subject_entity_id, relation, "
                 "object_entity_id) VALUES (?1, ?2, 'knows', ?3)",
                 v, 3);
}

static int64_t summary(int user, int64_t conv, int created) {
   const int64_t v[] = { user, created, conv };
   return insert("INSERT INTO memory_summaries (user_id, session_id, summary, created_at, "
                 "source_conversation_id) VALUES (?1, 's', 'x', ?2, ?3)",
                 v, 3);
}

static memory_graph_t build(int limit, int fpe) {
   memory_graph_t g;
   TEST_ASSERT_EQUAL_INT(SUCCESS, memory_graph_build(s_user, limit, fpe, &g));
   return g;
}

static const memory_graph_entity_t *find_entity(const memory_graph_t *g, int64_t id) {
   for (int i = 0; i < g->n_entities; i++) {
      if (g->entities[i].id == id) {
         return &g->entities[i];
      }
   }
   return NULL;
}

static bool has_fact(const memory_graph_t *g, int64_t id) {
   for (int i = 0; i < g->n_facts; i++) {
      if (g->facts[i].id == id) {
         return true;
      }
   }
   return false;
}

static bool has_relation(const memory_graph_t *g, int64_t id) {
   for (int i = 0; i < g->n_relations; i++) {
      if (g->relations[i].id == id) {
         return true;
      }
   }
   return false;
}

/* ---- what is live ---- */

static void test_empty_store(void) {
   memory_graph_t g = build(0, -1);
   TEST_ASSERT_EQUAL_INT(0, g.n_entities);
   TEST_ASSERT_EQUAL_INT(0, g.n_facts);
   TEST_ASSERT_EQUAL_INT(0, g.n_relations);
   TEST_ASSERT_EQUAL_INT(0, g.n_summaries);
   TEST_ASSERT_EQUAL_INT(0, g.n_similar);
   TEST_ASSERT_FALSE(g.truncated);
   TEST_ASSERT_TRUE(g.version[0] != '\0');
   memory_graph_free(&g);
}

static void test_facts_per_entity(void) {
   const int64_t jon = entity(s_user, "jon", 0, false);
   for (int i = 0; i < 5; i++) {
      fact(s_user, jon, 0, 0.5 + 0.1 * i, 100 + i);
   }
   memory_graph_t g = build(0, 2);
   const memory_graph_entity_t *e = find_entity(&g, jon);
   TEST_ASSERT_NOT_NULL(e);
   TEST_ASSERT_EQUAL_INT(2, e->fact_n);
   TEST_ASSERT_EQUAL_INT(5, e->fact_count); /* the true count */
   TEST_ASSERT_EQUAL_INT(2, g.n_facts);
   TEST_ASSERT_TRUE(g.truncated);
   memory_graph_free(&g);

   g = build(0, 0);
   e = find_entity(&g, jon);
   TEST_ASSERT_EQUAL_INT(5, e->fact_n);
   TEST_ASSERT_EQUAL_INT(5, g.n_facts);
   TEST_ASSERT_FALSE(g.truncated);
   memory_graph_free(&g);
}

static void test_best_facts_first(void) {
   const int64_t jon = entity(s_user, "jon", 0, false);
   const int64_t low = fact(s_user, jon, 0, 0.2, 100);
   const int64_t high = fact(s_user, jon, 0, 0.9, 101);
   memory_graph_t g = build(0, 1);
   TEST_ASSERT_TRUE(has_fact(&g, high));
   TEST_ASSERT_FALSE(has_fact(&g, low));
   memory_graph_free(&g);
}

static void test_owner_scoped(void) {
   const int64_t mine = entity(s_user, "jon", 0, false);
   const int64_t theirs = entity(s_other, "eve", 0, false);
   const int64_t my_fact = fact(s_user, mine, 0, 0.5, 100);
   const int64_t their_fact = fact(s_other, theirs, 0, 0.5, 100);
   const int64_t their_summary = summary(s_other, 0, 100);
   memory_graph_t g = build(0, -1);
   TEST_ASSERT_NOT_NULL(find_entity(&g, mine));
   TEST_ASSERT_NULL(find_entity(&g, theirs));
   TEST_ASSERT_TRUE(has_fact(&g, my_fact));
   TEST_ASSERT_FALSE(has_fact(&g, their_fact));
   TEST_ASSERT_EQUAL_INT(0, g.n_summaries);
   (void)their_summary;
   memory_graph_free(&g);
}

static void test_dead_rows_left_out(void) {
   g_config.memory.expire_enabled = true;
   const int64_t jon = entity(s_user, "jon", 0, false);
   const int64_t ann = entity(s_user, "ann", 0, false);
   const int64_t live = fact(s_user, jon, 0, 0.5, 100);
   const int64_t merged = fact(s_user, jon, 0, 0.5, 101);
   const int64_t expired = fact(s_user, jon, 0, 0.5, 102);
   update("UPDATE memory_facts SET superseded_by = ?1, superseded_at = 5 WHERE id = ?2", live,
          merged);
   update("UPDATE memory_facts SET expires_at = ?1 WHERE id = ?2", 1, expired);
   const int64_t open = relation(s_user, jon, ann);
   const int64_t closed = relation(s_user, ann, jon);
   update("UPDATE memory_relations SET valid_to = ?1 WHERE id = ?2", 5, closed);
   memory_graph_t g = build(0, 0);
   TEST_ASSERT_TRUE(has_fact(&g, live));
   TEST_ASSERT_FALSE(has_fact(&g, merged));
   TEST_ASSERT_FALSE(has_fact(&g, expired));
   TEST_ASSERT_TRUE(has_relation(&g, open));
   TEST_ASSERT_FALSE(has_relation(&g, closed));
   TEST_ASSERT_EQUAL_INT(1, find_entity(&g, jon)->fact_count);
   memory_graph_free(&g);
}

static void test_alias_reported_on_canonical(void) {
   const int64_t jon = entity(s_user, "jon", 0, false);
   const int64_t ann = entity(s_user, "ann", 0, false);
   const int64_t johnny = entity(s_user, "johnny", jon, false);
   const int64_t f = fact(s_user, johnny, 0, 0.5, 100);
   const int64_t r = relation(s_user, ann, johnny);
   const int64_t self_loop = relation(s_user, jon, johnny); /* one entity, after canonicalizing */
   memory_graph_t g = build(0, 0);
   TEST_ASSERT_NULL(find_entity(&g, johnny));
   const memory_graph_entity_t *e = find_entity(&g, jon);
   TEST_ASSERT_NOT_NULL(e);
   TEST_ASSERT_EQUAL_STRING("jon", e->name); /* the canonical's own label */
   TEST_ASSERT_EQUAL_STRING("person", e->entity_type);
   TEST_ASSERT_EQUAL_INT(1, e->fact_n);
   TEST_ASSERT_EQUAL_INT64(f, g.entity_fact_ids[e->fact_off]);
   TEST_ASSERT_TRUE(has_relation(&g, r));
   TEST_ASSERT_FALSE(has_relation(&g, self_loop));
   for (int i = 0; i < g.n_relations; i++) {
      if (g.relations[i].id == r) {
         TEST_ASSERT_EQUAL_INT64(ann, g.relations[i].a);
         TEST_ASSERT_EQUAL_INT64(jon, g.relations[i].b);
      }
   }
   memory_graph_free(&g);

   /* The focus adapter's subject lookup canonicalizes too. */
   int64_t subject = 0;
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_facts_get_subjects(s_user, &f, 1, &subject));
   TEST_ASSERT_EQUAL_INT64(jon, subject);
   TEST_ASSERT_EQUAL_INT(MEMORY_DB_SUCCESS, memory_db_facts_get_subjects(s_other, &f, 1, &subject));
   TEST_ASSERT_EQUAL_INT64(0, subject); /* not theirs */
}

/* The user's own entity soft-linked into another: that one is the user. */
static void test_long_name_cut_on_a_character(void) {
   char name[MEMORY_ENTITY_NAME_MAX + 8];
   memset(name, 'a', MEMORY_ENTITY_NAME_MAX - 2);
   /* A two-byte character across the field's last byte. */
   memcpy(name + MEMORY_ENTITY_NAME_MAX - 2, "\xc3\xa9tail", 7);
   const int64_t id = entity(s_user, name, 0, false);
   memory_graph_t g = build(0, 0);
   const memory_graph_entity_t *e = find_entity(&g, id);
   TEST_ASSERT_NOT_NULL(e);
   TEST_ASSERT_EQUAL_size_t(MEMORY_ENTITY_NAME_MAX - 2, strlen(e->name));
   memory_graph_free(&g);
}

static void test_self_through_an_alias(void) {
   const int64_t kris = entity(s_user, "kris", 0, false);
   const int64_t me = entity(s_user, "me", kris, true);
   fact(s_user, me, 0, 0.5, 100);
   memory_graph_t g = build(0, 0);
   TEST_ASSERT_NULL(find_entity(&g, me));
   const memory_graph_entity_t *e = find_entity(&g, kris);
   TEST_ASSERT_NOT_NULL(e);
   TEST_ASSERT_TRUE(e->self);
   memory_graph_free(&g);
}

/* ---- selection under a small budget ---- */

static void test_selection_shares(void) {
   const int64_t self = entity(s_user, "me", 0, true);
   fact(s_user, self, 0, 0.5, 100);
   fact(s_user, self, 0, 0.5, 101);
   int64_t ents[50];
   for (int i = 0; i < 50; i++) {
      char name[16];
      snprintf(name, sizeof(name), "e%d", i);
      ents[i] = entity(s_user, name, 0, false);
      fact(s_user, ents[i], 0, 0.5, 200 + i);
      fact(s_user, ents[i], 0, 0.4, 300 + i);
   }
   for (int i = 0; i < 20; i++) {
      summary(s_user, 0, 400 + i);
   }
   int64_t loose[15];
   for (int i = 0; i < 15; i++) {
      loose[i] = fact(s_user, 0, 0, 0.5, 500 + i);
   }
   entity(s_user, "lonely", 0, false); /* nothing names it */

   memory_graph_t g = build(MEMORY_GRAPH_LIMIT_MIN, 24);
   TEST_ASSERT_TRUE(g.truncated);
   TEST_ASSERT_EQUAL_INT(MEMORY_GRAPH_LIMIT_MIN, g.n_entities + g.n_facts + g.n_summaries);
   TEST_ASSERT_EQUAL_INT(30, g.n_entities);
   TEST_ASSERT_TRUE(g.entities[0].self);
   TEST_ASSERT_EQUAL_INT64(self, g.entities[0].id);
   TEST_ASSERT_EQUAL_INT(15, g.n_summaries);
   TEST_ASSERT_EQUAL_INT(55, g.n_facts); /* 45 round-robin + 10 with no entity */
   /* Round-robin: a fact each, then a second for the first 15. */
   int two = 0;
   int one = 0;
   for (int i = 0; i < g.n_entities; i++) {
      two += g.entities[i].fact_n == 2;
      one += g.entities[i].fact_n == 1;
   }
   TEST_ASSERT_EQUAL_INT(15, two);
   TEST_ASSERT_EQUAL_INT(15, one);
   /* The newest facts with no entity. */
   TEST_ASSERT_TRUE(has_fact(&g, loose[14]));
   TEST_ASSERT_FALSE(has_fact(&g, loose[0]));
   memory_graph_free(&g);

   /* Room for everything: the entity nothing names comes last, and nothing is cut. */
   g = build(MEMORY_GRAPH_LIMIT_MAX, 0);
   TEST_ASSERT_FALSE(g.truncated);
   TEST_ASSERT_EQUAL_INT(52, g.n_entities);
   memory_graph_free(&g);
}

static void test_relations_only_between_sent_entities(void) {
   const int64_t self = entity(s_user, "me", 0, true);
   int64_t ents[60];
   for (int i = 0; i < 60; i++) {
      char name[16];
      snprintf(name, sizeof(name), "e%d", i);
      ents[i] = entity(s_user, name, 0, false);
      for (int k = 0; k < 60 - i; k++) {
         fact(s_user, ents[i], 0, 0.5, 100 + k); /* earlier entities rank higher */
      }
   }
   for (int i = 0; i < 100; i++) {
      fact(s_user, 0, 0, 0.5, 100 + i); /* no entity: they take what budget is left */
   }
   const int64_t in = relation(s_user, self, ents[0]);
   const int64_t out = relation(s_user, ents[1], ents[59]); /* e59 ranks too low to be sent */
   memory_graph_t g = build(MEMORY_GRAPH_LIMIT_MIN, 1);
   TEST_ASSERT_NOT_NULL(find_entity(&g, ents[0]));
   TEST_ASSERT_NULL(find_entity(&g, ents[59]));
   TEST_ASSERT_TRUE(has_relation(&g, in));
   TEST_ASSERT_FALSE(has_relation(&g, out));
   memory_graph_free(&g);
}

/* ---- version ---- */

static void test_version(void) {
   const int64_t jon = entity(s_user, "jon", 0, false);
   fact(s_user, jon, 0, 0.5, 100);
   char a[MEMORY_GRAPH_VERSION_MAX];
   char b[MEMORY_GRAPH_VERSION_MAX];
   memory_graph_version(a, sizeof(a));
   memory_graph_version(b, sizeof(b));
   TEST_ASSERT_EQUAL_STRING(a, b); /* no change told between: equal */
   memory_graph_t g = build(0, -1);
   TEST_ASSERT_EQUAL_STRING(a, g.version);
   memory_graph_free(&g);
   g = build(0, -1);
   TEST_ASSERT_EQUAL_STRING(a, g.version); /* two reads, nothing between */
   memory_graph_free(&g);

   memory_graph_bump_version(); /* what a push does first */
   memory_graph_version(b, sizeof(b));
   TEST_ASSERT_TRUE(strcmp(a, b) != 0);
   g = build(0, -1);
   TEST_ASSERT_EQUAL_STRING(b, g.version);
   memory_graph_free(&g);
}

/* ---- nearest neighbours ---- */

static void test_nearest(void) {
   const int dims = 2;
   const float embs[] = { 1.0f, 0.0f,   /* 0: orphan */
                          0.9f, 0.1f,   /* 1: close to 0 */
                          0.0f, 1.0f,   /* 2: orphan, close to 3 */
                          0.1f, 0.9f,   /* 3 */
                          0.0f, 0.0f }; /* 4: orphan, no vector */
   float norms[5];
   for (int i = 0; i < 5; i++) {
      norms[i] = sqrtf(embs[i * 2] * embs[i * 2] + embs[i * 2 + 1] * embs[i * 2 + 1]);
   }
   const bool orphan[5] = { true, false, true, false, true };
   int partner[5];
   TEST_ASSERT_EQUAL_INT(SUCCESS, memory_graph_nearest(embs, norms, 5, dims, orphan, partner));
   TEST_ASSERT_EQUAL_INT(1, partner[0]);
   TEST_ASSERT_EQUAL_INT(-1, partner[1]); /* linked: no pair */
   TEST_ASSERT_EQUAL_INT(3, partner[2]);
   TEST_ASSERT_EQUAL_INT(-1, partner[3]);
   TEST_ASSERT_EQUAL_INT(-1, partner[4]); /* no vector */
}

/* ---- requests answered from one build ---- */

static pthread_mutex_t s_deliver_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t s_deliver_cond = PTHREAD_COND_INITIALIZER;
static int s_answered;
static int s_deliveries;
static char s_cookies[MEMORY_GRAPH_WAITERS_MAX][MEMORY_GRAPH_COOKIE_MAX];
static int s_batch_sizes[MEMORY_GRAPH_WAITERS_MAX];
static char s_versions[MEMORY_GRAPH_WAITERS_MAX][MEMORY_GRAPH_VERSION_MAX];

static void record(int user_id,
                   const memory_graph_t *graph,
                   const memory_graph_waiter_t *waiters,
                   int n) {
   (void)user_id;
   TEST_ASSERT_NOT_NULL(graph);
   pthread_mutex_lock(&s_deliver_mutex);
   snprintf(s_versions[s_deliveries], sizeof(s_versions[0]), "%s", graph->version);
   s_batch_sizes[s_deliveries++] = n;
   for (int i = 0; i < n && s_answered < MEMORY_GRAPH_WAITERS_MAX; i++) {
      snprintf(s_cookies[s_answered++], MEMORY_GRAPH_COOKIE_MAX, "%s", waiters[i].cookie);
   }
   pthread_cond_broadcast(&s_deliver_cond);
   pthread_mutex_unlock(&s_deliver_mutex);
}

static void submit(const char *cookie, int limit) {
   memory_graph_waiter_t w = { .session_id = 1, .limit = limit, .facts_per_entity = -1 };
   snprintf(w.cookie, sizeof(w.cookie), "%s", cookie);
   TEST_ASSERT_EQUAL_INT(SUCCESS, memory_graph_submit(s_user, &w, record));
}

/* Wait (bounded) until @p n requests are answered. */
static void wait_answered(int n) {
   struct timespec until;
   clock_gettime(CLOCK_REALTIME, &until);
   until.tv_sec += 10;
   pthread_mutex_lock(&s_deliver_mutex);
   while (s_answered < n) {
      if (pthread_cond_timedwait(&s_deliver_cond, &s_deliver_mutex, &until) != 0) {
         break;
      }
   }
   pthread_mutex_unlock(&s_deliver_mutex);
}

static bool s_build_started;

/* Overrides memory_graph.c's no-op: a build has taken its version (and its
 * worker the requests it answers) and is about to read. */
void memory_graph_build_started(void) {
   pthread_mutex_lock(&s_deliver_mutex);
   s_build_started = true;
   pthread_cond_broadcast(&s_deliver_cond);
   pthread_mutex_unlock(&s_deliver_mutex);
}

/* Wait (bounded) until a build has started. */
static void wait_build_started(void) {
   struct timespec until;
   clock_gettime(CLOCK_REALTIME, &until);
   until.tv_sec += 10;
   pthread_mutex_lock(&s_deliver_mutex);
   while (!s_build_started) {
      if (pthread_cond_timedwait(&s_deliver_cond, &s_deliver_mutex, &until) != 0) {
         break;
      }
   }
   pthread_mutex_unlock(&s_deliver_mutex);
}

/* A build answers only the requests there when it started: later ones (which
 * may ask because of a change its read missed) share the next build, with a
 * version past that change. */
static void test_waiters_share_a_build(void) {
   s_answered = 0;
   s_deliveries = 0;
   s_build_started = false;
   pthread_mutex_lock(&s_db.mutex); /* the build blocks on its read */
   submit("ra", 0);
   wait_build_started();
   TEST_ASSERT_TRUE(s_build_started);
   memory_graph_bump_version(); /* a change, told while ra's build runs */
   submit("rb", 0);
   submit("rc", 0);
   submit("rd", MEMORY_GRAPH_LIMIT_MAX); /* the newest's parameters come next */
   pthread_mutex_unlock(&s_db.mutex);
   wait_answered(4);

   TEST_ASSERT_EQUAL_INT(4, s_answered);
   TEST_ASSERT_EQUAL_INT(3, s_deliveries);
   TEST_ASSERT_EQUAL_INT(1, s_batch_sizes[0]);
   TEST_ASSERT_EQUAL_STRING("ra", s_cookies[0]);
   TEST_ASSERT_EQUAL_INT(1, s_batch_sizes[1]);
   TEST_ASSERT_EQUAL_STRING("rd", s_cookies[1]);
   TEST_ASSERT_EQUAL_INT(2, s_batch_sizes[2]); /* rb and rc from one build */
   TEST_ASSERT_EQUAL_STRING("rb", s_cookies[2]);
   TEST_ASSERT_EQUAL_STRING("rc", s_cookies[3]);
   char now[MEMORY_GRAPH_VERSION_MAX];
   memory_graph_version(now, sizeof(now));
   TEST_ASSERT_TRUE(strcmp(s_versions[0], now) != 0); /* ra's read predates the change */
   TEST_ASSERT_EQUAL_STRING(now, s_versions[2]);      /* theirs is past it */
}

static void test_waiter_list_full(void) {
   pthread_mutex_lock(&s_db.mutex);
   s_answered = 0;
   s_deliveries = 0;
   for (int i = 0; i < MEMORY_GRAPH_WAITERS_MAX; i++) {
      submit("r", 0);
   }
   memory_graph_waiter_t w = { .session_id = 1, .facts_per_entity = -1 };
   TEST_ASSERT_EQUAL_INT(MEMORY_GRAPH_BUSY, memory_graph_submit(s_user, &w, record));
   pthread_mutex_unlock(&s_db.mutex);
   wait_answered(MEMORY_GRAPH_WAITERS_MAX);
   TEST_ASSERT_EQUAL_INT(MEMORY_GRAPH_WAITERS_MAX, s_answered);
}

int main(void) {
   UNITY_BEGIN();
   RUN_TEST(test_empty_store);
   RUN_TEST(test_facts_per_entity);
   RUN_TEST(test_best_facts_first);
   RUN_TEST(test_owner_scoped);
   RUN_TEST(test_dead_rows_left_out);
   RUN_TEST(test_alias_reported_on_canonical);
   RUN_TEST(test_long_name_cut_on_a_character);
   RUN_TEST(test_self_through_an_alias);
   RUN_TEST(test_selection_shares);
   RUN_TEST(test_relations_only_between_sent_entities);
   RUN_TEST(test_version);
   RUN_TEST(test_nearest);
   RUN_TEST(test_waiters_share_a_build);
   RUN_TEST(test_waiter_list_full);
   return UNITY_END();
}
