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
 * The memory export's reader: one hold of the database lock copies the
 * user's six memory tables into memory (texts in an arena, whole).  Which
 * history rows stay and which references point at rows left out is worked
 * out afterwards, with the lock released.
 */

#define AUTH_DB_INTERNAL_ALLOWED
#include "memory/memory_db_export.h"

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "auth/auth_db_internal.h"
#include "config/dawn_config.h"
#include "logging.h"
#include "memory/memory_db.h"

/* Arena chunk size; a longer text gets a chunk of its own. */
#define ARENA_CHUNK (64u * 1024u)
/* Seconds in a day (summary retention is set in days). */
#define SUMMARY_DAY_SECONDS 86400
/* First length of each list (it doubles as it fills). */
#define LIST_INITIAL 64

struct memory_export_arena {
   memory_export_arena_t *next;
   size_t used;
   size_t cap;
   char data[];
};

/* @p text copied into @p s's arena; NULL when out of memory. */
static const char *arena_copy(memory_export_snapshot_t *s, const char *text, size_t len) {
   memory_export_arena_t *a = s->arena;
   if (!a || a->cap - a->used < len + 1) {
      const size_t cap = len + 1 > ARENA_CHUNK ? len + 1 : ARENA_CHUNK;
      a = malloc(sizeof(*a) + cap);
      if (!a) {
         return NULL;
      }
      a->used = 0;
      a->cap = cap;
      if (s->arena && len + 1 > ARENA_CHUNK) {
         /* Behind the current chunk, which still has room for short texts. */
         a->next = s->arena->next;
         s->arena->next = a;
      } else {
         a->next = s->arena;
         s->arena = a;
      }
   }
   char *out = a->data + a->used;
   memcpy(out, text, len);
   out[len] = '\0';
   a->used += len + 1;
   return out;
}

/* Column @p k as a text in the arena.  NULL when the column is NULL and
 * @p keep_null, else "" for it.  *ok false when out of memory. */
static const char *col_text(memory_export_snapshot_t *s,
                            sqlite3_stmt *st,
                            int k,
                            bool keep_null,
                            bool *ok) {
   const unsigned char *t = sqlite3_column_text(st, k);
   if (!t) {
      if (keep_null) {
         return NULL;
      }
      t = (const unsigned char *)"";
   }
   const char *out = arena_copy(s, (const char *)t, (size_t)sqlite3_column_bytes(st, k));
   *ok = *ok && out;
   return out;
}

/* Room for one more of @p size bytes in *@p list (@p n used of *@p cap). */
static bool grow(void **list, int *cap, int n, size_t size) {
   if (n < *cap) {
      return true;
   }
   const int grown = *cap ? *cap * 2 : LIST_INITIAL;
   void *more = realloc(*list, (size_t)grown * size);
   if (!more) {
      return false;
   }
   *list = more;
   *cap = grown;
   return true;
}

/* Note glosses are left out, and every fact past the store's expiry guard
 * (MEMORY_FACT_LISTED_SQL's, for history too: the nightly prune removes an
 * expired row with what it replaced, and an import skips it); a superseded
 * fact is kept here and dropped later unless what replaced it is kept. */
static const char FACTS_SQL[] =
    "SELECT id, fact_text, confidence, COALESCE(source, ''), created_at, "
    "COALESCE(expires_at, 0), origin, outside, COALESCE(subject_entity_id, 0), "
    "COALESCE(superseded_by, 0), superseded_kind, COALESCE(superseded_at, 0), "
    "COALESCE(merged_from_id, 0) FROM memory_facts WHERE user_id = ?1 AND note_doc_id IS NULL "
    "AND (expires_at IS NULL OR expires_at >= ?2) ORDER BY id";
static const char PREFS_SQL[] =
    "SELECT category, value, confidence, COALESCE(source, ''), created_at, updated_at, "
    "COALESCE(reinforcement_count, 1), outside FROM memory_preferences WHERE user_id = ?1 "
    "ORDER BY category";
static const char SUMMARIES_SQL[] =
    "SELECT summary, topics, sentiment, created_at, COALESCE(message_count, 0), "
    "COALESCE(duration_seconds, 0), COALESCE(consolidated, 0), outside FROM memory_summaries "
    "WHERE user_id = ?1 AND created_at >= ?2 ORDER BY created_at, id";
static const char ENTITIES_SQL[] =
    "SELECT id, name, entity_type, first_seen, COALESCE(last_seen, 0), "
    "COALESCE(mention_count, 1), COALESCE(canonical_id, 0), is_user_self, photo_id "
    "FROM memory_entities "
    "WHERE user_id = ?1 ORDER BY id";
static const char RELATIONS_SQL[] =
    "SELECT subject_entity_id, relation, COALESCE(object_entity_id, 0), object_value, "
    "COALESCE(fact_id, 0), confidence, mention_count, created_at, COALESCE(valid_from, 0), "
    "COALESCE(valid_to, 0), COALESCE(closed_by_fact_id, 0), COALESCE(merged_from_fact_id, 0), "
    "outside FROM memory_relations WHERE user_id = ?1 ORDER BY id";
static const char CONTACTS_SQL[] = "SELECT entity_id, field_type, value, COALESCE(label, ''), "
                                   "created_at FROM contacts WHERE user_id = ?1 ORDER BY id";

static bool read_fact(memory_export_snapshot_t *s, sqlite3_stmt *st, int *cap) {
   if (!grow((void **)&s->facts, cap, s->fact_count, sizeof(*s->facts))) {
      return false;
   }
   bool ok = true;
   memory_export_fact_t *f = &s->facts[s->fact_count];
   f->id = sqlite3_column_int64(st, 0);
   f->text = col_text(s, st, 1, false, &ok);
   f->confidence = sqlite3_column_double(st, 2);
   f->source = col_text(s, st, 3, false, &ok);
   f->created_at = sqlite3_column_int64(st, 4);
   f->expires_at = sqlite3_column_int64(st, 5);
   f->origin = sqlite3_column_int(st, 6);
   f->outside = sqlite3_column_int(st, 7);
   f->subject = sqlite3_column_int64(st, 8);
   f->superseded_by = sqlite3_column_int64(st, 9);
   f->superseded_kind = sqlite3_column_int(st, 10);
   f->superseded_at = sqlite3_column_int64(st, 11);
   f->merged_from = sqlite3_column_int64(st, 12);
   s->fact_count += ok;
   return ok;
}

static bool read_pref(memory_export_snapshot_t *s, sqlite3_stmt *st, int *cap) {
   if (!grow((void **)&s->prefs, cap, s->pref_count, sizeof(*s->prefs))) {
      return false;
   }
   bool ok = true;
   memory_export_pref_t *p = &s->prefs[s->pref_count];
   p->category = col_text(s, st, 0, false, &ok);
   p->value = col_text(s, st, 1, false, &ok);
   p->confidence = sqlite3_column_double(st, 2);
   p->source = col_text(s, st, 3, false, &ok);
   p->created_at = sqlite3_column_int64(st, 4);
   p->updated_at = sqlite3_column_int64(st, 5);
   p->reinforcement_count = sqlite3_column_int(st, 6);
   p->outside = sqlite3_column_int(st, 7);
   s->pref_count += ok;
   return ok;
}

static bool read_summary(memory_export_snapshot_t *s, sqlite3_stmt *st, int *cap) {
   if (!grow((void **)&s->summaries, cap, s->summary_count, sizeof(*s->summaries))) {
      return false;
   }
   bool ok = true;
   memory_export_summary_t *m = &s->summaries[s->summary_count];
   m->summary = col_text(s, st, 0, false, &ok);
   m->topics = col_text(s, st, 1, true, &ok);
   m->sentiment = col_text(s, st, 2, true, &ok);
   m->created_at = sqlite3_column_int64(st, 3);
   m->message_count = sqlite3_column_int(st, 4);
   m->duration_seconds = sqlite3_column_int(st, 5);
   m->consolidated = sqlite3_column_int(st, 6);
   m->outside = sqlite3_column_int(st, 7);
   s->summary_count += ok;
   return ok;
}

static bool read_entity(memory_export_snapshot_t *s, sqlite3_stmt *st, int *cap) {
   if (!grow((void **)&s->entities, cap, s->entity_count, sizeof(*s->entities))) {
      return false;
   }
   bool ok = true;
   memory_export_entity_t *e = &s->entities[s->entity_count];
   e->id = sqlite3_column_int64(st, 0);
   e->name = col_text(s, st, 1, false, &ok);
   e->entity_type = col_text(s, st, 2, false, &ok);
   e->first_seen = sqlite3_column_int64(st, 3);
   e->last_seen = sqlite3_column_int64(st, 4);
   e->mention_count = sqlite3_column_int(st, 5);
   e->alias_of = sqlite3_column_int64(st, 6);
   e->is_user_self = sqlite3_column_int(st, 7);
   e->photo_id = col_text(s, st, 8, true, &ok);
   s->entity_count += ok;
   return ok;
}

static bool read_relation(memory_export_snapshot_t *s, sqlite3_stmt *st, int *cap) {
   if (!grow((void **)&s->relations, cap, s->relation_count, sizeof(*s->relations))) {
      return false;
   }
   bool ok = true;
   memory_export_relation_t *r = &s->relations[s->relation_count];
   r->subject = sqlite3_column_int64(st, 0);
   r->relation = col_text(s, st, 1, false, &ok);
   r->object = sqlite3_column_int64(st, 2);
   r->value = col_text(s, st, 3, true, &ok);
   r->fact = sqlite3_column_int64(st, 4);
   r->confidence = sqlite3_column_double(st, 5);
   r->mention_count = sqlite3_column_int(st, 6);
   r->created_at = sqlite3_column_int64(st, 7);
   r->valid_from = sqlite3_column_int64(st, 8);
   r->valid_to = sqlite3_column_int64(st, 9);
   r->closed_by = sqlite3_column_int64(st, 10);
   r->merged_from_fact = sqlite3_column_int64(st, 11);
   r->outside = sqlite3_column_int(st, 12);
   s->relation_count += ok;
   return ok;
}

static bool read_contact(memory_export_snapshot_t *s, sqlite3_stmt *st, int *cap) {
   if (!grow((void **)&s->contacts, cap, s->contact_count, sizeof(*s->contacts))) {
      return false;
   }
   bool ok = true;
   memory_export_contact_t *c = &s->contacts[s->contact_count];
   c->entity = sqlite3_column_int64(st, 0);
   c->field_type = col_text(s, st, 1, false, &ok);
   c->value = col_text(s, st, 2, false, &ok);
   c->label = col_text(s, st, 3, false, &ok);
   c->created_at = sqlite3_column_int64(st, 4);
   s->contact_count += ok;
   return ok;
}

typedef bool (*read_row_fn)(memory_export_snapshot_t *s, sqlite3_stmt *st, int *cap);

/* The oldest summary the store keeps: the nightly prune deletes older ones
 * (memory_db_prune_old_summaries) and an import skips them as too old. */
int64_t memory_db_export_summary_cutoff(void) {
   const int days = g_config.memory.summary_retention_days;
   return days > 0 ? (int64_t)time(NULL) - (int64_t)days * SUMMARY_DAY_SECONDS : 0;
}

/* Every row of @p sql for @p user_id (?2 @p cutoff, when used).  The database
 * lock is held. */
static bool read_table_locked(memory_export_snapshot_t *s,
                              const char *sql,
                              int user_id,
                              int64_t cutoff,
                              read_row_fn read_row) {
   sqlite3_stmt *st = NULL;
   int rc = sqlite3_prepare_v2(s_db.db, sql, -1, &st, NULL);
   if (rc == SQLITE_OK) {
      sqlite3_bind_int(st, 1, user_id);
      if (sqlite3_bind_parameter_count(st) >= 2) {
         sqlite3_bind_int64(st, 2, cutoff);
      }
   }
   int cap = 0;
   bool ok = true;
   while (ok && rc == SQLITE_OK && (rc = sqlite3_step(st)) == SQLITE_ROW) {
      ok = read_row(s, st, &cap);
      rc = SQLITE_OK;
   }
   sqlite3_finalize(st);
   return ok && rc == SQLITE_DONE;
}

/* The index of the fact (sorted by id) with @p id, or -1. */
static int fact_index(const memory_export_fact_t *facts, int n, int64_t id) {
   int lo = 0;
   int hi = n;
   while (lo < hi) {
      const int mid = lo + (hi - lo) / 2;
      if (facts[mid].id < id) {
         lo = mid + 1;
      } else {
         hi = mid;
      }
   }
   return lo < n && facts[lo].id == id ? lo : -1;
}

static bool entity_held(const memory_export_snapshot_t *s, int64_t id) {
   int lo = 0;
   int hi = s->entity_count;
   while (lo < hi) {
      const int mid = lo + (hi - lo) / 2;
      if (s->entities[mid].id < id) {
         lo = mid + 1;
      } else {
         hi = mid;
      }
   }
   return id > 0 && lo < s->entity_count && s->entities[lo].id == id;
}

enum {
   KEEP_UNKNOWN,
   KEEP_WALKING,
   KEEP_YES,
   KEEP_NO
};

/* Which facts (sorted by id) stay: a current one always, a history row when
 * the fact that replaced it stays.  A chain is walked to the first decided row
 * (a cycle, or a keeper not held, decides "no" for the whole walk). */
static bool decide_kept(const memory_export_fact_t *facts, int n, unsigned char *keep) {
   int *path = malloc((size_t)(n > 0 ? n : 1) * sizeof(int));
   if (!path) {
      return false;
   }
   for (int i = 0; i < n; i++) {
      int len = 0;
      int at = i;
      unsigned char verdict = KEEP_NO;
      while (at >= 0) {
         if (keep[at] == KEEP_YES || keep[at] == KEEP_NO) {
            verdict = keep[at];
            break;
         }
         if (keep[at] == KEEP_WALKING) {
            break; /* a cycle */
         }
         if (facts[at].superseded_by == 0) {
            verdict = KEEP_YES;
            path[len++] = at;
            break;
         }
         keep[at] = KEEP_WALKING;
         path[len++] = at;
         at = fact_index(facts, n, facts[at].superseded_by);
      }
      for (int k = 0; k < len; k++) {
         keep[path[k]] = verdict;
      }
   }
   free(path);
   return true;
}

/* Drop the facts not kept, name rows left out as none, and put the current
 * facts first (each part still by id). */
static bool settle_facts(memory_export_snapshot_t *s) {
   const int n = s->fact_count;
   unsigned char *keep = calloc((size_t)(n > 0 ? n : 1), 1);
   memory_export_fact_t *sorted = malloc((size_t)(n > 0 ? n : 1) * sizeof(*sorted));
   if (!keep || !sorted || !decide_kept(s->facts, n, keep)) {
      free(keep);
      free(sorted);
      return false;
   }
   int current = 0;
   int kept = 0;
   for (int i = 0; i < n; i++) {
      if (keep[i] == KEEP_YES) {
         kept++;
         current += s->facts[i].superseded_by == 0;
      }
   }
   int next_current = 0;
   int next_history = current;
   for (int i = 0; i < n; i++) {
      if (keep[i] != KEEP_YES) {
         continue;
      }
      memory_export_fact_t f = s->facts[i];
      if (f.merged_from > 0) {
         const int m = fact_index(s->facts, n, f.merged_from);
         f.merged_from = m >= 0 && keep[m] == KEEP_YES ? f.merged_from : 0;
      }
      if (!entity_held(s, f.subject)) {
         f.subject = 0;
      }
      sorted[f.superseded_by == 0 ? next_current++ : next_history++] = f;
   }
   free(keep);
   free(s->facts);
   s->facts = sorted;
   s->fact_count = kept;
   s->current_count = current;
   return true;
}

/* Whether @p id names a fact the snapshot holds (any order). */
static bool fact_held(const memory_export_snapshot_t *s, const int64_t *ids, int64_t id) {
   int lo = 0;
   int hi = s->fact_count;
   while (lo < hi) {
      const int mid = lo + (hi - lo) / 2;
      if (ids[mid] < id) {
         lo = mid + 1;
      } else {
         hi = mid;
      }
   }
   return id > 0 && lo < s->fact_count && ids[lo] == id;
}

static int cmp_id(const void *a, const void *b) {
   const int64_t x = *(const int64_t *)a;
   const int64_t y = *(const int64_t *)b;
   return (x > y) - (x < y);
}

/* References from relations, contacts and entities to rows left out: none. */
static bool settle_references(memory_export_snapshot_t *s) {
   int64_t *ids = malloc((size_t)(s->fact_count > 0 ? s->fact_count : 1) * sizeof(int64_t));
   if (!ids) {
      return false;
   }
   for (int i = 0; i < s->fact_count; i++) {
      ids[i] = s->facts[i].id;
   }
   qsort(ids, (size_t)s->fact_count, sizeof(int64_t), cmp_id);
   for (int i = 0; i < s->relation_count; i++) {
      memory_export_relation_t *r = &s->relations[i];
      r->subject = entity_held(s, r->subject) ? r->subject : 0;
      r->object = entity_held(s, r->object) ? r->object : 0;
      r->fact = fact_held(s, ids, r->fact) ? r->fact : 0;
      r->closed_by = fact_held(s, ids, r->closed_by) ? r->closed_by : 0;
      r->merged_from_fact = fact_held(s, ids, r->merged_from_fact) ? r->merged_from_fact : 0;
   }
   free(ids);
   for (int i = 0; i < s->contact_count; i++) {
      s->contacts[i].entity = entity_held(s, s->contacts[i].entity) ? s->contacts[i].entity : 0;
   }
   for (int i = 0; i < s->entity_count; i++) {
      memory_export_entity_t *e = &s->entities[i];
      e->alias_of = e->alias_of != e->id && entity_held(s, e->alias_of) ? e->alias_of : 0;
   }
   return true;
}

void memory_db_export_snapshot_free(memory_export_snapshot_t *s) {
   if (!s) {
      return;
   }
   free(s->entities);
   free(s->facts);
   free(s->prefs);
   free(s->summaries);
   free(s->relations);
   free(s->contacts);
   while (s->arena) {
      memory_export_arena_t *next = s->arena->next;
      free(s->arena);
      s->arena = next;
   }
   memset(s, 0, sizeof(*s));
}

/* The six tables read, facts past @p fact_cutoff (expires_at) left out.  The
 * lock is held. */
static bool read_all_locked(int user_id, memory_export_snapshot_t *out, int64_t fact_cutoff) {
   return read_table_locked(out, ENTITIES_SQL, user_id, 0, read_entity) &&
          read_table_locked(out, FACTS_SQL, user_id, fact_cutoff, read_fact) &&
          read_table_locked(out, PREFS_SQL, user_id, 0, read_pref) &&
          read_table_locked(out, SUMMARIES_SQL, user_id, memory_db_export_summary_cutoff(),
                            read_summary) &&
          read_table_locked(out, RELATIONS_SQL, user_id, 0, read_relation) &&
          read_table_locked(out, CONTACTS_SQL, user_id, 0, read_contact);
}

/* What was read, settled; on a failure *out is freed (empty). */
static int settle(int user_id, bool read, memory_export_snapshot_t *out) {
   if (!read || !settle_facts(out) || !settle_references(out)) {
      OLOG_ERROR("memory_db: reading user %d's memory to export failed", user_id);
      memory_db_export_snapshot_free(out);
      return MEMORY_DB_FAILURE;
   }
   return MEMORY_DB_SUCCESS;
}

int memory_db_export_snapshot(int user_id, memory_export_snapshot_t *out) {
   memset(out, 0, sizeof(*out));
   if (user_id <= 0) {
      return MEMORY_DB_FAILURE;
   }
   AUTH_DB_LOCK_OR_FAIL();
   const bool read = read_all_locked(user_id, out, memory_db_fact_expiry_cutoff());
   AUTH_DB_UNLOCK();
   return settle(user_id, read, out);
}

int memory_db_export_snapshot_locked(int user_id, memory_export_snapshot_t *out) {
   memset(out, 0, sizeof(*out));
   if (user_id <= 0) {
      return MEMORY_DB_FAILURE;
   }
   /* Every fact the store still holds, expired ones too (hidden, not yet
    * pruned): a Replace deletes them, so its copy keeps them. */
   return settle(user_id, read_all_locked(user_id, out, 0), out);
}
