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
 * Memory import: the report of what became of every row (counts, the
 * attention lists, a sample of new facts) and the run's one log line.
 */

#define MEMORY_IMPORT_INTERNAL_ALLOWED
#include <stdio.h>

#include "core/outside_kind.h"
#include "logging.h"
#include "memory/memory_export.h"
#include "memory/memory_import_internal.h"

#define ERR_STOPPED_FMT "Stopped after %d of %d; import the file again to finish."

/* The report's name for each kind's counts (memory_import_row_kind_t order). */
static const char *const k_kind_key[MEMORY_IMPORT_ROW_KINDS] = {
   "facts", "preferences", "entities", "summaries", "relations", "contacts",
};
/* An attention item's kind (the same order). */
static const char *const k_kind_item[MEMORY_IMPORT_ROW_KINDS] = {
   "fact", "preference", "entity", "summary", "relation", "contact",
};
/* Room for ERR_STOPPED_FMT with two row counts. */
#define ERR_STOPPED_MAX 96

/* =============================================================================
 * The report
 * ============================================================================= */

static json_object *counts_json(const memory_import_counts_t *c) {
   json_object *o = json_object_new_object();
   json_object_object_add(o, "added", json_object_new_int(c->added));
   json_object_object_add(o, "known", json_object_new_int(c->known));
   json_object_object_add(o, "kept_current", json_object_new_int(c->kept_current));
   json_object_object_add(o, "forgotten", json_object_new_int(c->forgotten));
   json_object_object_add(o, "expired", json_object_new_int(c->expired));
   json_object_object_add(o, "shortened", json_object_new_int(c->shortened));
   json_object_object_add(o, "marked_outside", json_object_new_int(c->marked_outside));
   json_object_object_add(o, "invalid", json_object_new_int(c->invalid));
   json_object_object_add(o, "failed", json_object_new_int(c->failed));
   json_object_object_add(o, "detached", json_object_new_int(c->detached));
   json_object_object_add(o, "too_old", json_object_new_int(c->too_old));
   json_object_object_add(o, "unused", json_object_new_int(c->unused));
   return o;
}

static void count_row(memory_import_counts_t *c,
                      const memory_db_import_row_t *row,
                      const memory_import_row_extra_t *x) {
   switch (row->outcome) {
      case MEMORY_IMPORT_ADDED:
         c->added++;
         c->shortened += x->shortened;
         c->marked_outside += x->marked;
         break;
      case MEMORY_IMPORT_KNOWN:
         c->known++;
         break;
      case MEMORY_IMPORT_KEPT_CURRENT:
         c->kept_current++;
         break;
      case MEMORY_IMPORT_FORGOTTEN:
         c->forgotten++;
         break;
      case MEMORY_IMPORT_EXPIRED:
         c->expired++;
         break;
      case MEMORY_IMPORT_INVALID:
         c->invalid++;
         break;
      case MEMORY_IMPORT_FAILED:
         c->failed++;
         break;
      case MEMORY_IMPORT_DETACHED:
         c->detached++;
         break;
      case MEMORY_IMPORT_TOO_OLD:
         c->too_old++;
         break;
      case MEMORY_IMPORT_UNUSED:
         c->unused++;
         break;
      case MEMORY_IMPORT_PENDING:
         break;
   }
}

/* Append @p item to @p list while it has room (else drop it); *total counts
 * every one. */
static void list_add(json_object *list, int *total, json_object *item) {
   (*total)++;
   if (json_object_array_length(list) < MEMORY_IMPORT_LIST_MAX) {
      json_object_array_add(list, item);
   } else {
      json_object_put(item);
   }
}

static void add_str(json_object *o, const char *key, const char *val) {
   json_object_object_add(o, key, json_object_new_string(val ? val : ""));
}

/* What an attention item shows of @p row: its kind, its text, and what names
 * it (a preference's category, a relation's subject, a contact's entity). */
static json_object *row_item(const memory_db_import_row_t *row, const char *key, const char *val) {
   json_object *o = json_object_new_object();
   add_str(o, "kind", k_kind_item[row->kind]);
   const char *text = NULL;
   switch (row->kind) {
      case MEMORY_IMPORT_ROW_FACT:
         text = row->fact.text;
         break;
      case MEMORY_IMPORT_ROW_PREFERENCE:
         add_str(o, "category", row->pref.category);
         text = row->pref.value;
         break;
      case MEMORY_IMPORT_ROW_ENTITY:
         text = row->entity.name;
         break;
      case MEMORY_IMPORT_ROW_SUMMARY:
         text = row->summary.text;
         break;
      case MEMORY_IMPORT_ROW_RELATION:
         add_str(o, "subject", row->relation.subject_name);
         add_str(o, "relation", row->relation.relation);
         text = row->relation.value_text;
         break;
      case MEMORY_IMPORT_ROW_CONTACT:
         add_str(o, "entity", row->contact.entity ? row->contact.entity->entity.name : NULL);
         add_str(o, "field_type", row->contact.field_type);
         add_str(o, "label", row->contact.label);
         text = row->contact.value;
         break;
      default:
         break;
   }
   add_str(o, "text", text);
   if (key) {
      json_object_object_add(o, key, json_object_new_string(val ? val : ""));
   }
   return o;
}

/* A file's outside tag as the report words it (the client phrases it). */
static const char *tag_word(int outside) {
   static const char *const k_words[OUTSIDE_KIND_MAX + 1] = {
      [OUTSIDE_NONE] = "yours",
      [OUTSIDE_WEB] = "web",
      [OUTSIDE_EMAIL] = "email",
      [OUTSIDE_RESEARCH] = "research",
      [OUTSIDE_MESSAGING] = "messaging",
      [OUTSIDE_DOCUMENT] = "document",
      [OUTSIDE_MCP] = "mcp",
      [OUTSIDE_OTHER] = "other",
      [OUTSIDE_UNKNOWN] = "yours",
      [OUTSIDE_CALENDAR] = "calendar",
   };
   return outside >= 0 && outside <= OUTSIDE_KIND_MAX && k_words[outside] ? k_words[outside]
                                                                          : "other";
}

/* The attention lists, in the order the report has them. */
enum {
   L_KEPT_CURRENT,
   L_FORGOTTEN,
   L_MARKED_OUTSIDE,
   L_NEAR_DUPLICATES,
   L_NEW_PREFERENCES,
   L_NEW_CONTACTS,
   L_FLAGGED,
   L_NEW_SUMMARIES,
   L_EXISTING_LINKS,
   L_FORGOTTEN_LINKS,
   L_COUNT,
};
static const char *const k_list_names[L_COUNT] = {
   "kept_current", "forgotten", "marked_outside", "near_duplicates", "new_preferences",
   "new_contacts", "flagged",   "new_summaries",  "existing_links",  "forgotten_links",
};

typedef struct {
   json_object *list[L_COUNT];
   int total[L_COUNT];
   json_object *sample;
   json_object *self;
} import_lists_t;

/* An entity that was in the store before the import (matched, not added). */
static bool in_store(const memory_db_import_row_t *e) {
   const memory_db_import_row_t *rep = e && e->first ? e->first : e;
   return rep && rep->outcome == MEMORY_IMPORT_KNOWN;
}

static void list_item(import_lists_t *l, int which, json_object *item) {
   list_add(l->list[which], &l->total[which], item);
}

/* Where the file's "you" went: mapped to this store's, made of the row of its
 * name, added; or, the file not being the user's own backup, not applied. */
static void list_self(import_lists_t *l, const memory_import_state_t *imp) {
   const char *action = NULL;
   const memory_db_import_row_t *row = NULL;
   for (int i = 0; i < imp->applied && !action; i++) {
      row = &imp->rows[i];
      if (row->kind != MEMORY_IMPORT_ROW_ENTITY || !row->entity.is_self || row->repeat) {
         continue;
      }
      action = row->entity.self_mapped               ? "mapped"
               : row->entity.self_promoted           ? "promoted"
               : row->outcome == MEMORY_IMPORT_ADDED ? "added"
                                                     : NULL;
   }
   if (!action && imp->untrusted_self) {
      row = imp->untrusted_self;
      action = "not_applied";
   }
   if (!action) {
      return;
   }
   l->self = json_object_new_object();
   add_str(l->self, "action", action);
   add_str(l->self, "file_name", row->entity.name);
   add_str(l->self, "name", row->entity.self_mapped ? row->current : row->entity.name);
}

static void list_row(import_lists_t *l,
                     const memory_db_import_row_t *row,
                     const memory_import_row_extra_t *x) {
   if (row->repeat) {
      return; /* listed with its first */
   }
   const bool added = row->outcome == MEMORY_IMPORT_ADDED;
   if (row->outcome == MEMORY_IMPORT_KEPT_CURRENT) {
      list_item(l, L_KEPT_CURRENT, row_item(row, "current", row->current));
   } else if (row->outcome == MEMORY_IMPORT_KNOWN && row->kind == MEMORY_IMPORT_ROW_FACT &&
              row->fact.near) {
      list_item(l, L_NEAR_DUPLICATES, row_item(row, "matched", row->current));
   }
   if (row->kind == MEMORY_IMPORT_ROW_FACT && row->fact.n_forget_ids > 0 &&
       (added || row->outcome == MEMORY_IMPORT_FORGOTTEN)) {
      list_item(l, L_FORGOTTEN, row_item(row, NULL, NULL));
   }
   if (row->kind == MEMORY_IMPORT_ROW_RELATION && row->relation.forgotten_fact &&
       (added || row->outcome == MEMORY_IMPORT_FORGOTTEN)) {
      list_item(l, L_FORGOTTEN_LINKS, row_item(row, NULL, NULL));
   }
   if (!added) {
      return;
   }
   if (row->kind == MEMORY_IMPORT_ROW_PREFERENCE) {
      list_item(l, L_NEW_PREFERENCES, row_item(row, NULL, NULL));
   } else if (row->kind == MEMORY_IMPORT_ROW_SUMMARY) {
      /* Recent summaries open every conversation, as DAWN's own memory. */
      list_item(l, L_NEW_SUMMARIES, row_item(row, NULL, NULL));
   } else if (row->kind == MEMORY_IMPORT_ROW_RELATION && row->relation.names_existing) {
      list_item(l, L_EXISTING_LINKS, row_item(row, NULL, NULL));
   }
   if (x->marked) {
      list_item(l, L_MARKED_OUTSIDE, row_item(row, NULL, NULL));
   }
   if (x->flagged) {
      list_item(l, L_FLAGGED, row_item(row, "file_tag", tag_word(x->file_outside)));
   }
   if (row->kind == MEMORY_IMPORT_ROW_FACT &&
       json_object_array_length(l->sample) < MEMORY_IMPORT_SAMPLE_MAX) {
      json_object *o = json_object_new_object();
      json_object_object_add(o, "text", json_object_new_string(row->fact.text));
      json_object_object_add(o, "outside",
                             json_object_new_boolean(outside_is_tainted(row->outside)));
      json_object_array_add(l->sample, o);
   }
}

/* Every new contact (DAWN calls, texts and emails them), those on people
 * already in the store first: a file adding a number to someone the user
 * knows is the one to look at. */
static void list_contacts(import_lists_t *l, const memory_import_state_t *imp) {
   for (int pass = 0; pass < 2; pass++) {
      for (int i = 0; i < imp->applied; i++) {
         const memory_db_import_row_t *row = &imp->rows[i];
         if (row->kind != MEMORY_IMPORT_ROW_CONTACT || row->repeat ||
             row->outcome != MEMORY_IMPORT_ADDED || in_store(row->contact.entity) != (pass == 0)) {
            continue;
         }
         json_object *item = row_item(row, NULL, NULL);
         json_object_object_add(item, "entity_existing", json_object_new_boolean(pass == 0));
         list_item(l, L_NEW_CONTACTS, item);
      }
   }
}

/* Counts every row and builds the lists. */
static void collect(memory_import_state_t *imp, memory_import_counts_t *counts, import_lists_t *l) {
   for (int k = 0; k < L_COUNT; k++) {
      l->list[k] = json_object_new_array();
   }
   l->sample = json_object_new_array();
   for (int i = 0; i < imp->applied; i++) {
      const memory_db_import_row_t *row = &imp->rows[i];
      count_row(&counts[row->kind], row, &imp->extra[i]);
      list_row(l, row, &imp->extra[i]);
   }
   list_contacts(l, imp);
   list_self(l, imp);
}

static json_object *attention_json(import_lists_t *l) {
   json_object *attention = json_object_new_object();
   json_object *totals = json_object_new_object();
   for (int k = 0; k < L_COUNT; k++) {
      json_object_object_add(attention, k_list_names[k], l->list[k]);
      json_object_object_add(totals, k_list_names[k], json_object_new_int(l->total[k]));
   }
   if (l->self) {
      json_object_object_add(attention, "self", l->self);
   }
   json_object_object_add(attention, "totals", totals);
   return attention;
}

/* What the file is: its version, time, and a version 1 file's graph not
 * imported. */
static void add_file(json_object *r, const memory_import_state_t *imp) {
   json_object_object_add(r, "version", json_object_new_int(imp->version));
   if (imp->exported_at > 0) {
      json_object_object_add(r, "exported_at", json_object_new_int64(imp->exported_at));
   }
   if (imp->entities > 0 || imp->relations > 0) {
      json_object *ni = json_object_new_object();
      json_object_object_add(ni, "entities", json_object_new_int(imp->entities));
      json_object_object_add(ni, "relations", json_object_new_int(imp->relations));
      json_object_object_add(r, "not_imported", ni);
   }
}

/* A Replace: what it removes (removed), and the copy of what was there. */
static void add_replace(json_object *r, const memory_import_state_t *imp) {
   const memory_replace_counts_t *c = &imp->removes;
   json_object *removes = json_object_new_object();
   json_object_object_add(removes, "facts", json_object_new_int(c->facts));
   json_object_object_add(removes, "preferences", json_object_new_int(c->preferences));
   json_object_object_add(removes, "entities", json_object_new_int(c->entities));
   json_object_object_add(removes, "relations", json_object_new_int(c->relations));
   json_object_object_add(removes, "summaries", json_object_new_int(c->summaries));
   json_object_object_add(removes, "contacts", json_object_new_int(c->contacts));
   json_object *rp = json_object_new_object();
   json_object_object_add(rp, "removes", removes);
   /* A preview: a copy will be saved; a Replace: whether its copy is in place. */
   const bool saved = imp->opts->commit ? imp->saved : true;
   json_object_object_add(rp, "saved", json_object_new_boolean(saved));
   json_object_object_add(rp, "saved_days", json_object_new_int(MEMORY_EXPORT_SAVED_DAYS));
   json_object_object_add(rp, "from_saved", json_object_new_boolean(imp->opts->from_saved));
   /* The copy there is: a preview's, the one it would replace; a Replace's, its own. */
   if (imp->copy_at > 0) {
      json_object_object_add(rp, "saved_copy", memory_export_saved_copy_json(imp->copy_at));
   }
   json_object_object_add(r, "replace", rp);
}

json_object *memory_import_build_report(memory_import_state_t *imp,
                                        memory_import_counts_t *counts) {
   json_object *r = json_object_new_object();
   if (!r) {
      return NULL;
   }
   json_object_object_add(r, "format",
                          json_object_new_string(imp->json        ? "json"
                                                 : imp->dawn_text ? "dawn_text"
                                                                  : "text"));
   json_object_object_add(r, "include_forgotten",
                          json_object_new_boolean(imp->opts->include_forgotten));
   /* The switch as the run applied it (withheld past the list, or for text). */
   json_object_object_add(r, "as_in_file", json_object_new_boolean(imp->trust));
   if (imp->error) {
      json_object_object_add(r, "success", json_object_new_boolean(0));
      json_object_object_add(r, "error", json_object_new_string(imp->error));
      return r;
   }
   import_lists_t l = { 0 };
   collect(imp, counts, &l);
   json_object_object_add(r, "success", json_object_new_boolean(!imp->stopped));
   if (imp->stopped) {
      char msg[ERR_STOPPED_MAX];
      snprintf(msg, sizeof(msg), ERR_STOPPED_FMT, imp->applied, imp->n);
      json_object_object_add(r, "error", json_object_new_string(msg));
      json_object_object_add(r, "stopped", json_object_new_boolean(1));
      json_object_object_add(r, "applied", json_object_new_int(imp->applied));
      json_object_object_add(r, "total", json_object_new_int(imp->n));
   }
   if (imp->json) {
      add_file(r, imp);
      /* The switch applies only when every row it would vouch for can be shown
       * (parse_file decides, before any write). */
      json_object_object_add(r, "as_in_file_offered",
                             json_object_new_boolean(imp->flagged <= MEMORY_IMPORT_LIST_MAX));
   }
   /* Facts and preferences always; the rest of the kinds when the file has
    * them (version 2). */
   const int kinds = imp->version >= 2 ? MEMORY_IMPORT_ROW_KINDS : MEMORY_IMPORT_ROW_ENTITY;
   for (int k = 0; k < kinds; k++) {
      json_object_object_add(r, k_kind_key[k], counts_json(&counts[k]));
   }
   json_object_object_add(r, "attention", attention_json(&l));
   json_object_object_add(r, "sample", l.sample);
   if (imp->opts->replace) {
      add_replace(r, imp);
   }
   return r;
}

/* One line per run, counts only (never the file's text). */
void memory_import_log_run(const memory_import_state_t *imp, const memory_import_counts_t *counts) {
   const memory_import_counts_t *f = &counts[MEMORY_IMPORT_ROW_FACT];
   const memory_import_counts_t *p = &counts[MEMORY_IMPORT_ROW_PREFERENCE];
   const char *what = imp->opts->replace  ? (imp->opts->commit ? "replace" : "replace preview")
                      : imp->opts->commit ? "commit"
                                          : "preview";
   const char *format = imp->json ? "json" : imp->dawn_text ? "dawn_text" : "text";
   if (imp->error) {
      OLOG_INFO("memory_import: user %d %s %s refused: %s (%d rows read)", imp->opts->user_id, what,
                format, imp->reason ? imp->reason : "error", imp->n);
      return;
   }
   OLOG_INFO("memory_import: user %d %s %s rows %d/%d%s facts add %d known %d kept %d forg %d "
             "exp %d outside %d inv %d fail %d prefs add %d known %d kept %d outside %d inv %d "
             "fail %d",
             imp->opts->user_id, what, format, imp->applied, imp->n, imp->stopped ? " stopped" : "",
             f->added, f->known, f->kept_current, f->forgotten, f->expired, f->marked_outside,
             f->invalid, f->failed, p->added, p->known, p->kept_current, p->marked_outside,
             p->invalid, p->failed);
   if (imp->version >= 2) {
      for (int k = MEMORY_IMPORT_ROW_ENTITY; k < MEMORY_IMPORT_ROW_KINDS; k++) {
         const memory_import_counts_t *c = &counts[k];
         OLOG_INFO("memory_import: user %d %s %s add %d known %d kept %d forg %d det %d old %d "
                   "unused %d inv %d fail %d",
                   imp->opts->user_id, what, k_kind_key[k], c->added, c->known, c->kept_current,
                   c->forgotten, c->detached, c->too_old, c->unused, c->invalid, c->failed);
      }
   }
}
