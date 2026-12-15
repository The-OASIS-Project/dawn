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
 * Memory import: a version 2 DAWN memory file read into rows.  Its six lists
 * (entities, facts with their history, preferences, summaries, relations,
 * contacts) go in that order, each row bounded to the field limits and
 * filtered as it is read; the ids the file gives stay file ids here
 * (memory_import_plan.c turns them into rows).
 */

#define MEMORY_IMPORT_INTERNAL_ALLOWED
#include <ctype.h>
#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "config/dawn_config.h"
#include "memory/memory_candidates.h"
#include "memory/memory_db.h"
#include "memory/memory_db_entities.h"
#include "memory/memory_import_internal.h"

#define ERR_NOT_DAWN "This isn't a DAWN memory file."
#define ERR_TOO_MANY_ROWS_FMT "Too many rows; a memory file holds up to %d."

/* Seconds in a day (summary retention is set in days). */
#define DAY_SECONDS 86400

/* The lists of a version 2 file, in the order they are read and applied. */
enum {
   L_ENTITIES,
   L_FACTS,
   L_PREFS,
   L_SUMMARIES,
   L_RELATIONS,
   L_CONTACTS,
   L_COUNT
};
static const char *const k_lists[L_COUNT] = {
   "entities", "facts", "preferences", "summaries", "relations", "contacts",
};

/* A count from the file: @p key of @p item when it is an integer in
 * [@p least, INT_MAX], else @p fallback. */
static int json_count(json_object *item, const char *key, int least, int fallback) {
   json_object *v = NULL;
   if (!json_object_object_get_ex(item, key, &v) || !json_object_is_type(v, json_type_int)) {
      return fallback;
   }
   const int64_t n = json_object_get_int64(v);
   return n < least ? fallback : (n > INT_MAX ? INT_MAX : (int)n);
}

/* A time from the file: @p key of @p item when it is in (0, @p now], else 0. */
static int64_t json_time(json_object *item, const char *key, int64_t now) {
   const int64_t t = memory_import_json_int64(item, key);
   return t > 0 && t <= now ? t : 0;
}

static bool json_true(json_object *item, const char *key) {
   json_object *v = NULL;
   return json_object_object_get_ex(item, key, &v) && json_object_is_type(v, json_type_boolean) &&
          json_object_get_boolean(v);
}

/* A reference given but unusable (not a positive integer). */
#define REF_BAD (-1)

/* A file id (a row id of the store it came from): positive; 0 when the file
 * gives none (absent, null or 0); REF_BAD for anything else ("1", 1.0, -3). */
static int64_t json_ref(json_object *item, const char *key) {
   json_object *v = NULL;
   if (!json_object_object_get_ex(item, key, &v) || json_object_is_type(v, json_type_null)) {
      return 0;
   }
   if (!json_object_is_type(v, json_type_int)) {
      return REF_BAD;
   }
   const int64_t id = json_object_get_int64(v);
   return id > 0 ? id : (id == 0 ? 0 : REF_BAD);
}

/* Whether row @p x names anything with an unusable reference. */
static bool refs_bad(const memory_import_row_extra_t *x) {
   for (int k = 0; k < MEMORY_IMPORT_REFS_MAX; k++) {
      if (x->refs[k] == REF_BAD) {
         return true;
      }
   }
   return false;
}

/* A count the file gives: kept as written in the user's own backup (trust),
 * else 1, as a new row starts. */
static int file_count(const memory_import_state_t *imp, json_object *item, const char *key) {
   return imp->trust ? json_count(item, key, 1, 1) : 1;
}

/* Longest image id a saved copy's "photo" may hold (with the NUL). */
#define IMPORT_PHOTO_ID_MAX 64

static bool parse_entity(memory_import_state_t *imp, json_object *item, int64_t now) {
   int i = 0;
   if (!memory_import_add_row(imp, MEMORY_IMPORT_ROW_ENTITY, &i)) {
      return false;
   }
   memory_db_import_row_t *row = &imp->rows[i];
   memory_import_row_extra_t *x = &imp->extra[i];
   const char *name = json_object_is_type(item, json_type_object)
                          ? memory_import_json_str(item, "name")
                          : NULL;
   if (!name || !name[0]) {
      row->outcome = MEMORY_IMPORT_INVALID;
      return true;
   }
   x->file_id = json_ref(item, "id");
   x->refs[MEMORY_IMPORT_REF_ALIAS] = json_ref(item, "alias_of");
   x->text = memory_import_bounded_copy(name, memory_import_file_bound(imp, MEMORY_IMPORT_NAME_MAX),
                                        &x->shortened);
   char canonical[MEMORY_ENTITY_NAME_MAX];
   canonical[0] = '\0';
   if (x->text) {
      /* As extraction makes it, so a name matches the row extraction made. */
      memory_make_canonical_name(x->text, canonical, sizeof(canonical));
   }
   x->fold = canonical[0] ? strdup(canonical) : NULL;
   if (!x->text || !x->fold) {
      row->outcome = MEMORY_IMPORT_INVALID;
      return true;
   }
   memory_db_import_entity_t *e = &row->entity;
   e->name = x->text;
   e->canonical = x->fold;
   const char *type = memory_import_json_str(item, "entity_type");
   e->type = memory_candidates_entity_type(type);
   if (imp->as_stored && type && strcmp(type, e->type) != 0) {
      x->category = strdup(type); /* the saved copy's type as the store held it */
      if (!x->category) {
         return false;
      }
      e->type = x->category;
   }
   const int64_t first = json_time(item, "first_seen", now);
   const int64_t last = json_time(item, "last_seen", now);
   e->first_seen = first > 0 ? first : now;
   /* A saved copy's as the store held it: an entity an older conversation
    * mentioned again has a last_seen before its first_seen. */
   e->last_seen = last >= e->first_seen || (imp->as_stored && last > 0) ? last : e->first_seen;
   e->mention_count = file_count(imp, item, "mention_count");
   if (imp->trust) {
      /* The user's own backup, as stored: a row the store seeded (the user's
       * own entity) has no mention and was never seen. */
      e->mention_count = json_count(item, "mention_count", 0, 1);
      e->last_seen = last == 0 ? 0 : e->last_seen;
   }
   e->is_self = json_true(item, "is_user_self");
   /* The photo id only DAWN's own saved copy carries, read only when it is
    * put back: an image id of this install, of no meaning in another file. */
   const char *photo = imp->opts->from_saved ? memory_import_json_str(item, "photo") : NULL;
   if (photo && photo[0] && strlen(photo) < IMPORT_PHOTO_ID_MAX) {
      x->str2 = strdup(photo);
      e->photo = x->str2;
   }
   row->created_at = e->first_seen;
   if (refs_bad(x)) {
      row->outcome = MEMORY_IMPORT_INVALID;
   }
   return true;
}

static bool parse_fact(memory_import_state_t *imp, json_object *item, int64_t now) {
   int i = 0;
   if (!memory_import_parse_fact(imp, item, now, &i)) {
      return false;
   }
   memory_db_import_row_t *row = &imp->rows[i];
   memory_import_row_extra_t *x = &imp->extra[i];
   row->fact.old_cut = false; /* version 2 carries whole texts */
   if (!json_object_is_type(item, json_type_object)) {
      return true;
   }
   x->file_id = json_ref(item, "id");
   x->refs[MEMORY_IMPORT_REF_SUBJECT] = json_ref(item, "subject");
   x->refs[MEMORY_IMPORT_REF_KEEPER] = json_ref(item, "superseded_by");
   x->refs[MEMORY_IMPORT_REF_MERGED] = json_ref(item, "merged_from");
   const int kind = json_count(item, "superseded_kind", 0, MEMORY_SUPERSEDED_MERGED);
   row->fact.superseded_kind = kind == MEMORY_SUPERSEDED_REPLACED ? MEMORY_SUPERSEDED_REPLACED
                                                                  : MEMORY_SUPERSEDED_MERGED;
   row->fact.superseded_at = json_time(item, "superseded_at", now);
   if (refs_bad(x) && row->outcome == MEMORY_IMPORT_PENDING) {
      row->outcome = MEMORY_IMPORT_INVALID;
   }
   return true;
}

static bool parse_preference(memory_import_state_t *imp, json_object *item, int64_t now) {
   int i = 0;
   if (!memory_import_parse_preference(imp, item, now, &i)) {
      return false;
   }
   if (json_object_is_type(item, json_type_object)) {
      imp->rows[i].pref.updated_at = json_time(item, "updated_at", now);
      imp->rows[i].pref.reinforcement_count = file_count(imp, item, "reinforcement_count");
   }
   return true;
}

/* @p key of @p item bounded to @p size into *out (heap; NULL when absent).
 * false when out of memory. */
static bool bounded_field(memory_import_row_extra_t *x,
                          json_object *item,
                          const char *key,
                          size_t size,
                          char **out) {
   const char *v = memory_import_json_str(item, key);
   *out = v ? memory_import_bounded_copy(v, size, &x->shortened) : NULL;
   return !v || *out;
}

static bool parse_summary(memory_import_state_t *imp, json_object *item, int64_t now) {
   int i = 0;
   if (!memory_import_add_row(imp, MEMORY_IMPORT_ROW_SUMMARY, &i)) {
      return false;
   }
   memory_db_import_row_t *row = &imp->rows[i];
   memory_import_row_extra_t *x = &imp->extra[i];
   const char *text = json_object_is_type(item, json_type_object)
                          ? memory_import_json_str(item, "summary")
                          : NULL;
   /* Its time is half its key: one the file doesn't give can't be matched. */
   const int64_t created = text ? json_time(item, "created_at", now) : 0;
   if (!text || !text[0] || created == 0) {
      row->outcome = MEMORY_IMPORT_INVALID;
      return true;
   }
   memory_import_parse_common(imp, i, item, now);
   x->text = memory_import_bounded_copy(text,
                                        memory_import_file_bound(imp, MEMORY_IMPORT_SUMMARY_MAX),
                                        &x->shortened);
   if (x->shortened) {
      /* Also matched as given: the store keeps a summary whole. */
      x->fold_full = strdup(text);
      if (!x->fold_full) {
         return false;
      }
   }
   if (!x->text ||
       !bounded_field(x, item, "topics", memory_import_file_bound(imp, MEMORY_TOPICS_MAX),
                      &x->category) ||
       !bounded_field(x, item, "sentiment", memory_import_file_bound(imp, MEMORY_SENTIMENT_MAX),
                      &x->str2)) {
      return false;
   }
   memory_db_import_summary_t *sm = &row->summary;
   sm->text = x->text;
   sm->text_full = x->fold_full ? x->fold_full : x->text;
   sm->topics = x->category;
   sm->sentiment = x->str2;
   sm->message_count = json_count(item, "message_count", 0, 0);
   sm->duration_seconds = json_count(item, "duration_seconds", 0, 0);
   sm->consolidated = json_true(item, "consolidated");
   row->source = "import";
   /* The session-start block reads summaries as DAWN's own memory. */
   memory_import_filter_row(imp, i, x->text);
   if (x->category) {
      memory_import_filter_row(imp, i, x->category);
   }
   const int days = g_config.memory.summary_retention_days;
   if (days > 0 && row->created_at < now - (int64_t)days * DAY_SECONDS && !imp->as_stored) {
      /* The store would prune it (a saved copy's goes back as it was, and
       * the nightly prune takes it). */
      row->outcome = MEMORY_IMPORT_TOO_OLD;
   }
   return true;
}

static bool parse_relation(memory_import_state_t *imp, json_object *item, int64_t now) {
   int i = 0;
   if (!memory_import_add_row(imp, MEMORY_IMPORT_ROW_RELATION, &i)) {
      return false;
   }
   memory_db_import_row_t *row = &imp->rows[i];
   memory_import_row_extra_t *x = &imp->extra[i];
   const char *relation = json_object_is_type(item, json_type_object)
                              ? memory_import_json_str(item, "relation")
                              : NULL;
   const size_t rlen = relation ? strlen(relation) : 0;
   if (rlen == 0 || rlen >= MEMORY_RELATION_MAX) {
      row->outcome = MEMORY_IMPORT_INVALID;
      return true;
   }
   memory_import_parse_common(imp, i, item, now);
   x->refs[MEMORY_IMPORT_REF_SUBJECT] = json_ref(item, "subject");
   x->refs[MEMORY_IMPORT_REF_OBJECT] = json_ref(item, "object");
   x->refs[MEMORY_IMPORT_REF_FACT] = json_ref(item, "fact");
   x->refs[MEMORY_IMPORT_REF_CLOSED] = json_ref(item, "closed_by");
   x->refs[MEMORY_IMPORT_REF_MERGED_FACT] = json_ref(item, "merged_from_fact");
   bool cut = false; /* never: the length is checked above */
   x->category = memory_import_bounded_copy(relation, MEMORY_RELATION_MAX, &cut);
   if (!x->category) {
      return false;
   }
   memory_db_import_relation_t *r = &row->relation;
   r->relation = x->category;
   if (x->refs[MEMORY_IMPORT_REF_OBJECT] == 0) {
      if (!bounded_field(x, item, "value", memory_import_file_bound(imp, MEMORY_IMPORT_NAME_MAX),
                         &x->text)) {
         return false;
      }
      if (!x->text || !x->text[0]) {
         row->outcome = MEMORY_IMPORT_INVALID;
         return true;
      }
      r->value = x->text;
      /* A literal is free text the model reads, as a fact is. */
      memory_import_filter_row(imp, i, x->text);
   }
   const int64_t from = memory_import_json_int64(item, "valid_from");
   const int64_t to = memory_import_json_int64(item, "valid_to");
   r->valid_from = from > 0 ? from : 0;
   r->valid_to = to > 0 ? to : 0;
   r->mention_count = file_count(imp, item, "mention_count");
   r->one_at_a_time = memory_db_relation_is_one_at_a_time(r->relation);
   row->source = "import";
   if (refs_bad(x)) {
      row->outcome = MEMORY_IMPORT_DETACHED;
   }
   return true;
}

/* A contact field the store knows, as a literal; NULL for any other. */
static const char *contact_field(const char *field) {
   static const char *const k_fields[] = { "email", "phone", "address", NULL };
   for (int k = 0; field && k_fields[k]; k++) {
      if (strcmp(field, k_fields[k]) == 0) {
         return k_fields[k];
      }
   }
   return NULL;
}

static bool parse_contact(memory_import_state_t *imp, json_object *item, int64_t now) {
   int i = 0;
   if (!memory_import_add_row(imp, MEMORY_IMPORT_ROW_CONTACT, &i)) {
      return false;
   }
   memory_db_import_row_t *row = &imp->rows[i];
   memory_import_row_extra_t *x = &imp->extra[i];
   const bool is_obj = json_object_is_type(item, json_type_object);
   const char *raw_field = is_obj ? memory_import_json_str(item, "field_type") : NULL;
   const char *field = contact_field(raw_field);
   if (!field && imp->trust && raw_field && raw_field[0] &&
       strlen(raw_field) < MEMORY_IMPORT_CONTACT_FIELD_MAX) {
      /* The user's own backup: a field the model's save_contact stored (fax,
       * ...), kept as it is. */
      x->category = strdup(raw_field);
      if (!x->category) {
         return false;
      }
      field = x->category;
   }
   const char *value = is_obj ? memory_import_json_str(item, "value") : NULL;
   if (!field || !value || !value[0]) {
      row->outcome = MEMORY_IMPORT_INVALID;
      return true;
   }
   memory_import_parse_common(imp, i, item, now);
   x->refs[MEMORY_IMPORT_REF_ENTITY] = json_ref(item, "entity");
   x->text = memory_import_bounded_copy(
       value, memory_import_file_bound(imp, MEMORY_IMPORT_CONTACT_VALUE_MAX), &x->shortened);
   if (!x->text ||
       !bounded_field(x, item, "label",
                      memory_import_file_bound(imp, MEMORY_IMPORT_CONTACT_LABEL_MAX), &x->str2)) {
      return false;
   }
   /* Matched as the store matches it: SQL lower(), ASCII only. */
   x->fold = strdup(x->text);
   if (!x->fold) {
      return false;
   }
   for (char *c = x->fold; *c; c++) {
      *c = (char)tolower((unsigned char)*c);
   }
   row->contact.field_type = field;
   row->contact.value = x->text;
   row->contact.label = x->str2 ? x->str2 : "";
   row->source = "import";
   if (refs_bad(x)) {
      row->outcome = MEMORY_IMPORT_DETACHED;
   }
   return true;
}

typedef bool (*parse_fn_t)(memory_import_state_t *imp, json_object *item, int64_t now);

void memory_import_parse_v2(memory_import_state_t *imp, json_object *root, int64_t now) {
   static const parse_fn_t k_parse[L_COUNT] = {
      parse_entity, parse_fact, parse_preference, parse_summary, parse_relation, parse_contact,
   };
   json_object *lists[L_COUNT];
   bool bad = false;
   bool any = false;
   size_t rows = 0;
   for (int l = 0; l < L_COUNT; l++) {
      lists[l] = memory_import_json_list(root, k_lists[l], &bad);
      any = any || lists[l];
      rows += lists[l] ? json_object_array_length(lists[l]) : 0;
   }
   if (bad || !any) {
      memory_import_fail(imp, "not a DAWN file", ERR_NOT_DAWN);
      return;
   }
   /* The saved copy is DAWN's own, bounded by the bytes a copy may hold: a
    * store past the row cap that could be replaced can be put back. */
   if (rows > MEMORY_IMPORT_MAX_ROWS && !imp->as_stored) {
      memory_import_set_error_count(imp, "too many rows", ERR_TOO_MANY_ROWS_FMT,
                                    MEMORY_IMPORT_MAX_ROWS);
      return;
   }
   bool ok = true;
   for (int l = 0; ok && l < L_COUNT; l++) {
      const size_t n = lists[l] ? json_object_array_length(lists[l]) : 0;
      for (size_t k = 0; ok && k < n; k++) {
         ok = k_parse[l](imp, json_object_array_get_idx(lists[l], k), now);
      }
   }
   if (!ok) {
      memory_import_fail(imp, "out of memory", "Out of memory");
   }
}
