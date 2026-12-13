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
#include "memory/memory_import_internal.h"

#define ERR_STOPPED_FMT "Stopped after %d of %d; import the file again to finish."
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

static json_object *row_item(const memory_db_import_row_t *row, const char *key, const char *val) {
   json_object *o = json_object_new_object();
   const bool fact = row->kind == MEMORY_IMPORT_ROW_FACT;
   json_object_object_add(o, "kind", json_object_new_string(fact ? "fact" : "preference"));
   if (!fact) {
      json_object_object_add(o, "category", json_object_new_string(row->pref.category));
   }
   json_object_object_add(o, "text",
                          json_object_new_string(fact ? row->fact.text : row->pref.value));
   if (key) {
      json_object_object_add(o, key, json_object_new_string(val ? val : ""));
   }
   return o;
}

typedef struct {
   json_object *kept_current;
   json_object *forgotten;
   json_object *marked_outside;
   json_object *near_duplicates;
   json_object *sample;
   json_object *new_preferences;
   int n_kept_current, n_forgotten, n_marked_outside, n_near_duplicates, n_new_preferences;
} import_lists_t;

static void list_row(import_lists_t *l,
                     const memory_db_import_row_t *row,
                     const memory_import_row_extra_t *x) {
   if (row->repeat) {
      return; /* listed with its first */
   }
   const bool added = row->outcome == MEMORY_IMPORT_ADDED;
   if (row->outcome == MEMORY_IMPORT_KEPT_CURRENT) {
      list_add(l->kept_current, &l->n_kept_current, row_item(row, "current", row->current));
   } else if (row->outcome == MEMORY_IMPORT_KNOWN && row->kind == MEMORY_IMPORT_ROW_FACT &&
              row->fact.near) {
      list_add(l->near_duplicates, &l->n_near_duplicates, row_item(row, "matched", row->current));
   }
   if (row->kind == MEMORY_IMPORT_ROW_FACT && row->fact.n_forget_ids > 0 &&
       (added || row->outcome == MEMORY_IMPORT_FORGOTTEN)) {
      list_add(l->forgotten, &l->n_forgotten, row_item(row, NULL, NULL));
   }
   if (added && row->kind == MEMORY_IMPORT_ROW_PREFERENCE) {
      list_add(l->new_preferences, &l->n_new_preferences, row_item(row, NULL, NULL));
   }
   if (added && x->marked) {
      list_add(l->marked_outside, &l->n_marked_outside, row_item(row, NULL, NULL));
   }
   if (added && row->kind == MEMORY_IMPORT_ROW_FACT &&
       json_object_array_length(l->sample) < MEMORY_IMPORT_SAMPLE_MAX) {
      json_object *o = json_object_new_object();
      json_object_object_add(o, "text", json_object_new_string(row->fact.text));
      json_object_object_add(o, "outside",
                             json_object_new_boolean(outside_is_tainted(row->outside)));
      json_object_array_add(l->sample, o);
   }
}

json_object *memory_import_build_report(memory_import_state_t *imp,
                                        memory_import_counts_t *facts_out,
                                        memory_import_counts_t *prefs_out) {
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
   if (imp->error) {
      json_object_object_add(r, "success", json_object_new_boolean(0));
      json_object_object_add(r, "error", json_object_new_string(imp->error));
      return r;
   }
   memory_import_counts_t *facts = facts_out;
   memory_import_counts_t *prefs = prefs_out;
   import_lists_t l = {
      .kept_current = json_object_new_array(),
      .forgotten = json_object_new_array(),
      .marked_outside = json_object_new_array(),
      .near_duplicates = json_object_new_array(),
      .sample = json_object_new_array(),
      .new_preferences = json_object_new_array(),
   };
   for (int i = 0; i < imp->applied; i++) {
      const memory_db_import_row_t *row = &imp->rows[i];
      count_row(row->kind == MEMORY_IMPORT_ROW_FACT ? facts : prefs, row, &imp->extra[i]);
      list_row(&l, row, &imp->extra[i]);
   }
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
   json_object_object_add(r, "facts", counts_json(facts));
   json_object_object_add(r, "preferences", counts_json(prefs));
   json_object *attention = json_object_new_object();
   json_object_object_add(attention, "kept_current", l.kept_current);
   json_object_object_add(attention, "forgotten", l.forgotten);
   json_object_object_add(attention, "marked_outside", l.marked_outside);
   json_object_object_add(attention, "near_duplicates", l.near_duplicates);
   json_object_object_add(attention, "new_preferences", l.new_preferences);
   json_object *totals = json_object_new_object();
   json_object_object_add(totals, "kept_current", json_object_new_int(l.n_kept_current));
   json_object_object_add(totals, "forgotten", json_object_new_int(l.n_forgotten));
   json_object_object_add(totals, "marked_outside", json_object_new_int(l.n_marked_outside));
   json_object_object_add(totals, "near_duplicates", json_object_new_int(l.n_near_duplicates));
   json_object_object_add(totals, "new_preferences", json_object_new_int(l.n_new_preferences));
   json_object_object_add(attention, "totals", totals);
   json_object_object_add(r, "attention", attention);
   json_object_object_add(r, "sample", l.sample);
   return r;
}

/* One line per run, counts only (never the file's text). */
void memory_import_log_run(const memory_import_state_t *imp,
                           const memory_import_counts_t *f,
                           const memory_import_counts_t *p) {
   const char *what = imp->opts->commit ? "commit" : "preview";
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
}
