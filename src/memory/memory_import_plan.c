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
 * Memory import: planning in memory, before any write.  A version 2 file's
 * references (file ids into rows, facts ordered keepers first, the user's own
 * entity, alias links flattened), repeats within the file, the alias classes
 * once entities are decided, relations made ready once facts are, and a
 * preview's unused entities.
 */

#define MEMORY_IMPORT_INTERNAL_ALLOWED
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "core/outside_kind.h"
#include "memory/memory_db.h"
#include "memory/memory_import_internal.h"

/* =============================================================================
 * File ids
 * ============================================================================= */

typedef struct {
   int64_t id;
   int index;
} id_entry_t;

static int cmp_id(const void *a, const void *b) {
   const id_entry_t *x = a;
   const id_entry_t *y = b;
   if (x->id != y->id) {
      return x->id < y->id ? -1 : 1;
   }
   return (x->index > y->index) - (x->index < y->index);
}

/* The file ids of rows of @p kind, sorted (heap; *n its length); NULL when
 * out of memory. */
static id_entry_t *id_map(const memory_import_state_t *imp, memory_import_row_kind_t kind, int *n) {
   id_entry_t *map = malloc((size_t)(imp->n ? imp->n : 1) * sizeof(*map));
   *n = 0;
   if (!map) {
      return NULL;
   }
   for (int i = 0; i < imp->n; i++) {
      if (imp->rows[i].kind == kind && imp->extra[i].file_id > 0) {
         map[(*n)++] = (id_entry_t){ .id = imp->extra[i].file_id, .index = i };
      }
   }
   qsort(map, (size_t)*n, sizeof(*map), cmp_id);
   return map;
}

/* The row the file gave @p id (the first, when it gave it twice), or -1. */
static int id_find(const id_entry_t *map, int n, int64_t id) {
   int lo = 0;
   int hi = n;
   while (lo < hi) {
      const int mid = lo + (hi - lo) / 2;
      if (map[mid].id < id) {
         lo = mid + 1;
      } else {
         hi = mid;
      }
   }
   return id > 0 && lo < n && map[lo].id == id ? map[lo].index : -1;
}

/* A resolved reference (row index + 1) as the row, or NULL. */
static memory_db_import_row_t *ref_row(const memory_import_state_t *imp, int64_t ref) {
   return ref > 0 && ref <= imp->n ? &imp->rows[ref - 1] : NULL;
}

/* =============================================================================
 * Facts: keepers first
 * ============================================================================= */

/* The rows of @p kind: [*from, *to) (the parse keeps a kind's rows together). */
static void segment(const memory_import_state_t *imp,
                    memory_import_row_kind_t kind,
                    int *from,
                    int *to) {
   *from = 0;
   while (*from < imp->n && imp->rows[*from].kind != kind) {
      (*from)++;
   }
   *to = *from;
   while (*to < imp->n && imp->rows[*to].kind == kind) {
      (*to)++;
   }
}

/* A history fact whose superseded_by names no fact of the file, or closes a
 * cycle: invalid, and naming nothing. */
static void invalidate_history(memory_import_state_t *imp, int i) {
   imp->rows[i].outcome = MEMORY_IMPORT_INVALID;
   imp->extra[i].refs[MEMORY_IMPORT_REF_KEEPER] = 0;
}

/* Each fact's depth along superseded_by (0: current); a missing keeper or a
 * cycle makes the row invalid (depth 0).  false when out of memory. */
static bool fact_depths(memory_import_state_t *imp, int from, int to, int *depth) {
   int nmap = 0;
   id_entry_t *map = id_map(imp, MEMORY_IMPORT_ROW_FACT, &nmap);
   int *path = malloc((size_t)(to - from ? to - from : 1) * sizeof(*path));
   if (!map || !path) {
      free(map);
      free(path);
      return false;
   }
   enum {
      UNKNOWN = -1,
      VISITING = -2
   };
   for (int i = from; i < to; i++) {
      depth[i - from] = UNKNOWN;
   }
   for (int start = from; start < to; start++) {
      int len = 0;
      int cur = start;
      int top = -1; /* the walk's last row at depth 0 (path index), else -1 */
      while (depth[cur - from] == UNKNOWN) {
         depth[cur - from] = VISITING;
         path[len++] = cur;
         const int64_t ref = imp->extra[cur].refs[MEMORY_IMPORT_REF_KEEPER];
         const int next = ref > 0 ? id_find(map, nmap, ref) : -1;
         if (ref == 0 || next < 0) {
            /* Current; or naming no fact of the file, which makes it invalid. */
            if (ref > 0) {
               invalidate_history(imp, cur);
            }
            top = len - 1;
            break;
         }
         if (depth[next - from] == VISITING) {
            /* A cycle: every row on it is invalid; the rows before it sit on
             * its first. */
            int p = len - 1;
            while (p > 0 && path[p] != next) {
               p--;
            }
            for (int k = p; k < len; k++) {
               invalidate_history(imp, path[k]);
               depth[path[k] - from] = 0;
            }
            cur = next;
            len = p;
            break;
         }
         cur = next;
      }
      /* Unwind: each row one deeper than the row it names. */
      for (int k = len - 1; k >= 0; k--) {
         if (k == top && depth[path[k] - from] == VISITING) {
            depth[path[k] - from] = 0;
         } else {
            const int keeper = k + 1 < len ? path[k + 1] : cur;
            depth[path[k] - from] = depth[keeper - from] + 1;
         }
      }
   }
   free(map);
   free(path);
   return true;
}

typedef struct {
   int depth;
   int index;
} depth_key_t;

static int cmp_depth(const void *a, const void *b) {
   const depth_key_t *x = a;
   const depth_key_t *y = b;
   if (x->depth != y->depth) {
      return x->depth - y->depth;
   }
   return x->index - y->index;
}

/* Facts reordered keepers first (stably), so a keeper is decided before its
 * history.  false when out of memory. */
static bool order_facts(memory_import_state_t *imp) {
   int from = 0;
   int to = 0;
   segment(imp, MEMORY_IMPORT_ROW_FACT, &from, &to);
   const int n = to - from;
   if (n < 1) {
      return true;
   }
   int *depth = malloc((size_t)n * sizeof(*depth));
   depth_key_t *keys = malloc((size_t)n * sizeof(*keys));
   memory_db_import_row_t *rows = malloc((size_t)n * sizeof(*rows));
   memory_import_row_extra_t *extra = malloc((size_t)n * sizeof(*extra));
   bool ok = depth && keys && rows && extra && fact_depths(imp, from, to, depth);
   for (int k = 0; ok && k < n; k++) {
      if (depth[k] > MEMORY_CHAIN_DEPTH_MAX) {
         /* Deeper than the store walks a chain: refused, as are rows under it. */
         invalidate_history(imp, from + k);
      }
   }
   if (ok) {
      for (int k = 0; k < n; k++) {
         keys[k] = (depth_key_t){ .depth = depth[k], .index = from + k };
      }
      qsort(keys, (size_t)n, sizeof(*keys), cmp_depth);
      for (int k = 0; k < n; k++) {
         rows[k] = imp->rows[keys[k].index];
         extra[k] = imp->extra[keys[k].index];
      }
      memcpy(&imp->rows[from], rows, (size_t)n * sizeof(*rows));
      memcpy(&imp->extra[from], extra, (size_t)n * sizeof(*extra));
   }
   free(depth);
   free(keys);
   free(rows);
   free(extra);
   return ok;
}

/* =============================================================================
 * References
 * ============================================================================= */

/* The row @p ref names in @p map, as a resolved reference (index + 1, 0 for
 * none). */
static int64_t resolve(const id_entry_t *map, int n, int64_t ref) {
   const int i = id_find(map, n, ref);
   return i < 0 ? 0 : (int64_t)i + 1;
}

/* Whether entity row @p e is an alias in the file: its alias_of names
 * another entity of the file. */
static int64_t alias_ref(const memory_import_state_t *imp, int e) {
   const int64_t r = imp->extra[e].refs[MEMORY_IMPORT_REF_ALIAS];
   return r > 0 && r - 1 != e ? r : 0;
}

/* The user's own entity, @p self, is decided before any other row of its name
 * (the others are its repeats): the mark goes to the earliest of them. */
static void self_first_of_its_name(memory_import_state_t *imp, int self) {
   for (int j = 0; j < self; j++) {
      memory_db_import_row_t *row = &imp->rows[j];
      if (row->kind == MEMORY_IMPORT_ROW_ENTITY && row->outcome == MEMORY_IMPORT_PENDING &&
          strcmp(row->entity.canonical, imp->rows[self].entity.canonical) == 0) {
         imp->rows[self].entity.is_self = false;
         row->entity.is_self = true;
         imp->extra[j].refs[MEMORY_IMPORT_REF_ALIAS] = 0;
         return;
      }
   }
}

/* Whether entity row @p e's alias_of leads back to an alias it passed: a
 * cycle, which no row of it can be linked into. */
static bool alias_cycle(const memory_import_state_t *imp, int e) {
   int at = e;
   for (int steps = 0; steps <= imp->n; steps++) {
      const int64_t t = alias_ref(imp, at);
      if (t == 0) {
         return false;
      }
      at = (int)t - 1;
   }
   return true;
}

/* Entities: the first marked as the user is the user (its alias_of ignored,
 * but for a saved copy put back), in the user's own backup only (trust):
 * otherwise it is an entity like any other, kept for the report to say so;
 * alias_of flattened one level (deeper, or a cycle, leaves no link), or,
 * putting the saved copy back, as the store held it (a cycle leaves no link). */
static void resolve_entities(memory_import_state_t *imp, const id_entry_t *ents, int ne) {
   bool self_seen = false;
   int self = -1;
   for (int i = 0; i < imp->n; i++) {
      if (imp->rows[i].kind != MEMORY_IMPORT_ROW_ENTITY) {
         continue;
      }
      memory_import_row_extra_t *x = &imp->extra[i];
      x->refs[MEMORY_IMPORT_REF_ALIAS] = resolve(ents, ne, x->refs[MEMORY_IMPORT_REF_ALIAS]);
      if (imp->rows[i].entity.is_self) {
         if (self_seen) {
            imp->rows[i].entity.is_self = false;
         } else if (imp->rows[i].outcome == MEMORY_IMPORT_PENDING && !imp->trust) {
            self_seen = true;
            imp->untrusted_self = &imp->rows[i];
            imp->rows[i].entity.is_self = false;
         } else if (imp->rows[i].outcome == MEMORY_IMPORT_PENDING) {
            self_seen = true;
            self = i;
            if (!imp->as_stored) {
               /* A saved copy's keeps it: the user's entity merged into another. */
               x->refs[MEMORY_IMPORT_REF_ALIAS] = 0;
            }
         } else {
            imp->rows[i].entity.is_self = false;
         }
      }
   }
   if (self >= 0) {
      self_first_of_its_name(imp, self);
   }
   for (int i = 0; i < imp->n; i++) {
      if (imp->rows[i].kind != MEMORY_IMPORT_ROW_ENTITY) {
         continue;
      }
      const int64_t t = alias_ref(imp, i);
      if (t == 0) {
         continue;
      }
      int target = (int)t - 1;
      if (imp->as_stored) {
         imp->rows[i].entity.alias_of = alias_cycle(imp, i) ? NULL : &imp->rows[target];
         continue;
      }
      const int64_t t2 = alias_ref(imp, target);
      if (t2 > 0) {
         /* The target is an alias itself: to the one it names, unless that is
          * this row (a cycle) or an alias too (deeper). */
         target = (int)t2 - 1;
         if (target == i || alias_ref(imp, target) > 0) {
            continue;
         }
      }
      imp->rows[i].entity.alias_of = &imp->rows[target];
   }
}

static void resolve_facts(memory_import_state_t *imp,
                          const id_entry_t *ents,
                          int ne,
                          const id_entry_t *facts,
                          int nf) {
   for (int i = 0; i < imp->n; i++) {
      if (imp->rows[i].kind != MEMORY_IMPORT_ROW_FACT) {
         continue;
      }
      memory_db_import_fact_t *f = &imp->rows[i].fact;
      const memory_import_row_extra_t *x = &imp->extra[i];
      f->subject = ref_row(imp, resolve(ents, ne, x->refs[MEMORY_IMPORT_REF_SUBJECT]));
      f->keeper = ref_row(imp, resolve(facts, nf, x->refs[MEMORY_IMPORT_REF_KEEPER]));
      f->merged_from = ref_row(imp, resolve(facts, nf, x->refs[MEMORY_IMPORT_REF_MERGED]));
      if (f->merged_from == &imp->rows[i]) {
         f->merged_from = NULL;
      }
   }
}

/* Relations and contacts keep their references as rows (index + 1): an
 * entity the file hasn't detaches the row. */
static void resolve_graph(memory_import_state_t *imp,
                          const id_entry_t *ents,
                          int ne,
                          const id_entry_t *facts,
                          int nf) {
   for (int i = 0; i < imp->n; i++) {
      memory_db_import_row_t *row = &imp->rows[i];
      int64_t *refs = imp->extra[i].refs;
      if (row->kind == MEMORY_IMPORT_ROW_RELATION) {
         const int64_t object = refs[MEMORY_IMPORT_REF_OBJECT];
         refs[MEMORY_IMPORT_REF_SUBJECT] = resolve(ents, ne, refs[MEMORY_IMPORT_REF_SUBJECT]);
         refs[MEMORY_IMPORT_REF_OBJECT] = resolve(ents, ne, object);
         refs[MEMORY_IMPORT_REF_FACT] = resolve(facts, nf, refs[MEMORY_IMPORT_REF_FACT]);
         refs[MEMORY_IMPORT_REF_CLOSED] = resolve(facts, nf, refs[MEMORY_IMPORT_REF_CLOSED]);
         refs[MEMORY_IMPORT_REF_MERGED_FACT] = resolve(facts, nf,
                                                       refs[MEMORY_IMPORT_REF_MERGED_FACT]);
         if (row->outcome == MEMORY_IMPORT_PENDING &&
             (refs[MEMORY_IMPORT_REF_SUBJECT] == 0 ||
              (object > 0 && refs[MEMORY_IMPORT_REF_OBJECT] == 0))) {
            row->outcome = MEMORY_IMPORT_DETACHED;
         }
      } else if (row->kind == MEMORY_IMPORT_ROW_CONTACT) {
         refs[MEMORY_IMPORT_REF_ENTITY] = resolve(ents, ne, refs[MEMORY_IMPORT_REF_ENTITY]);
         row->contact.entity = ref_row(imp, refs[MEMORY_IMPORT_REF_ENTITY]);
         if (row->outcome == MEMORY_IMPORT_PENDING && !row->contact.entity) {
            row->outcome = MEMORY_IMPORT_DETACHED;
         }
      }
   }
}

bool memory_import_plan_refs(memory_import_state_t *imp) {
   if (!order_facts(imp)) {
      return false;
   }
   int ne = 0;
   int nf = 0;
   id_entry_t *ents = id_map(imp, MEMORY_IMPORT_ROW_ENTITY, &ne);
   id_entry_t *facts = id_map(imp, MEMORY_IMPORT_ROW_FACT, &nf);
   const bool ok = ents && facts;
   if (ok) {
      resolve_entities(imp, ents, ne);
      resolve_facts(imp, ents, ne, facts, nf);
      resolve_graph(imp, ents, ne, facts, nf);
   }
   free(ents);
   free(facts);
   return ok;
}

/* =============================================================================
 * Repeats within the file
 * ============================================================================= */

typedef struct {
   int group; /* the kind (and a history fact's level) */
   int64_t a;
   const char *s;
   const char *s2;
   int index;
} repeat_key_t;

static int cmp_str(const char *a, const char *b) {
   if (!a || !b) {
      return (a != NULL) - (b != NULL);
   }
   return strcmp(a, b);
}

static int cmp_key(const repeat_key_t *ka, const repeat_key_t *kb) {
   if (ka->group != kb->group) {
      return ka->group - kb->group;
   }
   if (ka->a != kb->a) {
      return ka->a < kb->a ? -1 : 1;
   }
   const int c = cmp_str(ka->s, kb->s);
   return c ? c : cmp_str(ka->s2, kb->s2);
}

static int cmp_repeat(const void *a, const void *b) {
   const int c = cmp_key(a, b);
   if (c) {
      return c;
   }
   const repeat_key_t *ka = a;
   const repeat_key_t *kb = b;
   return (ka->index > kb->index) - (ka->index < kb->index);
}

/* Each later key equal to an earlier one: its row is decided by the first. */
static void mark_equal(memory_import_state_t *imp, const repeat_key_t *keys, int m) {
   for (int k = 1; k < m; k++) {
      if (cmp_key(&keys[k], &keys[k - 1]) == 0) {
         const memory_db_import_row_t *prev = &imp->rows[keys[k - 1].index];
         imp->rows[keys[k].index].first = prev->first ? prev->first : prev;
      }
   }
}

static void mark_sorted(memory_import_state_t *imp, repeat_key_t *keys, int m) {
   qsort(keys, (size_t)m, sizeof(*keys), cmp_repeat);
   mark_equal(imp, keys, m);
}

/* @p add (sorted) merged into @p acc (sorted, *n long) through @p tmp; the
 * merged list is in *acc. */
static void merge_keys(repeat_key_t **acc,
                       int *n,
                       repeat_key_t **tmp,
                       const repeat_key_t *add,
                       int m) {
   int i = 0;
   int j = 0;
   int k = 0;
   while (i < *n || j < m) {
      const bool take_acc = j == m || (i < *n && cmp_repeat(&(*acc)[i], &add[j]) <= 0);
      (*tmp)[k++] = take_acc ? (*acc)[i++] : add[j++];
   }
   repeat_key_t *swap = *acc;
   *acc = *tmp;
   *tmp = swap;
   *n = k;
}

/* The row that decides @p row (its first, or itself), as an index. */
static int64_t rep_index(const memory_import_state_t *imp, const memory_db_import_row_t *row) {
   return (row->first ? row->first : row) - imp->rows;
}

enum {
   G_FACT,
   G_PREF,
   G_ENTITY,
   G_SUMMARY,
   G_CONTACT,
   G_HISTORY
};

/* A history fact's twin: the file's current fact with its text (the first of
 * them), which a commit finds stored before it.  Not the head of the row's own
 * chain: a value changed and changed back (jazz, rock, jazz) keeps its earlier
 * step.  @p keys are the first pass's, sorted: current facts by text. */
static void set_twins(memory_import_state_t *imp, const repeat_key_t *keys, int m) {
   for (int i = 0; i < imp->n; i++) {
      memory_db_import_row_t *row = &imp->rows[i];
      if (row->kind != MEMORY_IMPORT_ROW_FACT || !row->fact.keeper ||
          row->outcome != MEMORY_IMPORT_PENDING) {
         continue;
      }
      int lo = 0;
      int hi = m;
      while (lo < hi) { /* the first current fact key with this text */
         const int mid = lo + (hi - lo) / 2;
         const int c = keys[mid].group != G_FACT ? keys[mid].group - G_FACT
                                                 : strcmp(keys[mid].s, row->fact.fold);
         if (c < 0) {
            lo = mid + 1;
         } else {
            hi = mid;
         }
      }
      if (lo < m && keys[lo].group == G_FACT && strcmp(keys[lo].s, row->fact.fold) == 0) {
         const memory_db_import_row_t *twin = &imp->rows[keys[lo].index];
         twin = twin->first ? twin->first : twin;
         row->fact.twin = twin == memory_import_fact_root(row) ? NULL : twin;
      }
   }
}

/* A fact as a history row's keeper: the row a commit has stored for it (its
 * twin's when it has one), as an index. */
static int64_t fact_identity(const memory_import_state_t *imp, const memory_db_import_row_t *f) {
   return rep_index(imp, f->fact.twin ? f->fact.twin : f);
}

/* The key of a row the first pass marks (false: not this pass's). */
static bool first_pass_key(const memory_import_state_t *imp, int i, repeat_key_t *key) {
   const memory_db_import_row_t *row = &imp->rows[i];
   *key = (repeat_key_t){ .index = i };
   switch (row->kind) {
      case MEMORY_IMPORT_ROW_FACT:
         key->group = G_FACT;
         key->s = row->fact.fold;
         return !row->fact.keeper && !imp->as_stored;
      case MEMORY_IMPORT_ROW_PREFERENCE:
         key->group = G_PREF;
         key->s = row->pref.category;
         return true;
      case MEMORY_IMPORT_ROW_ENTITY:
         key->group = G_ENTITY;
         key->s = row->entity.canonical;
         return true;
      case MEMORY_IMPORT_ROW_SUMMARY:
         key->group = G_SUMMARY;
         key->a = row->created_at;
         key->s = row->summary.text;
         return !imp->as_stored;
      default:
         return false;
   }
}

bool memory_import_mark_repeats(memory_import_state_t *imp) {
   const size_t cap = (size_t)(imp->n ? imp->n : 1);
   repeat_key_t *keys = malloc(cap * sizeof(*keys));
   repeat_key_t *acc = malloc(cap * sizeof(*acc));
   repeat_key_t *tmp = malloc(cap * sizeof(*tmp));
   int *depth = malloc(cap * sizeof(*depth));
   if (!keys || !acc || !tmp || !depth) {
      free(keys);
      free(acc);
      free(tmp);
      free(depth);
      return false;
   }
   int m = 0;
   for (int i = 0; i < imp->n; i++) {
      if (imp->rows[i].outcome == MEMORY_IMPORT_PENDING && first_pass_key(imp, i, &keys[m])) {
         m++;
      }
   }
   mark_sorted(imp, keys, m);

   set_twins(imp, keys, m);

   /* History facts, level by level (a keeper's own repeat is known first):
    * the same text under the same keeper (a keeper's identity: the current
    * row of the file with its text, when it has one), compared with every
    * level so far (a twin makes rows of two levels hang from one keeper).
    * Putting the saved copy back, only the store's unique keys (an entity's
    * name, a preference's category) were keyed above, so no fact has a twin,
    * and no history is: its facts and summaries go in as it held them. */
   int max_depth = 0;
   for (int i = 0; i < imp->n && !imp->as_stored; i++) {
      const memory_db_import_row_t *row = &imp->rows[i];
      depth[i] = 0;
      if (row->kind == MEMORY_IMPORT_ROW_FACT && row->fact.keeper) {
         /* Keepers come first: theirs is known. */
         depth[i] = depth[row->fact.keeper - imp->rows] + 1;
         max_depth = depth[i] > max_depth ? depth[i] : max_depth;
      }
   }
   int na = 0;
   for (int d = 1; d <= max_depth; d++) {
      m = 0;
      for (int i = 0; i < imp->n; i++) {
         const memory_db_import_row_t *row = &imp->rows[i];
         if (depth[i] == d && row->outcome == MEMORY_IMPORT_PENDING) {
            keys[m++] = (repeat_key_t){ .group = G_HISTORY,
                                        .a = fact_identity(imp, row->fact.keeper),
                                        .s = row->fact.fold,
                                        .index = i };
         }
      }
      qsort(keys, (size_t)m, sizeof(*keys), cmp_repeat);
      merge_keys(&acc, &na, &tmp, keys, m);
      mark_equal(imp, acc, na);
   }

   free(keys);
   free(acc);
   free(tmp);
   free(depth);
   return true;
}

/* =============================================================================
 * Alias classes
 * ============================================================================= */

/* Whether a row came in (and has a local row to name). */
static bool came_in(const memory_db_import_row_t *row) {
   return (row->outcome == MEMORY_IMPORT_ADDED || row->outcome == MEMORY_IMPORT_KNOWN ||
           row->outcome == MEMORY_IMPORT_KEPT_CURRENT) &&
          row->local_id != 0;
}

int memory_import_alias_pairs(const memory_import_state_t *imp,
                              int from,
                              int to,
                              int64_t (*pairs)[2],
                              int *rows) {
   int n = 0;
   for (int i = from; i < to; i++) {
      const memory_db_import_row_t *row = &imp->rows[i];
      const memory_db_import_row_t *target = row->kind == MEMORY_IMPORT_ROW_ENTITY
                                                 ? row->entity.alias_of
                                                 : NULL;
      /* Only a row this import added: an entity here is never re-linked. */
      if (!target || row->repeat || row->outcome != MEMORY_IMPORT_ADDED || !came_in(target) ||
          target->local_id == row->local_id) {
         continue;
      }
      pairs[n][0] = row->local_id;
      pairs[n][1] = target->local_id;
      rows[n++] = i;
   }
   return n;
}

void memory_import_set_roots(memory_import_state_t *imp,
                             int from,
                             int to,
                             const int *rows,
                             const bool *linked,
                             int n) {
   for (int k = 0; k < n; k++) {
      memory_db_import_row_t *row = &imp->rows[rows[k]];
      if (linked[k]) {
         const memory_db_import_row_t *target = row->entity.alias_of;
         const memory_db_import_row_t *rep = target->first ? target->first : target;
         row->entity.root_id = rep->entity.root_id;
      }
   }
   for (int i = from; i < to; i++) {
      memory_db_import_row_t *row = &imp->rows[i];
      if (row->kind == MEMORY_IMPORT_ROW_ENTITY && row->first) {
         row->entity.root_id = row->first->entity.root_id;
      }
   }
}

/* =============================================================================
 * Relations
 * ============================================================================= */

/* A relation's fact: its local id, or 0; *outcome set when the fact decides
 * the relation (forgotten with it, or detached when the fact failed and an
 * import again would bring both). */
/* Whether @p fact, or a fact up its chain, names a forget record. */
static bool fact_forgets(const memory_db_import_row_t *fact) {
   for (int d = 0; fact && d <= MEMORY_CHAIN_DEPTH_MAX; d++, fact = fact->fact.keeper) {
      if (fact->fact.n_forget_ids > 0) {
         return true;
      }
   }
   return false;
}

/* Whether history fact @p fact was detached because a fact up its chain was
 * forgotten (the user's forget covers what hangs from it). */
static bool chain_forgotten(const memory_db_import_row_t *fact) {
   const memory_db_import_row_t *k = fact->fact.keeper;
   for (int d = 0; k && d <= MEMORY_CHAIN_DEPTH_MAX; d++, k = k->fact.keeper) {
      if (k->outcome == MEMORY_IMPORT_FORGOTTEN) {
         return true;
      }
   }
   return false;
}

static int64_t relation_fact(const memory_db_import_row_t *fact, memory_import_outcome_t *outcome) {
   if (!fact) {
      return 0;
   }
   if (fact->outcome == MEMORY_IMPORT_FORGOTTEN ||
       (fact->outcome == MEMORY_IMPORT_DETACHED && chain_forgotten(fact))) {
      *outcome = MEMORY_IMPORT_FORGOTTEN;
   } else if (fact->outcome == MEMORY_IMPORT_FAILED) {
      *outcome = MEMORY_IMPORT_DETACHED;
   }
   return came_in(fact) ? fact->local_id : 0; /* expired or invalid: none */
}

static bool entity_in(const memory_db_import_row_t *e) {
   return e && (e->outcome == MEMORY_IMPORT_ADDED || e->outcome == MEMORY_IMPORT_KNOWN) &&
          e->local_id != 0;
}

/* An entity that was in the store before the import (matched, not added). */
static bool in_store(const memory_db_import_row_t *e) {
   const memory_db_import_row_t *rep = e->first ? e->first : e;
   return rep->outcome == MEMORY_IMPORT_KNOWN;
}

/* Relation @p i's references as local ids; false when it is decided here. */
static bool resolve_relation(memory_import_state_t *imp, int i) {
   memory_db_import_row_t *row = &imp->rows[i];
   memory_import_row_extra_t *x = &imp->extra[i];
   memory_db_import_relation_t *r = &row->relation;
   const memory_db_import_row_t *subject = ref_row(imp, x->refs[MEMORY_IMPORT_REF_SUBJECT]);
   const memory_db_import_row_t *object = ref_row(imp, x->refs[MEMORY_IMPORT_REF_OBJECT]);
   if (!entity_in(subject) || (object && !entity_in(object))) {
      row->outcome = MEMORY_IMPORT_DETACHED;
      return false;
   }
   memory_import_outcome_t by_fact = MEMORY_IMPORT_PENDING;
   const memory_db_import_row_t *fact = ref_row(imp, x->refs[MEMORY_IMPORT_REF_FACT]);
   /* What the report shows of it, whatever its fact decides. */
   r->value_text = object ? object->entity.name : r->value;
   r->subject_name = subject->entity.name;
   r->forgotten_fact = fact && fact_forgets(fact);
   r->fact_id = relation_fact(fact, &by_fact);
   if (by_fact == MEMORY_IMPORT_PENDING && fact && !came_in(fact) && r->forgotten_fact &&
       !imp->opts->include_forgotten) {
      by_fact = MEMORY_IMPORT_FORGOTTEN; /* its fact expired or invalid, and forgotten */
   }
   if (by_fact != MEMORY_IMPORT_PENDING) {
      row->outcome = by_fact;
      return false;
   }
   memory_import_outcome_t ignored = MEMORY_IMPORT_PENDING;
   r->closed_by_id = relation_fact(ref_row(imp, x->refs[MEMORY_IMPORT_REF_CLOSED]), &ignored);
   r->merged_from_fact_id = relation_fact(ref_row(imp, x->refs[MEMORY_IMPORT_REF_MERGED_FACT]),
                                          &ignored);
   if (fact && imp->extra[fact - imp->rows].marked) {
      /* Its fact read like instructions: so does what was learned with it. */
      x->marked = true;
      if (!outside_is_tainted(row->outside)) {
         row->outside = OUTSIDE_DOCUMENT;
      }
   }
   r->subject_id = subject->local_id;
   r->object_id = object ? object->local_id : 0;
   r->root_id = subject->entity.root_id;
   r->names_existing = in_store(subject) || (object && in_store(object));
   return true;
}

typedef struct {
   const memory_db_import_relation_t *r;
   int index;
} rel_key_t;

/* The relation's key: subject, relation, object; a closed row's validity too. */
static int cmp_rel(const void *a, const void *b) {
   const rel_key_t *ka = a;
   const rel_key_t *kb = b;
   const memory_db_import_relation_t *x = ka->r;
   const memory_db_import_relation_t *y = kb->r;
   /* An open row's validity is not its key: the store keeps one open row. */
   const int64_t xs[] = { x->subject_id, x->value ? 0 : x->object_id, x->valid_to,
                          x->valid_to ? x->valid_from : 0 };
   const int64_t ys[] = { y->subject_id, y->value ? 0 : y->object_id, y->valid_to,
                          y->valid_to ? y->valid_from : 0 };
   int c = strcmp(x->relation, y->relation);
   for (size_t k = 0; !c && k < sizeof(xs) / sizeof(xs[0]); k++) {
      c = xs[k] != ys[k] ? (xs[k] < ys[k] ? -1 : 1) : 0;
   }
   if (!c) {
      c = strcmp(x->value ? x->value : "", y->value ? y->value : "");
   }
   return c ? c : ka->index - kb->index;
}

/* The one-at-a-time class key: the subject's class and the relation. */
static int cmp_class(const void *a, const void *b) {
   const rel_key_t *ka = a;
   const rel_key_t *kb = b;
   if (ka->r->root_id != kb->r->root_id) {
      return ka->r->root_id < kb->r->root_id ? -1 : 1;
   }
   const int c = strcmp(ka->r->relation, kb->r->relation);
   return c ? c : ka->index - kb->index;
}

bool memory_import_plan_relations(memory_import_state_t *imp, int from, int to) {
   rel_key_t *keys = malloc((size_t)(to - from ? to - from : 1) * sizeof(*keys));
   if (!keys) {
      return false;
   }
   int m = 0;
   for (int i = from; i < to; i++) {
      if (imp->rows[i].kind == MEMORY_IMPORT_ROW_RELATION &&
          imp->rows[i].outcome == MEMORY_IMPORT_PENDING && resolve_relation(imp, i)) {
         keys[m++] = (rel_key_t){ .r = &imp->rows[i].relation, .index = i };
      }
   }
   /* Ordinals: rows of the file before each with its key. */
   qsort(keys, (size_t)m, sizeof(*keys), cmp_rel);
   int run = 0; /* the first key of the run of equal ones */
   for (int k = 0; k < m; k++) {
      const bool same = k > 0 && cmp_rel(&(rel_key_t){ .r = keys[k - 1].r, .index = 0 },
                                         &(rel_key_t){ .r = keys[k].r, .index = 0 }) == 0;
      memory_db_import_relation_t *r = &imp->rows[keys[k].index].relation;
      run = same ? run : k;
      r->ordinal = same ? imp->rows[keys[k - 1].index].relation.ordinal + 1 : 0;
      r->key_first = same && r->valid_to == 0 ? &imp->rows[keys[run].index] : NULL;
   }

   /* One at a time: each open row after the class's first is decided against
    * it (not putting the saved copy back: the store held them all). */
   int c = 0;
   for (int k = 0; k < m && !imp->as_stored; k++) {
      if (keys[k].r->one_at_a_time && keys[k].r->valid_to == 0) {
         keys[c++] = keys[k];
      }
   }
   qsort(keys, (size_t)c, sizeof(*keys), cmp_class);
   for (int k = 1; k < c; k++) {
      const rel_key_t *a = &keys[k - 1];
      const rel_key_t *b = &keys[k];
      if (a->r->root_id == b->r->root_id && strcmp(a->r->relation, b->r->relation) == 0) {
         const memory_db_import_row_t *prev = &imp->rows[a->index];
         imp->rows[b->index].relation.class_first = prev->relation.class_first
                                                        ? prev->relation.class_first
                                                        : prev;
      }
   }
   free(keys);
   return true;
}

/* =============================================================================
 * Contacts
 * ============================================================================= */

bool memory_import_plan_contacts(memory_import_state_t *imp, int from, int to) {
   if (imp->as_stored) {
      return true; /* the saved copy's contacts as the store held them */
   }
   repeat_key_t *keys = malloc((size_t)(to - from ? to - from : 1) * sizeof(*keys));
   if (!keys) {
      return false;
   }
   int m = 0;
   for (int i = from; i < to; i++) {
      const memory_db_import_row_t *row = &imp->rows[i];
      /* By the local entity: two of the file's may be one here. */
      if (row->kind == MEMORY_IMPORT_ROW_CONTACT && row->outcome == MEMORY_IMPORT_PENDING &&
          entity_in(row->contact.entity)) {
         keys[m++] = (repeat_key_t){ .group = G_CONTACT,
                                     .a = row->contact.entity->local_id,
                                     .s = row->contact.field_type,
                                     .s2 = imp->extra[i].fold,
                                     .index = i };
      }
   }
   mark_sorted(imp, keys, m);
   free(keys);
   return true;
}

/* =============================================================================
 * Unused entities (a preview)
 * ============================================================================= */

static void name_entity(const memory_import_state_t *imp,
                        bool *named,
                        const memory_db_import_row_t *e) {
   if (e) {
      named[rep_index(imp, e)] = true;
   }
}

bool memory_import_predict_unused(memory_import_state_t *imp, const bool *kept) {
   bool *named = calloc((size_t)(imp->n ? imp->n : 1), sizeof(*named));
   if (!named) {
      return false;
   }
   for (int i = 0; i < imp->applied; i++) {
      const memory_db_import_row_t *row = &imp->rows[i];
      if (row->outcome != MEMORY_IMPORT_ADDED) {
         continue;
      }
      const int64_t *refs = imp->extra[i].refs;
      switch (row->kind) {
         case MEMORY_IMPORT_ROW_FACT:
            name_entity(imp, named, row->fact.subject);
            break;
         case MEMORY_IMPORT_ROW_RELATION:
            name_entity(imp, named, ref_row(imp, refs[MEMORY_IMPORT_REF_SUBJECT]));
            name_entity(imp, named, ref_row(imp, refs[MEMORY_IMPORT_REF_OBJECT]));
            break;
         case MEMORY_IMPORT_ROW_CONTACT:
            name_entity(imp, named, row->contact.entity);
            break;
         case MEMORY_IMPORT_ROW_ENTITY:
            /* An alias is never unused, nor what it names. */
            if (row->entity.alias_of && came_in(row->entity.alias_of) &&
                row->entity.alias_of->local_id != row->local_id) {
               named[i] = true;
               name_entity(imp, named, row->entity.alias_of);
            }
            break;
         default:
            break;
      }
   }
   for (int i = 0; i < imp->applied; i++) {
      memory_db_import_row_t *row = &imp->rows[i];
      if (row->kind == MEMORY_IMPORT_ROW_ENTITY && row->outcome == MEMORY_IMPORT_ADDED &&
          !row->repeat && !row->entity.is_self && !named[i] && !(kept && kept[i])) {
         row->outcome = MEMORY_IMPORT_UNUSED;
      }
   }
   free(named);
   return true;
}
