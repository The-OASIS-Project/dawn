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
 * The memory import's writer for entities, summaries, relations and contacts:
 * each row matched against the user's store and, on commit, inserted, inside
 * the chunk's lock hold and transaction (memory_db_import.c).  Every id a row
 * is written with is a local id the import set (a row of this user it matched
 * or inserted), never an id the file gave.
 */

#define AUTH_DB_INTERNAL_ALLOWED
#define MEMORY_DB_IMPORT_INTERNAL_ALLOWED
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "auth/auth_db_internal.h"
#include "core/outside_kind.h"
#include "logging.h"
#include "memory/memory_db.h"
#include "memory/memory_db_import.h"
#include "memory/memory_db_import_internal.h"
#include "memory/memory_db_internal.h"
#include "memory/memory_embeddings.h"

/* The audit row's reason for an alias the import links (shown only by
 * dawn-admin's entity history, as the raw word). */
#define IMPORT_ALIAS_REASON "import"
/* The session a restored summary is stored under (it has no conversation). */
#define IMPORT_SUMMARY_SESSION "import"

static const char ENTITY_BY_NAME_SQL[] =
    "SELECT id, COALESCE(canonical_id, 0), is_user_self FROM memory_entities "
    "WHERE user_id = ?1 AND canonical_name = ?2";
/* An entity's photo given back: ?3 an image of the user's that still exists. */
static const char PHOTO_SQL[] =
    "UPDATE memory_entities SET photo_id = ?3 WHERE user_id = ?1 AND id = ?2 AND "
    "EXISTS (SELECT 1 FROM images WHERE id = ?3 AND user_id = ?1)";
static const char ENTITY_SELF_SQL[] =
    "SELECT id, COALESCE(canonical_id, 0), canonical_name, name FROM memory_entities "
    "WHERE user_id = ?1 AND is_user_self = 1 LIMIT 1";
/* ?3 the text as the file gives it, ?4 as an import stores it (the same
 * unless it was cut to fit): a summary stored whole, or by an earlier import. */
static const char SUMMARY_KNOWN_SQL[] =
    "SELECT 1 FROM memory_summaries WHERE user_id = ?1 AND created_at = ?2 AND "
    "(summary = ?3 OR summary = ?4)";
/* The relation key: ?2 subject, ?3 relation, ?4 object (0: none), ?5 literal ('': none). */
#define RELATION_KEY_SQL                                            \
   "user_id = ?1 AND subject_entity_id = ?2 AND relation = ?3 AND " \
   "COALESCE(object_entity_id, 0) = ?4 AND COALESCE(object_value, '') = ?5"
static const char RELATION_OPEN_SQL[] = "SELECT 1 FROM memory_relations WHERE " RELATION_KEY_SQL
                                        " AND valid_to IS NULL";
static const char RELATION_CLOSED_SQL[] =
    "SELECT COUNT(*) FROM memory_relations WHERE " RELATION_KEY_SQL
    " AND valid_to = ?6 AND COALESCE(valid_from, 0) = ?7";
/* The open rows of relation ?2 anywhere in alias class ?3 (its canonical row). */
static const char RELATION_CLASS_SQL[] =
    "SELECT COALESCE(r.object_entity_id, 0), COALESCE(r.object_value, ''), "
    "COALESCE(o.name, r.object_value, '') FROM memory_relations r "
    "LEFT JOIN memory_entities o ON o.id = r.object_entity_id "
    "WHERE r.user_id = ?1 AND r.relation = ?2 AND r.valid_to IS NULL AND r.subject_entity_id IN "
    "(SELECT id FROM memory_entities WHERE user_id = ?1 AND (id = ?3 OR canonical_id = ?3)) "
    "ORDER BY r.id";
static const char CONTACT_KNOWN_SQL[] =
    "SELECT 1 FROM contacts WHERE user_id = ?1 AND entity_id = ?2 AND field_type = ?3 AND "
    "lower(value) = lower(?4)";

/* Statement slots, prepared on first use. */
enum {
   ST_ENTITY_BY_NAME,
   ST_ENTITY_SELF,
   ST_SUMMARY_KNOWN,
   ST_RELATION_OPEN,
   ST_RELATION_CLOSED,
   ST_RELATION_CLASS,
   ST_CONTACT_KNOWN,
   ST_COUNT,
};

static const char *const k_sql[ST_COUNT] = {
   ENTITY_BY_NAME_SQL,  ENTITY_SELF_SQL,    SUMMARY_KNOWN_SQL, RELATION_OPEN_SQL,
   RELATION_CLOSED_SQL, RELATION_CLASS_SQL, CONTACT_KNOWN_SQL,
};

struct memory_db_import_graph {
   sqlite3_stmt *st[ST_COUNT];
};

/* Statement @p which, reset, with ?1 bound to @p user_id; NULL when it can't
 * be prepared (or out of memory). */
static sqlite3_stmt *stmt(memory_db_import_graph_t **g, int which, int user_id) {
   if (!*g) {
      *g = calloc(1, sizeof(**g));
      if (!*g) {
         return NULL;
      }
   }
   sqlite3_stmt **slot = &(*g)->st[which];
   if (!*slot && sqlite3_prepare_v2(s_db.db, k_sql[which], -1, slot, NULL) != SQLITE_OK) {
      OLOG_ERROR("memory_import: statement not prepared: %s", sqlite3_errmsg(s_db.db));
      *slot = NULL;
      return NULL;
   }
   sqlite3_reset(*slot);
   sqlite3_clear_bindings(*slot);
   sqlite3_bind_int(*slot, 1, user_id);
   return *slot;
}

void memory_db_import_graph_free(memory_db_import_graph_t *g) {
   if (!g) {
      return;
   }
   for (int i = 0; i < ST_COUNT; i++) {
      sqlite3_finalize(g->st[i]);
   }
   free(g);
}

/* A preview's row to be added: a local id that matches nothing here. */
static void preview_added(memory_db_import_row_t *row, int index) {
   row->local_id = -((int64_t)index + 1);
   row->outcome = MEMORY_IMPORT_ADDED;
}

static bool set_current(memory_db_import_row_t *row, const char *text) {
   free(row->current);
   row->current = strdup(text ? text : "");
   return row->current != NULL;
}

/* =============================================================================
 * Entities
 * ============================================================================= */

/* The user's entity with @p canonical: *id_out (0 for none), its class's
 * canonical row and whether it is the user's own.  false on a database error. */
static bool entity_by_name(memory_db_import_graph_t **g,
                           int user_id,
                           const char *canonical,
                           int64_t *id_out,
                           int64_t *root_out,
                           bool *self_out) {
   *id_out = 0;
   sqlite3_stmt *st = stmt(g, ST_ENTITY_BY_NAME, user_id);
   if (!st) {
      return false;
   }
   sqlite3_bind_text(st, 2, canonical, -1, SQLITE_STATIC);
   const int rc = sqlite3_step(st);
   if (rc == SQLITE_ROW) {
      *id_out = sqlite3_column_int64(st, 0);
      const int64_t canonical_id = sqlite3_column_int64(st, 1);
      *root_out = canonical_id > 0 ? canonical_id : *id_out;
      *self_out = sqlite3_column_int(st, 2) != 0;
   }
   sqlite3_reset(st);
   return rc == SQLITE_ROW || rc == SQLITE_DONE;
}

static bool insert_entity(int user_id, memory_db_import_row_t *row, bool *conflict) {
   const memory_db_import_entity_t *e = &row->entity;
   const memory_db_entity_insert_t insert = {
      .name = e->name,
      .entity_type = e->type,
      .canonical_name = e->canonical,
      .first_seen = e->first_seen,
      .last_seen = e->last_seen,
      .mention_count = e->mention_count,
      .is_user_self = e->is_self,
   };
   int64_t id = 0;
   if (memory_db_internal_entity_insert_locked(user_id, &insert, &id, conflict) !=
       MEMORY_DB_SUCCESS) {
      return false;
   }
   row->local_id = id;
   row->entity.root_id = id;
   if (e->photo && !*conflict) {
      /* Only an image of the user's that is still there. */
      sqlite3_stmt *st = NULL;
      if (sqlite3_prepare_v2(s_db.db, PHOTO_SQL, -1, &st, NULL) == SQLITE_OK) {
         sqlite3_bind_int(st, 1, user_id);
         sqlite3_bind_int64(st, 2, id);
         sqlite3_bind_text(st, 3, e->photo, -1, SQLITE_STATIC);
         (void)sqlite3_step(st);
      }
      sqlite3_finalize(st);
   }
   return true;
}

/* An entity matched by name (known), or added. */
static void decide_entity(memory_db_import_graph_t **g,
                          int user_id,
                          const memory_db_import_opts_t *o,
                          memory_db_import_row_t *row,
                          int index) {
   int64_t id = 0;
   int64_t root = 0;
   bool self = false;
   if (!o->assume_empty && !entity_by_name(g, user_id, row->entity.canonical, &id, &root, &self)) {
      row->outcome = MEMORY_IMPORT_FAILED;
      return;
   }
   if (id > 0) {
      row->local_id = id;
      row->entity.root_id = root;
      row->outcome = MEMORY_IMPORT_KNOWN;
      return;
   }
   if (!o->commit) {
      preview_added(row, index);
      row->entity.root_id = row->local_id;
      return;
   }
   bool conflict = false;
   row->outcome = !insert_entity(user_id, row, &conflict) || conflict ? MEMORY_IMPORT_FAILED
                                                                      : MEMORY_IMPORT_ADDED;
}

/* The file's "you": this store's own whatever its name (listed when the names
 * differ); with none here, the row of its name made the user's own
 * (promoted, listed), or a new one. */
static void decide_self(memory_db_import_graph_t **g,
                        int user_id,
                        const memory_db_import_opts_t *o,
                        memory_db_import_row_t *row,
                        int index) {
   memory_db_import_entity_t *e = &row->entity;
   sqlite3_stmt *st = o->assume_empty ? NULL : stmt(g, ST_ENTITY_SELF, user_id);
   if (!st && !o->assume_empty) {
      row->outcome = MEMORY_IMPORT_FAILED;
      return;
   }
   int rc = st ? sqlite3_step(st) : SQLITE_DONE;
   if (rc == SQLITE_ROW) {
      const int64_t id = sqlite3_column_int64(st, 0);
      const int64_t canonical_id = sqlite3_column_int64(st, 1);
      const char *canonical = (const char *)sqlite3_column_text(st, 2);
      const char *name = (const char *)sqlite3_column_text(st, 3);
      row->local_id = id;
      e->root_id = canonical_id > 0 ? canonical_id : id;
      row->outcome = MEMORY_IMPORT_KNOWN;
      if (!canonical || strcmp(canonical, e->canonical) != 0) {
         e->self_mapped = true;
         if (!set_current(row, name)) {
            row->outcome = MEMORY_IMPORT_FAILED;
         }
      }
      sqlite3_reset(st);
      return;
   }
   if (st) {
      sqlite3_reset(st);
   }
   if (rc != SQLITE_DONE) {
      row->outcome = MEMORY_IMPORT_FAILED;
      return;
   }

   int64_t id = 0;
   int64_t root = 0;
   bool self = false;
   if (!o->assume_empty && !entity_by_name(g, user_id, e->canonical, &id, &root, &self)) {
      row->outcome = MEMORY_IMPORT_FAILED;
      return;
   }
   if (id > 0) {
      row->local_id = id;
      e->root_id = root;
      row->outcome = MEMORY_IMPORT_KNOWN;
      /* An alias stays an alias: only a class's own row becomes the user's. */
      if (root == id) {
         e->self_promoted = !o->commit ||
                            memory_db_internal_entity_promote_self_locked(user_id, id) ==
                                MEMORY_DB_SUCCESS;
      }
      return;
   }
   if (!o->commit) {
      preview_added(row, index);
      e->root_id = row->local_id;
      return;
   }
   bool conflict = false;
   row->outcome = !insert_entity(user_id, row, &conflict) || conflict ? MEMORY_IMPORT_FAILED
                                                                      : MEMORY_IMPORT_ADDED;
}

/* =============================================================================
 * Summaries
 * ============================================================================= */

static void decide_summary(memory_db_import_graph_t **g,
                           int user_id,
                           const memory_db_import_opts_t *o,
                           memory_db_import_row_t *row,
                           int index) {
   const memory_db_import_summary_t *sm = &row->summary;
   sqlite3_stmt *st = o->assume_empty ? NULL : stmt(g, ST_SUMMARY_KNOWN, user_id);
   if (!st && !o->assume_empty) {
      row->outcome = MEMORY_IMPORT_FAILED;
      return;
   }
   int rc = SQLITE_DONE;
   if (st) {
      sqlite3_bind_int64(st, 2, row->created_at);
      sqlite3_bind_text(st, 3, sm->text_full ? sm->text_full : sm->text, -1, SQLITE_STATIC);
      sqlite3_bind_text(st, 4, sm->text, -1, SQLITE_STATIC);
      rc = sqlite3_step(st);
      sqlite3_reset(st);
   }
   if (rc == SQLITE_ROW) {
      row->outcome = MEMORY_IMPORT_KNOWN;
      return;
   }
   if (rc != SQLITE_DONE) {
      row->outcome = MEMORY_IMPORT_FAILED;
      return;
   }
   if (!o->commit) {
      preview_added(row, index);
      return;
   }
   const memory_provenance_t prov = { .origin = MEMORY_ORIGIN_IMPORT, .outside = row->outside };
   const memory_db_summary_insert_t insert = {
      .session_id = IMPORT_SUMMARY_SESSION,
      .summary = sm->text,
      .topics = sm->topics,
      .sentiment = sm->sentiment,
      .created_at = row->created_at,
      .message_count = sm->message_count,
      .duration_seconds = sm->duration_seconds,
      .consolidated = sm->consolidated,
      .prov = &prov,
   };
   int64_t id = 0;
   if (memory_db_internal_summary_insert_locked(user_id, &insert, &id) != MEMORY_DB_SUCCESS) {
      row->outcome = MEMORY_IMPORT_FAILED;
      return;
   }
   row->local_id = id;
   row->outcome = MEMORY_IMPORT_ADDED;
}

/* =============================================================================
 * Relations
 * ============================================================================= */

static void bind_key(sqlite3_stmt *st, const memory_db_import_relation_t *r) {
   sqlite3_bind_int64(st, 2, r->subject_id);
   sqlite3_bind_text(st, 3, r->relation, -1, SQLITE_STATIC);
   sqlite3_bind_int64(st, 4, r->value ? 0 : r->object_id);
   sqlite3_bind_text(st, 5, r->value ? r->value : "", -1, SQLITE_STATIC);
}

/* Whether the open row is here already: *known.  false on a database error. */
static bool open_known(memory_db_import_graph_t **g,
                       int user_id,
                       const memory_db_import_relation_t *r,
                       bool *known) {
   sqlite3_stmt *st = stmt(g, ST_RELATION_OPEN, user_id);
   if (!st) {
      return false;
   }
   bind_key(st, r);
   const int rc = sqlite3_step(st);
   sqlite3_reset(st);
   *known = rc == SQLITE_ROW;
   return rc == SQLITE_ROW || rc == SQLITE_DONE;
}

/* A one-at-a-time relation: an open row of it anywhere in the subject's alias
 * class.  The same object there: *known; another: *other (its value in the
 * row's current).  false on a database error or out of memory. */
static bool class_value(memory_db_import_graph_t **g,
                        int user_id,
                        memory_db_import_row_t *row,
                        bool *known,
                        bool *other) {
   const memory_db_import_relation_t *r = &row->relation;
   *known = false;
   *other = false;
   sqlite3_stmt *st = stmt(g, ST_RELATION_CLASS, user_id);
   if (!st) {
      return false;
   }
   sqlite3_bind_text(st, 2, r->relation, -1, SQLITE_STATIC);
   sqlite3_bind_int64(st, 3, r->root_id);
   int rc = SQLITE_DONE;
   bool ok = true;
   while (ok && !*known && (rc = sqlite3_step(st)) == SQLITE_ROW) {
      const int64_t object = sqlite3_column_int64(st, 0);
      const char *value = (const char *)sqlite3_column_text(st, 1);
      const bool same = r->value ? object == 0 && value && strcmp(value, r->value) == 0
                                 : object == r->object_id;
      if (same) {
         *known = true;
      } else if (!*other) {
         *other = true;
         ok = set_current(row, (const char *)sqlite3_column_text(st, 2));
      }
   }
   if (ok && !*known && rc != SQLITE_DONE) {
      ok = false;
   }
   sqlite3_reset(st);
   return ok;
}

/* The file's first open row of the relation in the class, already added:
 * the same value is known, another kept current (decided against it, so a
 * preview, which stored nothing, agrees with a commit, which stored it). */
static bool against_class_first(memory_db_import_row_t *row) {
   const memory_db_import_row_t *first = row->relation.class_first;
   if (!first || first->outcome != MEMORY_IMPORT_ADDED) {
      return false;
   }
   const memory_db_import_relation_t *a = &row->relation;
   const memory_db_import_relation_t *b = &first->relation;
   const bool same = a->value ? b->value && strcmp(a->value, b->value) == 0
                              : !b->value && a->object_id == b->object_id;
   if (same) {
      row->outcome = MEMORY_IMPORT_KNOWN;
   } else {
      row->outcome = set_current(row, b->value_text) ? MEMORY_IMPORT_KEPT_CURRENT
                                                     : MEMORY_IMPORT_FAILED;
   }
   return true;
}

/* An open row the file has earlier (the same subject, relation and object):
 * decided as that one was (added there: known here).  false when it is
 * decided on its own (the earlier one failed). */
static bool repeat_of_open(memory_db_import_row_t *row) {
   const memory_db_import_row_t *first = row->relation.key_first;
   if (!first) {
      return false;
   }
   switch (first->outcome) {
      case MEMORY_IMPORT_ADDED:
      case MEMORY_IMPORT_KNOWN:
         row->outcome = MEMORY_IMPORT_KNOWN;
         break;
      case MEMORY_IMPORT_KEPT_CURRENT:
         row->outcome = set_current(row, first->current) ? MEMORY_IMPORT_KEPT_CURRENT
                                                         : MEMORY_IMPORT_FAILED;
         break;
      default:
         return false;
   }
   row->repeat = true;
   row->local_id = first->local_id;
   return true;
}

static void insert_relation(int user_id, memory_db_import_row_t *row) {
   const memory_db_import_relation_t *r = &row->relation;
   const memory_db_relation_insert_t insert = {
      .subject_entity_id = r->subject_id,
      .relation = r->relation,
      .object_entity_id = r->value ? 0 : r->object_id,
      .object_value = r->value,
      .fact_id = r->fact_id > 0 ? r->fact_id : 0,
      .confidence = row->confidence,
      .created_at = row->created_at,
      .valid_from = r->valid_from,
      .valid_to = r->valid_to,
      .mention_count = r->mention_count,
      .closed_by_fact_id = r->closed_by_id > 0 ? r->closed_by_id : 0,
      .merged_from_fact_id = r->merged_from_fact_id > 0 ? r->merged_from_fact_id : 0,
      .outside = row->outside,
   };
   int64_t id = 0;
   bool conflict = false;
   if (memory_db_internal_relation_insert_locked(user_id, &insert, &id, &conflict) !=
       MEMORY_DB_SUCCESS) {
      row->outcome = MEMORY_IMPORT_FAILED;
      return;
   }
   row->local_id = id;
   row->outcome = conflict ? MEMORY_IMPORT_KNOWN : MEMORY_IMPORT_ADDED;
}

static void decide_relation(memory_db_import_graph_t **g,
                            int user_id,
                            const memory_db_import_opts_t *o,
                            memory_db_import_row_t *row,
                            int index) {
   const memory_db_import_relation_t *r = &row->relation;
   bool known = false;
   if (r->valid_to == 0 && repeat_of_open(row)) {
      return;
   }
   if (r->valid_to == 0) {
      bool other = false;
      if (!o->assume_empty &&
          (!open_known(g, user_id, r, &known) ||
           (!known && r->one_at_a_time && !class_value(g, user_id, row, &known, &other)))) {
         row->outcome = MEMORY_IMPORT_FAILED;
         return;
      }
      if (!known && other) {
         row->outcome = MEMORY_IMPORT_KEPT_CURRENT;
         return;
      }
      if (!known && r->one_at_a_time && against_class_first(row)) {
         return;
      }
   } else if (!o->assume_empty) {
      sqlite3_stmt *st = stmt(g, ST_RELATION_CLOSED, user_id);
      if (!st) {
         row->outcome = MEMORY_IMPORT_FAILED;
         return;
      }
      bind_key(st, r);
      sqlite3_bind_int64(st, 6, r->valid_to);
      sqlite3_bind_int64(st, 7, r->valid_from);
      const int rc = sqlite3_step(st);
      /* The store's copies before this row: as many as the file's earlier
       * ones (a commit stored them) or more makes it known. */
      known = rc == SQLITE_ROW && sqlite3_column_int64(st, 0) > r->ordinal;
      sqlite3_reset(st);
      if (rc != SQLITE_ROW) {
         row->outcome = MEMORY_IMPORT_FAILED;
         return;
      }
   }
   if (known) {
      row->outcome = MEMORY_IMPORT_KNOWN;
   } else if (!o->commit) {
      preview_added(row, index);
   } else {
      insert_relation(user_id, row);
   }
}

/* =============================================================================
 * Contacts
 * ============================================================================= */

static void decide_contact(memory_db_import_graph_t **g,
                           int user_id,
                           const memory_db_import_opts_t *o,
                           memory_db_import_row_t *row,
                           int index) {
   const memory_db_import_contact_t *c = &row->contact;
   const memory_db_import_row_t *entity = c->entity;
   if (!entity ||
       (entity->outcome != MEMORY_IMPORT_ADDED && entity->outcome != MEMORY_IMPORT_KNOWN) ||
       entity->local_id == 0) {
      row->outcome = MEMORY_IMPORT_DETACHED;
      return;
   }
   if (entity->local_id > 0 && !o->assume_empty) {
      sqlite3_stmt *st = stmt(g, ST_CONTACT_KNOWN, user_id);
      if (!st) {
         row->outcome = MEMORY_IMPORT_FAILED;
         return;
      }
      sqlite3_bind_int64(st, 2, entity->local_id);
      sqlite3_bind_text(st, 3, c->field_type, -1, SQLITE_STATIC);
      sqlite3_bind_text(st, 4, c->value, -1, SQLITE_STATIC);
      const int rc = sqlite3_step(st);
      sqlite3_reset(st);
      if (rc == SQLITE_ROW) {
         row->outcome = MEMORY_IMPORT_KNOWN;
         return;
      }
      if (rc != SQLITE_DONE) {
         row->outcome = MEMORY_IMPORT_FAILED;
         return;
      }
   }
   if (!o->commit) {
      preview_added(row, index);
      return;
   }
   row->outcome = contacts_add_locked(user_id, entity->local_id, c->field_type, c->value, c->label,
                                      row->created_at) == MEMORY_DB_SUCCESS
                      ? MEMORY_IMPORT_ADDED
                      : MEMORY_IMPORT_FAILED;
}

void memory_db_import_graph_row(memory_db_import_graph_t **g,
                                int user_id,
                                const memory_db_import_opts_t *opts,
                                memory_db_import_row_t *row,
                                int index) {
   switch (row->kind) {
      case MEMORY_IMPORT_ROW_ENTITY:
         if (row->entity.is_self) {
            decide_self(g, user_id, opts, row, index);
         } else {
            decide_entity(g, user_id, opts, row, index);
         }
         break;
      case MEMORY_IMPORT_ROW_SUMMARY:
         decide_summary(g, user_id, opts, row, index);
         break;
      case MEMORY_IMPORT_ROW_RELATION:
         decide_relation(g, user_id, opts, row, index);
         break;
      case MEMORY_IMPORT_ROW_CONTACT:
         decide_contact(g, user_id, opts, row, index);
         break;
      default:
         row->outcome = MEMORY_IMPORT_INVALID;
         break;
   }
}

/* =============================================================================
 * Alias links, and which entities are still here
 * ============================================================================= */

/* The links, inside the caller's transaction; how many were made (stopping
 * when a Replace's session lost its transaction). */
static int alias_links_locked(int user_id,
                              memory_db_import_session_t *session,
                              const int64_t (*pairs)[2],
                              int n,
                              bool as_stored,
                              bool *linked) {
   int done = 0;
   for (int i = 0; i < n && !memory_db_import_session_lost(session); i++) {
      if (pairs[i][0] <= 0 || pairs[i][1] <= 0 || pairs[i][0] == pairs[i][1]) {
         continue;
      }
      /* A refused link (its savepoint rolled back) is left out; the rest go on. */
      linked[i] = (as_stored
                       ? memory_db_internal_alias_link_as_stored_locked(
                             user_id, pairs[i][0], pairs[i][1], IMPORT_ALIAS_REASON)
                       : memory_db_internal_alias_link_locked(user_id, pairs[i][0], pairs[i][1],
                                                              IMPORT_ALIAS_REASON, -1.0f, NULL,
                                                              NULL)) == MEMORY_DB_SUCCESS;
      done += linked[i];
   }
   return done;
}

int memory_db_import_alias_links(int user_id,
                                 memory_db_import_session_t *session,
                                 const int64_t (*pairs)[2],
                                 int n,
                                 bool as_stored,
                                 bool *linked) {
   if (user_id <= 0 || !pairs || !linked || n < 0) {
      return MEMORY_DB_FAILURE;
   }
   memset(linked, 0, (size_t)n * sizeof(*linked));
   if (n == 0) {
      return MEMORY_DB_SUCCESS;
   }
   if (session) {
      (void)alias_links_locked(user_id, session, pairs, n, as_stored, linked);
      return memory_db_import_session_lost(session) ? MEMORY_DB_FAILURE : MEMORY_DB_SUCCESS;
   }
   AUTH_DB_LOCK_OR_FAIL();
   if (auth_db_txn_begin_locked("memory_import: alias links") != AUTH_DB_SUCCESS) {
      AUTH_DB_UNLOCK();
      return MEMORY_DB_FAILURE;
   }
   const int done = alias_links_locked(user_id, NULL, pairs, n, as_stored, linked);
   const int rc = auth_db_txn_end_locked(AUTH_DB_SUCCESS, "memory_import: alias links");
   AUTH_DB_UNLOCK();
   if (rc != AUTH_DB_SUCCESS) {
      memset(linked, 0, (size_t)n * sizeof(*linked));
      return MEMORY_DB_FAILURE;
   }
   if (done > 0) {
      memory_embeddings_invalidate_entity_cache_for_user(user_id);
   }
   return MEMORY_DB_SUCCESS;
}

/* Which of @p ids are still rows of the user's.  The lock is held. */
static bool entities_exist_locked(int user_id, const int64_t *ids, int n, bool *exists) {
   sqlite3_stmt *st = NULL;
   int rc = sqlite3_prepare_v2(s_db.db,
                               "SELECT 1 FROM memory_entities WHERE id = ?1 AND user_id = ?2", -1,
                               &st, NULL);
   for (int i = 0; rc == SQLITE_OK && i < n; i++) {
      sqlite3_reset(st);
      sqlite3_bind_int64(st, 1, ids[i]);
      sqlite3_bind_int(st, 2, user_id);
      const int step = sqlite3_step(st);
      exists[i] = step == SQLITE_ROW;
      if (step != SQLITE_ROW && step != SQLITE_DONE) {
         rc = step;
      }
   }
   sqlite3_finalize(st);
   return rc == SQLITE_OK;
}

int memory_db_import_remove_unused(int user_id,
                                   memory_db_import_session_t *session,
                                   const int64_t *ids,
                                   int n,
                                   bool *exists) {
   if (user_id <= 0 || n < 0 || (n > 0 && (!ids || !exists))) {
      return MEMORY_DB_FAILURE;
   }
   for (int i = 0; i < n; i++) {
      exists[i] = true;
   }
   if (n == 0) {
      return MEMORY_DB_SUCCESS;
   }
   if (memory_db_import_session_lost(session)) {
      return MEMORY_DB_FAILURE;
   }
   if (!session) {
      AUTH_DB_LOCK_OR_FAIL();
   }
   int deleted = 0;
   bool ok = memory_db_internal_entity_delete_orphans_locked(user_id, ids, n, &deleted) ==
             MEMORY_DB_SUCCESS;
   if (ok && deleted > 0 && !entities_exist_locked(user_id, ids, n, exists)) {
      for (int i = 0; i < n; i++) {
         exists[i] = true; /* not known which: none reported gone */
      }
      ok = false;
   }
   if (!session) {
      AUTH_DB_UNLOCK();
      if (deleted > 0) {
         memory_embeddings_invalidate_entity_cache_for_user(user_id);
      }
   }
   if (deleted > 0) {
      OLOG_INFO("memory_db: removed %d unnamed entities of user %d", deleted, user_id);
   }
   return ok ? MEMORY_DB_SUCCESS : MEMORY_DB_FAILURE;
}
