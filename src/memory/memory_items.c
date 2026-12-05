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
 * Memory items by id (memory_items.h).  Each id is one primary-key read, all
 * in one hold of the database lock; text is read from the column, so a long
 * fact or summary is sent whole (the fixed-size structs would cut it).
 */

#define AUTH_DB_INTERNAL_ALLOWED

#include "memory/memory_items.h"

#include <errno.h>
#include <json-c/json.h>
#include <sqlite3.h>
#include <stdlib.h>
#include <string.h>

#include "auth/auth_db_internal.h"
#include "dawn_error.h"
#include "logging.h"
#include "memory/memory_db.h"
#include "memory/memory_types.h"
#include "utils/string_utils.h"

/* "entity:12345" and the like: a prefix and an int64. */
#define ITEM_ID_MAX 40

static const struct {
   const char *prefix;
   memory_item_kind_t kind;
} k_prefixes[] = {
   { "entity:", MEMORY_ITEM_ENTITY },
   { "fact:", MEMORY_ITEM_FACT },
   { "summary:", MEMORY_ITEM_SUMMARY },
   { "relation:", MEMORY_ITEM_RELATION },
};
#define N_KINDS ((int)(sizeof(k_prefixes) / sizeof(k_prefixes[0])))

int memory_item_id_parse(const char *item_id, memory_item_kind_t *kind_out, int64_t *id_out) {
   if (!item_id || !kind_out || !id_out) {
      return FAILURE;
   }
   for (int k = 0; k < N_KINDS; k++) {
      const size_t len = strlen(k_prefixes[k].prefix);
      if (strncmp(item_id, k_prefixes[k].prefix, len) != 0) {
         continue;
      }
      const char *digits = item_id + len;
      if (*digits < '1' || *digits > '9') {
         return FAILURE; /* no sign, no space, no leading zero */
      }
      char *end = NULL;
      errno = 0;
      const long long v = strtoll(digits, &end, 10);
      if (errno != 0 || *end != '\0' || v <= 0) {
         return FAILURE;
      }
      *kind_out = k_prefixes[k].kind;
      *id_out = (int64_t)v;
      return SUCCESS;
   }
   return FAILURE;
}

/* =============================================================================
 * Reads: ?1 user, ?2 id; one row when the item is live and the user's.  Live
 * is what memory_graph.c's reads send: a change to one changes the other.
 * ============================================================================= */

/* A canonical entity; its mentions and seen range across its aliases, and
 * whether it is the user (an alias can carry is_user_self after a soft link). */
static const char *const k_entity_sql =
    "SELECT e.name, e.canonical_name, e.entity_type, "
    "e.is_user_self OR EXISTS (SELECT 1 FROM memory_entities a WHERE a.user_id = e.user_id "
    "AND a.canonical_id = e.id AND a.is_user_self = 1), "
    "COALESCE(e.mention_count, 0) + (SELECT COALESCE(SUM(a.mention_count), 0) FROM "
    "memory_entities a WHERE a.user_id = e.user_id AND a.canonical_id = e.id), "
    "MIN(e.first_seen, COALESCE((SELECT MIN(a.first_seen) FROM memory_entities a WHERE "
    "a.user_id = e.user_id AND a.canonical_id = e.id), e.first_seen)), "
    "MAX(COALESCE(e.last_seen, e.first_seen), COALESCE((SELECT MAX(COALESCE(a.last_seen, "
    "a.first_seen)) FROM memory_entities a WHERE a.user_id = e.user_id AND a.canonical_id = "
    "e.id), 0)), "
    "(SELECT COUNT(*) FROM memory_entities a WHERE a.user_id = e.user_id AND a.canonical_id = "
    "e.id) "
    "FROM memory_entities e WHERE e.user_id = ?1 AND e.id = ?2 AND e.canonical_id IS NULL";

/* A fact the Memory panel lists; its subject as the canonical entity. */
static const char *const k_fact_sql =
    "SELECT f.fact_text, COALESCE(f.confidence, 0), COALESCE(f.source, ''), f.created_at, "
    "COALESCE(f.last_accessed, 0), COALESCE(f.access_count, 0), "
    "COALESCE(f.source_conversation_id, 0), COALESCE(e.canonical_id, e.id, 0), "
    "COALESCE(f.note_doc_id, 0), f.origin, f.outside "
    "FROM memory_facts f LEFT JOIN memory_entities e ON e.id = f.subject_entity_id AND "
    "e.user_id = f.user_id WHERE f.user_id = ?1 AND f.id = ?2 AND " MEMORY_FACT_LISTED_SQL("f.",
                                                                                           "?3");

static const char *const k_summary_sql =
    "SELECT summary, COALESCE(topics, ''), created_at, COALESCE(message_count, 0), "
    "COALESCE(source_conversation_id, 0) FROM memory_summaries WHERE user_id = ?1 AND id = ?2";

/* An open relation between two distinct canonical entities; its fact when
 * that is listed. */
static const char *const k_relation_sql =
    "SELECT r.relation, COALESCE(a.canonical_id, a.id), COALESCE(b.canonical_id, b.id), "
    "COALESCE((SELECT f.id FROM memory_facts f WHERE f.id = r.fact_id AND f.user_id = r.user_id "
    "AND " MEMORY_FACT_LISTED_SQL(
        "f.",
        "?3") "), 0), "
              "COALESCE(r.confidence, 0), COALESCE(r.mention_count, 0), COALESCE(r.valid_from, 0) "
              "FROM memory_relations r "
              "JOIN memory_entities a ON a.id = r.subject_entity_id AND a.user_id = r.user_id "
              "JOIN memory_entities b ON b.id = r.object_entity_id AND b.user_id = r.user_id "
              "WHERE r.user_id = ?1 AND r.id = ?2 AND r.valid_to IS NULL "
              "AND COALESCE(a.canonical_id, a.id) <> COALESCE(b.canonical_id, b.id)";

static json_object *ref(const char *prefix, int64_t id) {
   char buf[ITEM_ID_MAX];
   snprintf(buf, sizeof(buf), "%s:%lld", prefix, (long long)id);
   return json_object_new_string(buf);
}

static const char *col_text(sqlite3_stmt *st, int col) {
   const char *t = (const char *)sqlite3_column_text(st, col);
   return t ? t : "";
}

static void add_str(json_object *o, const char *key, sqlite3_stmt *st, int col) {
   json_object_object_add(o, key, json_object_new_string(col_text(st, col)));
}

static void add_i64(json_object *o, const char *key, sqlite3_stmt *st, int col) {
   json_object_object_add(o, key, json_object_new_int64(sqlite3_column_int64(st, col)));
}

/* An id column that is 0 for none: added as an item id, or left out. */
static void add_ref(json_object *o,
                    const char *key,
                    const char *prefix,
                    sqlite3_stmt *st,
                    int col) {
   const int64_t id = sqlite3_column_int64(st, col);
   if (id > 0) {
      json_object_object_add(o, key, ref(prefix, id));
   }
}

static void add_conversation(json_object *o, sqlite3_stmt *st, int col) {
   const int64_t id = sqlite3_column_int64(st, col);
   if (id > 0) {
      json_object_object_add(o, "conversation_id", json_object_new_int64(id));
   }
}

static void entity_fields(json_object *o, sqlite3_stmt *st) {
   add_str(o, "name", st, 0);
   add_str(o, "canonical_name", st, 1);
   add_str(o, "entity_type", st, 2);
   json_object_object_add(o, "is_user_self", json_object_new_boolean(sqlite3_column_int(st, 3)));
   add_i64(o, "mention_count", st, 4);
   add_i64(o, "first_seen", st, 5);
   add_i64(o, "last_seen", st, 6);
   add_i64(o, "alias_count", st, 7);
}

static void fact_fields(json_object *o, sqlite3_stmt *st) {
   add_str(o, "fact_text", st, 0);
   json_object_object_add(o, "confidence", json_object_new_double(sqlite3_column_double(st, 1)));
   add_str(o, "source", st, 2);
   /* The panel's word for how it was learned, from the same columns. */
   memory_fact_t kind = { 0 };
   safe_strscpy(kind.source, col_text(st, 2));
   kind.note_doc_id = sqlite3_column_int64(st, 8);
   kind.origin = sqlite3_column_int(st, 9);
   kind.outside = sqlite3_column_int(st, 10);
   const char *learned = memory_fact_kind_word(&kind);
   if (learned) {
      json_object_object_add(o, "learned", json_object_new_string(learned));
   }
   add_i64(o, "created_at", st, 3);
   add_i64(o, "last_accessed", st, 4);
   add_i64(o, "access_count", st, 5);
   add_conversation(o, st, 6);
   add_ref(o, "subject", "entity", st, 7);
}

static void summary_fields(json_object *o, sqlite3_stmt *st) {
   add_str(o, "summary", st, 0);
   add_str(o, "topics", st, 1);
   add_i64(o, "created_at", st, 2);
   add_i64(o, "message_count", st, 3);
   add_conversation(o, st, 4);
}

static void relation_fields(json_object *o, sqlite3_stmt *st) {
   add_str(o, "relation", st, 0);
   json_object_object_add(o, "a", ref("entity", sqlite3_column_int64(st, 1)));
   json_object_object_add(o, "b", ref("entity", sqlite3_column_int64(st, 2)));
   add_ref(o, "fact_id", "fact", st, 3);
   json_object_object_add(o, "confidence", json_object_new_double(sqlite3_column_double(st, 4)));
   add_i64(o, "mention_count", st, 5);
   if (sqlite3_column_int64(st, 6) > 0) {
      add_i64(o, "valid_from", st, 6);
   }
}

static const struct {
   const char *word; /* the item's "kind" */
   void (*fields)(json_object *, sqlite3_stmt *);
} k_reads[] = {
   [MEMORY_ITEM_ENTITY] = { "entity", entity_fields },
   [MEMORY_ITEM_FACT] = { "fact", fact_fields },
   [MEMORY_ITEM_SUMMARY] = { "summary", summary_fields },
   [MEMORY_ITEM_RELATION] = { "relation", relation_fields },
};

static const char *read_sql(memory_item_kind_t kind) {
   switch (kind) {
      case MEMORY_ITEM_ENTITY:
         return k_entity_sql;
      case MEMORY_ITEM_FACT:
         return k_fact_sql;
      case MEMORY_ITEM_SUMMARY:
         return k_summary_sql;
      case MEMORY_ITEM_RELATION:
         return k_relation_sql;
   }
   return NULL;
}

/* Whether @p ids[0..n) already holds (kind, id). */
static int seen_before(const memory_item_kind_t *kinds,
                       const int64_t *ids,
                       int n,
                       memory_item_kind_t kind,
                       int64_t id) {
   for (int i = 0; i < n; i++) {
      if (kinds[i] == kind && ids[i] == id) {
         return 1;
      }
   }
   return 0;
}

/* One item's object, or NULL (not live, not the user's); FAILURE on a
 * database error. */
static int read_one_locked(sqlite3_stmt *st,
                           memory_item_kind_t kind,
                           const char *item_id,
                           json_object **obj_out) {
   *obj_out = NULL;
   const int rc = sqlite3_step(st);
   if (rc == SQLITE_ROW) {
      json_object *o = json_object_new_object();
      json_object_object_add(o, "item_id", json_object_new_string(item_id));
      json_object_object_add(o, "kind", json_object_new_string(k_reads[kind].word));
      k_reads[kind].fields(o, st);
      *obj_out = o;
   }
   sqlite3_reset(st);
   return rc == SQLITE_ROW || rc == SQLITE_DONE ? SUCCESS : FAILURE;
}

int memory_items_read(int user_id, const char *const *item_ids, int n, struct json_object **out) {
   if (!out || n < 0 || n > MEMORY_ITEMS_MAX || (n > 0 && !item_ids)) {
      return FAILURE;
   }
   *out = NULL;
   memory_item_kind_t kinds[MEMORY_ITEMS_MAX];
   int64_t ids[MEMORY_ITEMS_MAX];
   int idx[MEMORY_ITEMS_MAX]; /* the request's index of each id read */
   int count = 0;
   for (int i = 0; i < n; i++) {
      memory_item_kind_t kind;
      int64_t id;
      if (memory_item_id_parse(item_ids[i], &kind, &id) != SUCCESS ||
          seen_before(kinds, ids, count, kind, id)) {
         continue;
      }
      kinds[count] = kind;
      ids[count] = id;
      idx[count] = i;
      count++;
   }

   const int64_t cutoff = memory_db_fact_expiry_cutoff();
   sqlite3_stmt *stmts[N_KINDS] = { NULL };
   int rc = SUCCESS;

   AUTH_DB_LOCK_OR_RETURN(FAILURE);
   json_object *items = json_object_new_array_ext(count);
   for (int i = 0; i < count && rc == SUCCESS; i++) {
      sqlite3_stmt **st = &stmts[kinds[i]];
      if (!*st && sqlite3_prepare_v2(s_db.db, read_sql(kinds[i]), -1, st, NULL) != SQLITE_OK) {
         OLOG_ERROR("memory_items: prepare failed: %s", sqlite3_errmsg(s_db.db));
         rc = FAILURE;
         break;
      }
      sqlite3_bind_int(*st, 1, user_id);
      sqlite3_bind_int64(*st, 2, ids[i]);
      if (sqlite3_bind_parameter_count(*st) >= 3) {
         sqlite3_bind_int64(*st, 3, cutoff);
      }
      json_object *obj = NULL;
      rc = read_one_locked(*st, kinds[i], item_ids[idx[i]], &obj);
      if (obj) {
         json_object_array_add(items, obj);
      }
   }
   for (int k = 0; k < N_KINDS; k++) {
      sqlite3_finalize(stmts[k]);
   }
   AUTH_DB_UNLOCK();

   if (rc != SUCCESS) {
      json_object_put(items);
      return FAILURE;
   }
   *out = items;
   return SUCCESS;
}
