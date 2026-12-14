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
 * The memory graph (memory_graph.h): read one user's live memory rows as ids,
 * choose what fits the node budget, link it, pair each node nothing links
 * with its nearest neighbour, and keep the version a push moves on.  Builds
 * run on a detached thread per user; requests arriving meanwhile wait for the
 * next one.
 */

#define AUTH_DB_INTERNAL_ALLOWED

#include "memory/memory_graph.h"

#include <inttypes.h>
#include <pthread.h>
#include <sqlite3.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "auth/auth_db_internal.h"
#include "dawn_error.h"
#include "logging.h"
#include "memory/memory_db.h"
#include "memory/memory_embeddings.h"
#include "utils/string_utils.h"

/* Shares of the node budget, in percent: each kind's floor, passed on to the
 * next when unused (memory_graph_build). */
#define GRAPH_SHARE_ENTITIES_PCT 30
#define GRAPH_SHARE_FACTS_PCT 45
#define GRAPH_SHARE_SUMMARIES_PCT 15
#define GRAPH_SHARE_LOOSE_FACTS_PCT 10
_Static_assert(GRAPH_SHARE_ENTITIES_PCT + GRAPH_SHARE_FACTS_PCT + GRAPH_SHARE_SUMMARIES_PCT +
                       GRAPH_SHARE_LOOSE_FACTS_PCT ==
                   100,
               "the shares split the whole budget");

/* Summary vectors read per hold of the database lock. */
#define GRAPH_SUMMARY_VECTOR_PAGE 64

/* A neighbour search asks for two: the node itself (cosine 1) and its nearest
 * other.  The band is open: every cosine lies inside it. */
#define GRAPH_NEAREST_WANT 2
#define GRAPH_COSINE_FLOOR (-2.0f)
#define GRAPH_COSINE_CEILING 2.0f

/* =============================================================================
 * Rows as read
 * ============================================================================= */

typedef struct {
   int64_t id;
   int64_t last_seen;
   char name[MEMORY_ENTITY_NAME_MAX];
   char type[MEMORY_ENTITY_TYPE_MAX];
   bool self;
   int facts; /* live facts on it */
   int rels;  /* open relations with it at either end */
   int grp_off;
   int grp_n; /* its facts in store_t.grouped, best first */
   int next;  /* how many of them are sent */
   bool sent;
} ent_row_t;

typedef struct {
   int64_t id;
   int64_t entity; /* canonical; 0: none (or not a canonical entity of the user) */
   int64_t conv;
   double confidence;
   int64_t last_cited;
   int64_t access;
   int64_t created;
   bool sent;
} fact_row_t;

typedef struct {
   int64_t id;
   int64_t a;
   int64_t b; /* 0: a value, not an entity */
   int64_t fact;
   int64_t conv;
} rel_row_t;

typedef struct {
   int64_t id;
   int64_t conv;
   int64_t created;
   bool sent;
} sum_row_t;

typedef struct {
   ent_row_t *ents; /* sorted by id */
   int n_ents;
   fact_row_t *facts; /* sorted by id */
   int n_facts;
   rel_row_t *rels;
   int n_rels;
   sum_row_t *sums;
   int n_sums;
   int *grouped; /* fact indexes with an entity, by entity then best first */
   int n_grouped;
   int *loose; /* fact indexes with no entity, newest first */
   int n_loose;
   int *sums_new; /* summary indexes, newest first */
   int *rank;     /* entity indexes: self, then linked by rank, then unlinked */
} store_t;

static void store_free(store_t *s) {
   free(s->ents);
   free(s->facts);
   free(s->rels);
   free(s->sums);
   free(s->grouped);
   free(s->loose);
   free(s->sums_new);
   free(s->rank);
   memset(s, 0, sizeof(*s));
}

/* Room for one more row in *@p arr (@p n used of *@p cap). */
static bool grow(void **arr, int n, int *cap, size_t size) {
   if (n < *cap) {
      return true;
   }
   const int next = *cap > 0 ? *cap * 2 : 256;
   void *p = realloc(*arr, (size_t)next * size);
   if (!p) {
      return false;
   }
   *arr = p;
   *cap = next;
   return true;
}

/* Caller holds the lock.  @p sql with ?1 = user, ?2 = the expiry cutoff when
 * it has one; NULL on a prepare failure. */
static sqlite3_stmt *prepare_locked(const char *sql, int user_id) {
   sqlite3_stmt *st = NULL;
   if (sqlite3_prepare_v2(s_db.db, sql, -1, &st, NULL) != SQLITE_OK) {
      OLOG_ERROR("memory_graph: prepare failed: %s", sqlite3_errmsg(s_db.db));
      sqlite3_finalize(st);
      return NULL;
   }
   sqlite3_bind_int(st, 1, user_id);
   if (sqlite3_bind_parameter_count(st) >= 2) {
      sqlite3_bind_int64(st, 2, memory_db_fact_expiry_cutoff());
   }
   return st;
}

/* A name or type into a fixed field, never cut inside a character. */
static void copy_label(char *dst, size_t size, const char *src) {
   if (safe_strncpy(dst, src, size) >= size) {
      utf8_trim_incomplete(dst);
   }
}

/* What these reads count as live, memory_items.c's by-id reads count too: a
 * change to one changes the other. */
static int read_entities_locked(int user_id, store_t *s) {
   /* The user's own entity can be an alias (a soft link leaves is_user_self on
    * it): its canonical entity is then the user. */
   sqlite3_stmt *st = prepare_locked(
       "SELECT e.id, e.is_user_self OR EXISTS (SELECT 1 FROM memory_entities a "
       "WHERE a.user_id = e.user_id AND a.canonical_id = e.id AND a.is_user_self = 1), "
       "COALESCE(e.last_seen, e.first_seen, 0), e.name, e.entity_type FROM memory_entities e "
       "WHERE e.user_id = ?1 AND e.canonical_id IS NULL ORDER BY e.id",
       user_id);
   if (!st) {
      return FAILURE;
   }
   int cap = 0;
   int rc;
   while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
      if (!grow((void **)&s->ents, s->n_ents, &cap, sizeof(*s->ents))) {
         rc = SQLITE_NOMEM;
         break;
      }
      ent_row_t *e = &s->ents[s->n_ents++];
      memset(e, 0, sizeof(*e));
      e->id = sqlite3_column_int64(st, 0);
      e->self = sqlite3_column_int(st, 1) != 0;
      e->last_seen = sqlite3_column_int64(st, 2);
      copy_label(e->name, sizeof(e->name), (const char *)sqlite3_column_text(st, 3));
      copy_label(e->type, sizeof(e->type), (const char *)sqlite3_column_text(st, 4));
   }
   sqlite3_finalize(st);
   return rc == SQLITE_DONE ? SUCCESS : FAILURE;
}

static int read_facts_locked(int user_id, store_t *s) {
   sqlite3_stmt *st = prepare_locked(
       "SELECT f.id, COALESCE(e.canonical_id, e.id, 0), COALESCE(f.source_conversation_id, 0), "
       "COALESCE(f.confidence, 0), COALESCE(f.last_cited, 0), COALESCE(f.access_count, 0), "
       "f.created_at FROM memory_facts f LEFT JOIN memory_entities e ON e.id = "
       "f.subject_entity_id AND e.user_id = f.user_id WHERE f.user_id = ?1 "
       "AND " MEMORY_FACT_LISTED_SQL("f.", "?2") " ORDER BY f.id",
       user_id);
   if (!st) {
      return FAILURE;
   }
   int cap = 0;
   int rc;
   while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
      if (!grow((void **)&s->facts, s->n_facts, &cap, sizeof(*s->facts))) {
         rc = SQLITE_NOMEM;
         break;
      }
      fact_row_t *f = &s->facts[s->n_facts++];
      memset(f, 0, sizeof(*f));
      f->id = sqlite3_column_int64(st, 0);
      f->entity = sqlite3_column_int64(st, 1);
      f->conv = sqlite3_column_int64(st, 2);
      f->confidence = sqlite3_column_double(st, 3);
      f->last_cited = sqlite3_column_int64(st, 4);
      f->access = sqlite3_column_int64(st, 5);
      f->created = sqlite3_column_int64(st, 6);
   }
   sqlite3_finalize(st);
   return rc == SQLITE_DONE ? SUCCESS : FAILURE;
}

static int read_relations_locked(int user_id, store_t *s) {
   sqlite3_stmt *st = prepare_locked(
       "SELECT r.id, COALESCE(a.canonical_id, a.id), COALESCE(b.canonical_id, b.id, 0), "
       "COALESCE(r.fact_id, 0), COALESCE(r.source_conversation_id, 0) FROM memory_relations r "
       "JOIN memory_entities a ON a.id = r.subject_entity_id AND a.user_id = r.user_id LEFT JOIN "
       "memory_entities b ON b.id = r.object_entity_id AND b.user_id = r.user_id WHERE r.user_id "
       "= ?1 AND r.valid_to IS NULL",
       user_id);
   if (!st) {
      return FAILURE;
   }
   int cap = 0;
   int rc;
   while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
      if (!grow((void **)&s->rels, s->n_rels, &cap, sizeof(*s->rels))) {
         rc = SQLITE_NOMEM;
         break;
      }
      rel_row_t *r = &s->rels[s->n_rels++];
      r->id = sqlite3_column_int64(st, 0);
      r->a = sqlite3_column_int64(st, 1);
      r->b = sqlite3_column_int64(st, 2);
      r->fact = sqlite3_column_int64(st, 3);
      r->conv = sqlite3_column_int64(st, 4);
   }
   sqlite3_finalize(st);
   return rc == SQLITE_DONE ? SUCCESS : FAILURE;
}

static int read_summaries_locked(int user_id, store_t *s) {
   sqlite3_stmt *st = prepare_locked("SELECT id, COALESCE(source_conversation_id, 0), created_at "
                                     "FROM memory_summaries WHERE user_id = ?1",
                                     user_id);
   if (!st) {
      return FAILURE;
   }
   int cap = 0;
   int rc;
   while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
      if (!grow((void **)&s->sums, s->n_sums, &cap, sizeof(*s->sums))) {
         rc = SQLITE_NOMEM;
         break;
      }
      sum_row_t *m = &s->sums[s->n_sums++];
      memset(m, 0, sizeof(*m));
      m->id = sqlite3_column_int64(st, 0);
      m->conv = sqlite3_column_int64(st, 1);
      m->created = sqlite3_column_int64(st, 2);
   }
   sqlite3_finalize(st);
   return rc == SQLITE_DONE ? SUCCESS : FAILURE;
}

/* =============================================================================
 * Version: a generation bumped on every memory change that is told (the
 * strong pushes bump it before they broadcast), after this run's start time
 * so a restart never repeats one.  A build takes it before reading rows, so a
 * change landing during the read leaves the build's version behind the
 * push's, and the client reads again.
 * ============================================================================= */

static _Atomic uint64_t s_generation;
static uint64_t s_boot_nonce;
static pthread_once_t s_nonce_once = PTHREAD_ONCE_INIT;

static void nonce_init(void) {
   s_boot_nonce = (uint64_t)time(NULL);
}

void memory_graph_bump_version(void) {
   atomic_fetch_add(&s_generation, 1);
}

void memory_graph_version(char *out, size_t size) {
   if (!out || size == 0) {
      return;
   }
   pthread_once(&s_nonce_once, nonce_init);
   snprintf(out, size, "%" PRIx64 "-%" PRIx64, s_boot_nonce, (uint64_t)atomic_load(&s_generation));
}

/* =============================================================================
 * Ordering
 * ============================================================================= */

static const store_t *s_sort_store; /* the comparators' rows (qsort has no context) */
static pthread_mutex_t s_sort_mutex = PTHREAD_MUTEX_INITIALIZER;

static int cmp_i64(int64_t x, int64_t y) {
   return (x > y) - (x < y);
}

static int cmp_ent_id(const void *a, const void *b) {
   return cmp_i64(((const ent_row_t *)a)->id, ((const ent_row_t *)b)->id);
}

static int cmp_fact_id(const void *a, const void *b) {
   return cmp_i64(((const fact_row_t *)a)->id, ((const fact_row_t *)b)->id);
}

/* Self first, then entities with a link, by facts + relations, last seen,
 * newest id; then those with none. */
static int cmp_rank(const void *pa, const void *pb) {
   const ent_row_t *a = &s_sort_store->ents[*(const int *)pa];
   const ent_row_t *b = &s_sort_store->ents[*(const int *)pb];
   if (a->self != b->self) {
      return a->self ? -1 : 1;
   }
   const int la = a->facts + a->rels;
   const int lb = b->facts + b->rels;
   if ((la > 0) != (lb > 0)) {
      return la > 0 ? -1 : 1;
   }
   if (la != lb) {
      return la > lb ? -1 : 1;
   }
   if (a->last_seen != b->last_seen) {
      return a->last_seen > b->last_seen ? -1 : 1;
   }
   return -cmp_i64(a->id, b->id);
}

/* By entity, then best first: confidence, last cited, times read, newest. */
static int cmp_grouped(const void *pa, const void *pb) {
   const fact_row_t *a = &s_sort_store->facts[*(const int *)pa];
   const fact_row_t *b = &s_sort_store->facts[*(const int *)pb];
   if (a->entity != b->entity) {
      return cmp_i64(a->entity, b->entity);
   }
   if (a->confidence != b->confidence) {
      return a->confidence > b->confidence ? -1 : 1;
   }
   if (a->last_cited != b->last_cited) {
      return a->last_cited > b->last_cited ? -1 : 1;
   }
   if (a->access != b->access) {
      return a->access > b->access ? -1 : 1;
   }
   if (a->created != b->created) {
      return a->created > b->created ? -1 : 1;
   }
   return -cmp_i64(a->id, b->id);
}

static int cmp_fact_newest(const void *pa, const void *pb) {
   const fact_row_t *a = &s_sort_store->facts[*(const int *)pa];
   const fact_row_t *b = &s_sort_store->facts[*(const int *)pb];
   if (a->created != b->created) {
      return a->created > b->created ? -1 : 1;
   }
   return -cmp_i64(a->id, b->id);
}

static int cmp_sum_newest(const void *pa, const void *pb) {
   const sum_row_t *a = &s_sort_store->sums[*(const int *)pa];
   const sum_row_t *b = &s_sort_store->sums[*(const int *)pb];
   if (a->created != b->created) {
      return a->created > b->created ? -1 : 1;
   }
   return -cmp_i64(a->id, b->id);
}

static void sort_with(store_t *s, int *idx, int n, int (*cmp)(const void *, const void *)) {
   if (n < 2) {
      return;
   }
   pthread_mutex_lock(&s_sort_mutex);
   s_sort_store = s;
   qsort(idx, (size_t)n, sizeof(*idx), cmp);
   s_sort_store = NULL;
   pthread_mutex_unlock(&s_sort_mutex);
}

static ent_row_t *find_entity(const store_t *s, int64_t id) {
   if (id <= 0 || s->n_ents == 0) {
      return NULL;
   }
   const ent_row_t probe = { .id = id };
   return bsearch(&probe, s->ents, (size_t)s->n_ents, sizeof(*s->ents), cmp_ent_id);
}

static fact_row_t *find_fact(const store_t *s, int64_t id) {
   if (id <= 0 || s->n_facts == 0) {
      return NULL;
   }
   const fact_row_t probe = { .id = id };
   return bsearch(&probe, s->facts, (size_t)s->n_facts, sizeof(*s->facts), cmp_fact_id);
}

/* Counts per entity, the facts grouped by entity and the orders the selection
 * walks. */
static int index_store(store_t *s) {
   const size_t nf = (size_t)(s->n_facts > 0 ? s->n_facts : 1);
   s->grouped = malloc(nf * sizeof(int));
   s->loose = malloc(nf * sizeof(int));
   s->sums_new = malloc((size_t)(s->n_sums > 0 ? s->n_sums : 1) * sizeof(int));
   s->rank = malloc((size_t)(s->n_ents > 0 ? s->n_ents : 1) * sizeof(int));
   if (!s->grouped || !s->loose || !s->sums_new || !s->rank) {
      return FAILURE;
   }
   for (int i = 0; i < s->n_facts; i++) {
      fact_row_t *f = &s->facts[i];
      ent_row_t *e = find_entity(s, f->entity);
      if (e) {
         e->facts++;
         s->grouped[s->n_grouped++] = i;
      } else {
         f->entity = 0; /* an entity the graph doesn't hold: the fact has none */
         s->loose[s->n_loose++] = i;
      }
   }
   for (int i = 0; i < s->n_rels; i++) {
      ent_row_t *a = find_entity(s, s->rels[i].a);
      ent_row_t *b = s->rels[i].b != s->rels[i].a ? find_entity(s, s->rels[i].b) : NULL;
      if (a) {
         a->rels++;
      }
      if (b) {
         b->rels++;
      }
   }
   for (int i = 0; i < s->n_sums; i++) {
      s->sums_new[i] = i;
   }
   for (int i = 0; i < s->n_ents; i++) {
      s->rank[i] = i;
   }
   sort_with(s, s->grouped, s->n_grouped, cmp_grouped);
   sort_with(s, s->loose, s->n_loose, cmp_fact_newest);
   sort_with(s, s->sums_new, s->n_sums, cmp_sum_newest);
   sort_with(s, s->rank, s->n_ents, cmp_rank);
   for (int g = 0; g < s->n_grouped;) {
      ent_row_t *e = find_entity(s, s->facts[s->grouped[g]].entity);
      int end = g;
      while (end < s->n_grouped && s->facts[s->grouped[end]].entity == e->id) {
         end++;
      }
      e->grp_off = g;
      e->grp_n = end - g;
      g = end;
   }
   return SUCCESS;
}

/* =============================================================================
 * Selection
 * ============================================================================= */

typedef struct {
   store_t *s;
   int fpe;        /* facts per entity at most; 0: all */
   int *ent_order; /* entity indexes in the order sent */
   int n_ent;
   int *fact_order; /* fact indexes in the order sent */
   int n_fact;
   int *sum_order; /* summary indexes in the order sent */
   int n_sum;
   int rank_next;  /* next entity in s->rank not yet considered */
   int loose_next; /* next of s->loose */
} pick_t;

static bool linked(const ent_row_t *e) {
   return e->facts + e->rels > 0;
}

static void send_entity(pick_t *p, int idx) {
   p->s->ents[idx].sent = true;
   p->ent_order[p->n_ent++] = idx;
}

static void send_fact(pick_t *p, int idx) {
   p->s->facts[idx].sent = true;
   p->fact_order[p->n_fact++] = idx;
}

/* Entities in rank order while they have a link, up to @p budget; the number sent. */
static int take_entities(pick_t *p, int budget) {
   int taken = 0;
   while (taken < budget && p->rank_next < p->s->n_ents) {
      const int idx = p->s->rank[p->rank_next];
      if (!linked(&p->s->ents[idx]) && !p->s->ents[idx].self) {
         break;
      }
      send_entity(p, idx);
      p->rank_next++;
      taken++;
   }
   return taken;
}

/* The sent entities' facts, one each per round in the order they were sent,
 * up to @p budget; the number sent. */
static int take_facts_round_robin(pick_t *p, int budget) {
   int taken = 0;
   bool progress = true;
   while (taken < budget && progress) {
      progress = false;
      for (int k = 0; k < p->n_ent && taken < budget; k++) {
         ent_row_t *e = &p->s->ents[p->ent_order[k]];
         if (e->next >= e->grp_n || (p->fpe > 0 && e->next >= p->fpe)) {
            continue;
         }
         send_fact(p, p->s->grouped[e->grp_off + e->next]);
         e->next++;
         taken++;
         progress = true;
      }
   }
   return taken;
}

static int take_summaries(pick_t *p, int budget) {
   int taken = 0;
   while (taken < budget && p->n_sum < p->s->n_sums) {
      const int idx = p->s->sums_new[p->n_sum];
      p->s->sums[idx].sent = true;
      p->sum_order[p->n_sum++] = idx;
      taken++;
   }
   return taken;
}

static int take_loose_facts(pick_t *p, int budget) {
   int taken = 0;
   while (taken < budget && p->loose_next < p->s->n_loose) {
      send_fact(p, p->s->loose[p->loose_next++]);
      taken++;
   }
   return taken;
}

/* The entities left, linked or not, up to @p budget. */
static int take_remaining_entities(pick_t *p, int budget) {
   int taken = 0;
   while (taken < budget && p->rank_next < p->s->n_ents) {
      send_entity(p, p->s->rank[p->rank_next++]);
      taken++;
   }
   return taken;
}

static void select_nodes(pick_t *p, int limit) {
   const int share_e = limit * GRAPH_SHARE_ENTITIES_PCT / 100;
   const int share_f = limit * GRAPH_SHARE_FACTS_PCT / 100;
   const int share_s = limit * GRAPH_SHARE_SUMMARIES_PCT / 100;
   const int share_l = limit * GRAPH_SHARE_LOOSE_FACTS_PCT / 100;

   /* The user's own entity ranks first and is always sent. */
   int used = take_entities(p, share_e > 0 ? share_e : 1);
   int carry = share_e - used;
   carry = carry > 0 ? carry : 0;
   int got = take_facts_round_robin(p, share_f + carry);
   used += got;
   carry = share_f + carry - got;
   got = take_summaries(p, share_s + carry);
   used += got;
   carry = share_s + carry - got;
   got = take_loose_facts(p, share_l + carry);
   used += got;

   /* What is left of the budget: more entities with links (then their facts),
    * more facts, more summaries, then the entities nothing names. */
   int left = limit - used;
   left -= take_entities(p, left);
   left -= take_facts_round_robin(p, left);
   left -= take_loose_facts(p, left);
   left -= take_summaries(p, left);
   (void)take_remaining_entities(p, left);
}

/* =============================================================================
 * Similar pairs
 * ============================================================================= */

int memory_graph_nearest(const float *embs,
                         const float *norms,
                         int n,
                         int dims,
                         const bool *orphan,
                         int *partner_out) {
   if (n <= 0) {
      return SUCCESS;
   }
   if (!embs || !norms || !orphan || !partner_out || dims <= 0) {
      return FAILURE;
   }
   int64_t *ids = malloc((size_t)n * sizeof(*ids));
   if (!ids) {
      return FAILURE;
   }
   for (int i = 0; i < n; i++) {
      ids[i] = i; /* the scan reports indexes */
      partner_out[i] = -1;
   }
   for (int i = 0; i < n; i++) {
      if (!orphan[i] || norms[i] <= 0.0f) {
         continue;
      }
      int64_t hit[GRAPH_NEAREST_WANT];
      float score[GRAPH_NEAREST_WANT];
      int got = 0;
      if (memory_embeddings_band_neighbors_scan(ids, NULL, embs, norms, n, dims,
                                                embs + (size_t)i * (size_t)dims, norms[i],
                                                GRAPH_COSINE_FLOOR, GRAPH_COSINE_CEILING, NULL, 0,
                                                hit, score, GRAPH_NEAREST_WANT, &got,
                                                NULL) != MEMORY_DB_SUCCESS) {
         continue;
      }
      for (int k = 0; k < got; k++) {
         if (hit[k] != i) {
            partner_out[i] = (int)hit[k];
            break;
         }
      }
   }
   free(ids);
   return SUCCESS;
}

/* The sent summaries' vectors (@p ids), read from the database a page at a
 * time; scored afterwards with the lock released. */
static int summary_vectors(int user_id,
                           const int64_t *ids,
                           int n,
                           int dims,
                           float *embs,
                           float *norms) {
   for (int i = 0; i < n; i++) {
      norms[i] = 0.0f;
   }
   const size_t row = (size_t)dims * sizeof(float);
   int64_t page_ids[GRAPH_SUMMARY_VECTOR_PAGE];
   float page_norms[GRAPH_SUMMARY_VECTOR_PAGE];
   float *page = malloc(GRAPH_SUMMARY_VECTOR_PAGE * row);
   float *found = malloc((size_t)(n > 0 ? n : 1) * row);
   float *found_norms = malloc((size_t)(n > 0 ? n : 1) * sizeof(float));
   if (!page || !found || !found_norms) {
      free(page);
      free(found);
      free(found_norms);
      return FAILURE;
   }
   int64_t after = 0;
   int rc = SUCCESS;
   for (;;) {
      int got = 0;
      int rows = 0;
      AUTH_DB_LOCK_OR_RETURN((free(page), free(found), free(found_norms), FAILURE));
      sqlite3_stmt *st = NULL;
      if (sqlite3_prepare_v2(s_db.db,
                             "SELECT id, embedding FROM memory_summaries WHERE user_id = ?1 AND "
                             "id > ?2 AND embedding IS NOT NULL ORDER BY id LIMIT ?3",
                             -1, &st, NULL) != SQLITE_OK) {
         sqlite3_finalize(st);
         AUTH_DB_UNLOCK();
         rc = FAILURE;
         break;
      }
      sqlite3_bind_int(st, 1, user_id);
      sqlite3_bind_int64(st, 2, after);
      sqlite3_bind_int(st, 3, GRAPH_SUMMARY_VECTOR_PAGE);
      int step;
      while ((step = sqlite3_step(st)) == SQLITE_ROW) {
         rows++;
         after = sqlite3_column_int64(st, 0);
         const void *blob = sqlite3_column_blob(st, 1);
         if (blob && (size_t)sqlite3_column_bytes(st, 1) == row) {
            page_ids[got] = after;
            memcpy(page + (size_t)got * (size_t)dims, blob, row);
            got++;
         }
      }
      sqlite3_finalize(st);
      AUTH_DB_UNLOCK();
      if (step != SQLITE_DONE) {
         rc = FAILURE;
         break;
      }
      for (int k = 0; k < got; k++) {
         page_norms[k] = memory_embeddings_l2_norm(page + (size_t)k * (size_t)dims, dims);
      }
      /* Into the places the page fills, keeping what earlier pages found. */
      if (memory_embeddings_gather(page_ids, page, page_norms, got, dims, ids, n, found,
                                   found_norms) != SUCCESS) {
         rc = FAILURE;
         break;
      }
      for (int i = 0; i < n; i++) {
         if (found_norms[i] > 0.0f) {
            memcpy(embs + (size_t)i * (size_t)dims, found + (size_t)i * (size_t)dims, row);
            norms[i] = found_norms[i];
         }
      }
      if (rows < GRAPH_SUMMARY_VECTOR_PAGE) {
         break;
      }
   }
   free(page);
   free(found);
   free(found_norms);
   return rc;
}

static int cmp_i64_raw(const void *a, const void *b) {
   return cmp_i64(*(const int64_t *)a, *(const int64_t *)b);
}

/* Whether conversation @p conv holds two or more sent nodes (@p convs sorted). */
static bool has_sibling(const int64_t *convs, int n, int64_t conv) {
   if (conv <= 0 || n < 2) {
      return false;
   }
   const int64_t *hit = bsearch(&conv, convs, (size_t)n, sizeof(*convs), cmp_i64_raw);
   if (!hit) {
      return false;
   }
   return (hit > convs && hit[-1] == conv) || (hit + 1 < convs + n && hit[1] == conv);
}

static void add_pair(memory_graph_t *g,
                     memory_graph_kind_t ka,
                     int64_t a,
                     memory_graph_kind_t kb,
                     int64_t b) {
   memory_graph_pair_t *pr = &g->similar[g->n_similar++];
   pr->a.kind = ka;
   pr->a.id = a;
   pr->b.kind = kb;
   pr->b.id = b;
}

/* Pairs of one set of @p n nodes (kinds and ids parallel): each orphan with its
 * nearest, a pair found from both ends sent once. */
static void emit_pairs(memory_graph_t *g,
                       const memory_graph_kind_t *kinds,
                       const int64_t *node_ids,
                       const bool *orphan,
                       const int *partner,
                       int n) {
   for (int i = 0; i < n; i++) {
      const int j = partner[i];
      if (j < 0 || (orphan[j] && partner[j] == i && j < i)) {
         continue;
      }
      add_pair(g, kinds[i], node_ids[i], kinds[j], node_ids[j]);
   }
}

/* Nearest neighbours of one set: vectors fetched by @p fetch_* , then paired. */
typedef struct {
   int n;
   int dims;
   memory_graph_kind_t *kinds;
   int64_t *ids;
   bool *orphan;
   int *partner;
   float *embs;
   float *norms;
} pair_set_t;

static void pair_set_free(pair_set_t *ps) {
   free(ps->kinds);
   free(ps->ids);
   free(ps->orphan);
   free(ps->partner);
   free(ps->embs);
   free(ps->norms);
   memset(ps, 0, sizeof(*ps));
}

static int pair_set_alloc(pair_set_t *ps, int n, int dims) {
   memset(ps, 0, sizeof(*ps));
   ps->n = n;
   ps->dims = dims;
   const size_t m = (size_t)(n > 0 ? n : 1);
   ps->kinds = malloc(m * sizeof(*ps->kinds));
   ps->ids = malloc(m * sizeof(*ps->ids));
   ps->orphan = calloc(m, sizeof(*ps->orphan));
   ps->partner = malloc(m * sizeof(*ps->partner));
   ps->embs = malloc(m * (size_t)dims * sizeof(float));
   ps->norms = calloc(m, sizeof(float));
   return ps->kinds && ps->ids && ps->orphan && ps->partner && ps->embs && ps->norms ? SUCCESS
                                                                                     : FAILURE;
}

static bool any_set(const bool *v, int n) {
   for (int i = 0; i < n; i++) {
      if (v[i]) {
         return true;
      }
   }
   return false;
}

/* Facts and summaries compare with each other (one model, one space). */
static int pair_text_nodes(int user_id,
                           const store_t *s,
                           const pick_t *p,
                           memory_graph_t *g,
                           int dims) {
   pair_set_t ps;
   const int n = p->n_fact + p->n_sum;
   if (pair_set_alloc(&ps, n, dims) != SUCCESS) {
      pair_set_free(&ps);
      return FAILURE;
   }
   /* Conversations of the sent facts and summaries, sorted: a sibling shares one. */
   int64_t *convs = malloc((size_t)(n > 0 ? n : 1) * sizeof(*convs));
   bool *rel_fact = calloc((size_t)(s->n_facts > 0 ? s->n_facts : 1), sizeof(bool));
   if (!convs || !rel_fact) {
      free(convs);
      free(rel_fact);
      pair_set_free(&ps);
      return FAILURE;
   }
   int nc = 0;
   for (int k = 0; k < p->n_fact; k++) {
      const fact_row_t *f = &s->facts[p->fact_order[k]];
      ps.kinds[k] = MEMORY_GRAPH_FACT;
      ps.ids[k] = f->id;
      if (f->conv > 0) {
         convs[nc++] = f->conv;
      }
   }
   for (int k = 0; k < p->n_sum; k++) {
      const sum_row_t *m = &s->sums[p->sum_order[k]];
      ps.kinds[p->n_fact + k] = MEMORY_GRAPH_SUMMARY;
      ps.ids[p->n_fact + k] = m->id;
      if (m->conv > 0) {
         convs[nc++] = m->conv;
      }
   }
   if (nc > 1) {
      qsort(convs, (size_t)nc, sizeof(*convs), cmp_i64_raw);
   }
   for (int r = 0; r < g->n_relations; r++) {
      const fact_row_t *f = find_fact(s, g->relations[r].fact_id);
      if (f) {
         rel_fact[f - s->facts] = true;
      }
   }
   for (int k = 0; k < p->n_fact; k++) {
      const int idx = p->fact_order[k];
      const fact_row_t *f = &s->facts[idx];
      ps.orphan[k] = f->entity == 0 && !rel_fact[idx] && !has_sibling(convs, nc, f->conv);
   }
   for (int k = 0; k < p->n_sum; k++) {
      const sum_row_t *m = &s->sums[p->sum_order[k]];
      ps.orphan[p->n_fact + k] = !has_sibling(convs, nc, m->conv);
   }
   free(convs);
   free(rel_fact);

   int rc = SUCCESS;
   if (any_set(ps.orphan, n)) {
      if (memory_embeddings_fact_vectors(user_id, ps.ids, p->n_fact, dims, ps.embs, ps.norms) !=
              SUCCESS ||
          summary_vectors(user_id, ps.ids + p->n_fact, p->n_sum, dims,
                          ps.embs + (size_t)p->n_fact * (size_t)dims,
                          ps.norms + p->n_fact) != SUCCESS ||
          memory_graph_nearest(ps.embs, ps.norms, n, dims, ps.orphan, ps.partner) != SUCCESS) {
         rc = FAILURE;
      } else {
         emit_pairs(g, ps.kinds, ps.ids, ps.orphan, ps.partner, n);
      }
   }
   pair_set_free(&ps);
   return rc;
}

/* An entity id and its index in the graph's entities, sorted by id for lookups. */
typedef struct {
   int64_t id;
   int idx;
} id_index_t;

static int cmp_id_index(const void *a, const void *b) {
   return cmp_i64(((const id_index_t *)a)->id, ((const id_index_t *)b)->id);
}

/* @p id's index in @p order (@p n sorted), or -1. */
static int index_of(const id_index_t *order, int n, int64_t id) {
   const id_index_t probe = { .id = id };
   const id_index_t *hit = n > 0 ? bsearch(&probe, order, (size_t)n, sizeof(*order), cmp_id_index)
                                 : NULL;
   return hit ? hit->idx : -1;
}

/* Entities compare with entities only. */
static int pair_entities(int user_id, memory_graph_t *g, int dims) {
   pair_set_t ps;
   const int n = g->n_entities;
   if (pair_set_alloc(&ps, n, dims) != SUCCESS) {
      pair_set_free(&ps);
      return FAILURE;
   }
   for (int k = 0; k < n; k++) {
      ps.kinds[k] = MEMORY_GRAPH_ENTITY;
      ps.ids[k] = g->entities[k].id;
      ps.orphan[k] = g->entities[k].fact_n == 0;
   }
   /* An entity a sent relation touches is linked. */
   id_index_t *order = malloc((size_t)(n > 0 ? n : 1) * sizeof(*order));
   if (!order) {
      pair_set_free(&ps);
      return FAILURE;
   }
   for (int k = 0; k < n; k++) {
      order[k].id = ps.ids[k];
      order[k].idx = k;
   }
   qsort(order, (size_t)n, sizeof(*order), cmp_id_index);
   for (int r = 0; r < g->n_relations; r++) {
      const int a = index_of(order, n, g->relations[r].a);
      const int b = index_of(order, n, g->relations[r].b);
      if (a >= 0) {
         ps.orphan[a] = false;
      }
      if (b >= 0) {
         ps.orphan[b] = false;
      }
   }
   free(order);
   int rc = SUCCESS;
   if (any_set(ps.orphan, n)) {
      if (memory_embeddings_entity_vectors(user_id, ps.ids, n, dims, ps.embs, ps.norms) !=
              SUCCESS ||
          memory_graph_nearest(ps.embs, ps.norms, n, dims, ps.orphan, ps.partner) != SUCCESS) {
         rc = FAILURE;
      } else {
         emit_pairs(g, ps.kinds, ps.ids, ps.orphan, ps.partner, n);
      }
   }
   pair_set_free(&ps);
   return rc;
}

/* =============================================================================
 * Build
 * ============================================================================= */

int memory_graph_clamp_limit(int limit) {
   if (limit < MEMORY_GRAPH_LIMIT_MIN) {
      return MEMORY_GRAPH_LIMIT_MIN;
   }
   return limit > MEMORY_GRAPH_LIMIT_MAX ? MEMORY_GRAPH_LIMIT_MAX : limit;
}

void memory_graph_free(memory_graph_t *g) {
   if (!g) {
      return;
   }
   free(g->entities);
   free(g->entity_fact_ids);
   free(g->facts);
   free(g->relations);
   free(g->summaries);
   free(g->similar);
   memset(g, 0, sizeof(*g));
}

static int read_store(int user_id, store_t *s) {
   AUTH_DB_LOCK_OR_RETURN(FAILURE);
   int rc = read_entities_locked(user_id, s);
   if (rc == SUCCESS) {
      rc = read_facts_locked(user_id, s);
   }
   if (rc == SUCCESS) {
      rc = read_relations_locked(user_id, s);
   }
   if (rc == SUCCESS) {
      rc = read_summaries_locked(user_id, s);
   }
   AUTH_DB_UNLOCK();
   return rc;
}

/* The picked nodes, and the relations between them, into @p g. */
static int fill_graph(const store_t *s, const pick_t *p, memory_graph_t *g) {
   const size_t ne = (size_t)(p->n_ent > 0 ? p->n_ent : 1);
   const size_t nf = (size_t)(p->n_fact > 0 ? p->n_fact : 1);
   g->entities = calloc(ne, sizeof(*g->entities));
   g->entity_fact_ids = malloc(nf * sizeof(*g->entity_fact_ids));
   g->facts = malloc(nf * sizeof(*g->facts));
   g->summaries = malloc((size_t)(p->n_sum > 0 ? p->n_sum : 1) * sizeof(*g->summaries));
   g->relations = calloc((size_t)(s->n_rels > 0 ? s->n_rels : 1), sizeof(*g->relations));
   /* At most one pair per sent node. */
   g->similar = malloc((ne + nf + (size_t)p->n_sum) * sizeof(*g->similar));
   if (!g->entities || !g->entity_fact_ids || !g->facts || !g->summaries || !g->relations ||
       !g->similar) {
      return FAILURE;
   }
   int off = 0;
   for (int k = 0; k < p->n_ent; k++) {
      const ent_row_t *e = &s->ents[p->ent_order[k]];
      memory_graph_entity_t *o = &g->entities[g->n_entities++];
      o->id = e->id;
      memcpy(o->name, e->name, sizeof(o->name));
      memcpy(o->entity_type, e->type, sizeof(o->entity_type));
      o->self = e->self;
      o->fact_count = e->facts;
      o->fact_off = off;
      o->fact_n = e->next;
      for (int j = 0; j < e->next; j++) {
         g->entity_fact_ids[off++] = s->facts[s->grouped[e->grp_off + j]].id;
      }
   }
   for (int k = 0; k < p->n_fact; k++) {
      const fact_row_t *f = &s->facts[p->fact_order[k]];
      memory_graph_fact_t *o = &g->facts[g->n_facts++];
      o->id = f->id;
      o->conversation_id = f->conv;
      o->entity_id = f->entity;
   }
   for (int k = 0; k < p->n_sum; k++) {
      const sum_row_t *m = &s->sums[p->sum_order[k]];
      g->summaries[g->n_summaries].id = m->id;
      g->summaries[g->n_summaries].conversation_id = m->conv;
      g->n_summaries++;
   }
   for (int r = 0; r < s->n_rels; r++) {
      const rel_row_t *rr = &s->rels[r];
      const ent_row_t *a = find_entity(s, rr->a);
      const ent_row_t *b = rr->b > 0 ? find_entity(s, rr->b) : NULL;
      if (!a || !b || a == b || !a->sent || !b->sent) {
         continue;
      }
      const fact_row_t *f = find_fact(s, rr->fact);
      memory_graph_relation_t *o = &g->relations[g->n_relations++];
      o->id = rr->id;
      o->a = a->id;
      o->b = b->id;
      o->fact_id = f && f->sent ? f->id : 0;
      o->conversation_id = rr->conv;
   }
   g->truncated = p->n_ent < s->n_ents || p->n_fact < s->n_facts || p->n_sum < s->n_sums;
   return SUCCESS;
}

/* Called once a build has taken its version and before it reads the rows: a
 * no-op, which a test overrides to know when later requests miss this build. */
__attribute__((weak)) void memory_graph_build_started(void) {
}

int memory_graph_build(int user_id, int limit, int facts_per_entity, memory_graph_t *out) {
   if (!out) {
      return FAILURE;
   }
   memset(out, 0, sizeof(*out));
   if (user_id <= 0) {
      return FAILURE;
   }
   limit = memory_graph_clamp_limit(limit);
   if (facts_per_entity < 0) {
      facts_per_entity = MEMORY_GRAPH_FACTS_PER_ENTITY_DEFAULT;
   }

   store_t s = { 0 };
   pick_t p = { 0 };
   memory_graph_version(out->version, sizeof(out->version)); /* before the rows */
   memory_graph_build_started();
   int rc = read_store(user_id, &s);
   if (rc == SUCCESS) {
      rc = index_store(&s);
   }
   if (rc == SUCCESS) {
      p.s = &s;
      p.fpe = facts_per_entity;
      p.ent_order = malloc((size_t)(s.n_ents > 0 ? s.n_ents : 1) * sizeof(int));
      p.fact_order = malloc((size_t)(s.n_facts > 0 ? s.n_facts : 1) * sizeof(int));
      p.sum_order = malloc((size_t)(s.n_sums > 0 ? s.n_sums : 1) * sizeof(int));
      rc = p.ent_order && p.fact_order && p.sum_order ? SUCCESS : FAILURE;
   }
   if (rc == SUCCESS) {
      select_nodes(&p, limit);
      rc = fill_graph(&s, &p, out);
   }
   const int dims = rc == SUCCESS ? memory_embeddings_dims() : 0;
   if (dims > 0) {
      /* A failed pairing loses only the hints, not the graph. */
      if (pair_text_nodes(user_id, &s, &p, out, dims) != SUCCESS ||
          pair_entities(user_id, out, dims) != SUCCESS) {
         OLOG_WARNING("memory_graph: user %d: nearest neighbours left out", user_id);
      }
   }
   free(p.ent_order);
   free(p.fact_order);
   free(p.sum_order);
   store_free(&s);
   if (rc != SUCCESS) {
      memory_graph_free(out);
      OLOG_ERROR("memory_graph: user %d: couldn't read the graph", user_id);
   }
   return rc;
}

/* =============================================================================
 * Requests: one build per user at a time, its waiters answered from it
 * ============================================================================= */

typedef struct {
   int user_id; /* 0: free */
   memory_graph_deliver_fn deliver;
   memory_graph_waiter_t waiters[MEMORY_GRAPH_WAITERS_MAX];
   int n;
   int limit; /* the build running now */
   int fpe;
} graph_slot_t;

static pthread_mutex_t s_slots_mutex = PTHREAD_MUTEX_INITIALIZER;
static graph_slot_t s_slots[MEMORY_GRAPH_USERS_MAX];

static bool same_params(const memory_graph_waiter_t *w, int limit, int fpe) {
   return w->limit == limit && w->facts_per_entity == fpe;
}

static void *graph_worker(void *arg) {
   graph_slot_t *slot = (graph_slot_t *)arg;
   for (;;) {
      /* Only the requests here now get this build: one arriving later may be
       * the answer to a change this build's read can miss. */
      pthread_mutex_lock(&s_slots_mutex);
      const int user_id = slot->user_id;
      const int limit = slot->limit;
      const int fpe = slot->fpe;
      const int n_at_start = slot->n;
      const memory_graph_deliver_fn deliver = slot->deliver;
      pthread_mutex_unlock(&s_slots_mutex);

      memory_graph_t g;
      const int rc = memory_graph_build(user_id, limit, fpe, &g);

      memory_graph_waiter_t done[MEMORY_GRAPH_WAITERS_MAX];
      int n_done = 0;
      pthread_mutex_lock(&s_slots_mutex);
      int kept = 0;
      for (int i = 0; i < slot->n; i++) {
         if (i < n_at_start && same_params(&slot->waiters[i], limit, fpe)) {
            done[n_done++] = slot->waiters[i];
         } else {
            slot->waiters[kept++] = slot->waiters[i];
         }
      }
      slot->n = kept;
      const bool more = kept > 0;
      if (more) {
         /* One more build, for the newest's parameters. */
         slot->limit = slot->waiters[kept - 1].limit;
         slot->fpe = slot->waiters[kept - 1].facts_per_entity;
      } else {
         memset(slot, 0, sizeof(*slot));
      }
      pthread_mutex_unlock(&s_slots_mutex);

      deliver(user_id, rc == SUCCESS ? &g : NULL, done, n_done);
      memory_graph_free(&g);
      if (!more) {
         break;
      }
   }
   return NULL;
}

int memory_graph_submit(int user_id,
                        const memory_graph_waiter_t *w,
                        memory_graph_deliver_fn deliver) {
   if (user_id <= 0 || !w || !deliver) {
      return FAILURE;
   }
   memory_graph_waiter_t mine = *w;
   mine.limit = memory_graph_clamp_limit(mine.limit);
   if (mine.facts_per_entity < 0) {
      mine.facts_per_entity = MEMORY_GRAPH_FACTS_PER_ENTITY_DEFAULT;
   }
   mine.cookie[sizeof(mine.cookie) - 1] = '\0';

   pthread_mutex_lock(&s_slots_mutex);
   graph_slot_t *free_slot = NULL;
   for (int i = 0; i < MEMORY_GRAPH_USERS_MAX; i++) {
      graph_slot_t *slot = &s_slots[i];
      if (slot->user_id == user_id) {
         const int rc = slot->n < MEMORY_GRAPH_WAITERS_MAX ? SUCCESS : MEMORY_GRAPH_BUSY;
         if (rc == SUCCESS) {
            slot->waiters[slot->n++] = mine;
         }
         pthread_mutex_unlock(&s_slots_mutex);
         return rc;
      }
      if (!free_slot && slot->user_id == 0) {
         free_slot = slot;
      }
   }
   if (!free_slot) {
      pthread_mutex_unlock(&s_slots_mutex);
      return MEMORY_GRAPH_BUSY;
   }
   free_slot->user_id = user_id;
   free_slot->deliver = deliver;
   free_slot->waiters[0] = mine;
   free_slot->n = 1;
   free_slot->limit = mine.limit;
   free_slot->fpe = mine.facts_per_entity;
   pthread_mutex_unlock(&s_slots_mutex);

   pthread_t thread;
   pthread_attr_t attr;
   pthread_attr_init(&attr);
   pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
   const int err = pthread_create(&thread, &attr, graph_worker, free_slot);
   pthread_attr_destroy(&attr);
   if (err == 0) {
      return SUCCESS;
   }
   OLOG_ERROR("memory_graph: couldn't start a build for user %d (%d)", user_id, err);
   /* The caller answers its own request; any that joined meanwhile get a failure. */
   memory_graph_waiter_t joined[MEMORY_GRAPH_WAITERS_MAX];
   pthread_mutex_lock(&s_slots_mutex);
   const int n_joined = free_slot->n - 1;
   for (int i = 0; i < n_joined; i++) {
      joined[i] = free_slot->waiters[i + 1];
   }
   memset(free_slot, 0, sizeof(*free_slot));
   pthread_mutex_unlock(&s_slots_mutex);
   if (n_joined > 0) {
      deliver(user_id, NULL, joined, n_joined);
   }
   return FAILURE;
}
