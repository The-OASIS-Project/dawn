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
 * Memory export: the user's memories as DAWN's own JSON file (version 1) or
 * as a plain list, read whole (a fact's full text, not memory_fact_t's 511
 * bytes) so that importing it back into the same store adds nothing.
 */

#include "memory/memory_export.h"

#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "core/strbuf.h"
#include "memory/memory_db.h"
#include "memory/memory_db_import.h"

/* Everything an export holds, each list read whole. */
typedef struct {
   memory_export_fact_t *facts; /* whole texts, no note glosses */
   int fact_count;
   memory_preference_t *prefs;
   int pref_count;
   memory_entity_t *entities;
   int entity_count;
   memory_card_relation_t *rels; /* Outgoing, sorted by card id */
   int rel_count;
} export_set_t;

static void export_set_free(export_set_t *set) {
   memory_db_fact_export_free(set->facts, set->fact_count);
   free(set->prefs);
   free(set->entities);
   free(set->rels);
   memset(set, 0, sizeof(*set));
}

/* The first of @p rows (sorted by card id) at or after @p card. */
static int first_card_row(const memory_card_relation_t *rows, int n, int64_t card) {
   int lo = 0;
   int hi = n;
   while (lo < hi) {
      const int mid = lo + (hi - lo) / 2;
      if (rows[mid].card_id < card) {
         lo = mid + 1;
      } else {
         hi = mid;
      }
   }
   return lo;
}

/* The facts are read as they are stored (whole, any number).  The other lists
 * are sized from the stored counts plus one: a list that fills it grew between
 * the two reads, and the export fails rather than leave rows out of a file the
 * user keeps.  Returns NULL, or the error to send. */
static const char *export_set_load(int user_id, bool with_graph, export_set_t *set) {
   memset(set, 0, sizeof(*set));
   memory_stats_t stats;
   if (memory_db_get_stats(user_id, &stats) != MEMORY_DB_SUCCESS) {
      return "Failed to read memories";
   }
   const int pref_max = stats.pref_count + 1;
   const int entity_max = with_graph ? stats.entity_count + 1 : 0;
   set->prefs = calloc((size_t)pref_max, sizeof(memory_preference_t));
   set->entities = with_graph ? calloc((size_t)entity_max, sizeof(memory_entity_t)) : NULL;
   if (!set->prefs || (with_graph && !set->entities)) {
      export_set_free(set);
      return "Memory allocation failed";
   }

   if (memory_db_fact_export_list(user_id, &set->facts, &set->fact_count) != MEMORY_DB_SUCCESS ||
       memory_db_pref_list(user_id, set->prefs, pref_max, 0, &set->pref_count) !=
           MEMORY_DB_SUCCESS ||
       (with_graph && memory_db_entity_list(user_id, set->entities, entity_max, 0,
                                            &set->entity_count) != MEMORY_DB_SUCCESS)) {
      export_set_free(set);
      return "Failed to read memories";
   }
   if (set->pref_count == pref_max || (with_graph && set->entity_count == entity_max)) {
      export_set_free(set);
      return "Memories changed during the export; try again";
   }
   if (!with_graph || set->entity_count == 0) {
      return NULL;
   }

   int64_t *ids = malloc((size_t)set->entity_count * sizeof(int64_t));
   if (!ids) {
      export_set_free(set);
      return "Memory allocation failed";
   }
   for (int i = 0; i < set->entity_count; i++) {
      ids[i] = set->entities[i].id;
   }
   const int rc = memory_db_relation_list_for_entities(user_id, ids, set->entity_count, 0, false,
                                                       &set->rels, &set->rel_count);
   free(ids);
   if (rc != MEMORY_DB_SUCCESS) {
      export_set_free(set);
      return "Failed to read memories";
   }
   return NULL;
}

/* @p text on one line (a line break as a space): the text export is one
 * memory per line, and its import reads it so. */
static void one_line(char *text) {
   for (char *c = text; *c; c++) {
      if (*c == '\n' || *c == '\r') {
         *c = ' ';
      }
   }
}

void memory_export_fill(int user_id, bool as_text, json_object *resp_payload) {
   export_set_t set;
   const char *load_err = export_set_load(user_id, !as_text, &set);
   if (load_err) {
      json_object_object_add(resp_payload, "success", json_object_new_boolean(0));
      json_object_object_add(resp_payload, "error", json_object_new_string(load_err));
      return;
   }
   const memory_export_fact_t *facts = set.facts;
   const int fact_count = set.fact_count;
   const memory_preference_t *prefs = set.prefs;
   const int pref_count = set.pref_count;

   if (as_text) {
      /* --- Human-readable text export --- */
      /* Build text output: one line per memory, sized exactly from the
       * loaded rows (headers and line framing included), so the whole store
       * fits in one allocation and no fixed cap cuts a large one off.  Each
       * term is bounded by its field's array size, so the sum can't wrap. */
      size_t need = 64;
      for (int i = 0; i < fact_count; i++) {
         need += strlen(facts[i].text) + 3;
      }
      for (int i = 0; i < pref_count; i++) {
         need += strlen(prefs[i].category) + strlen(prefs[i].value) + 5;
      }
      strbuf_t sb;
      strbuf_init_with_max(&sb, need, need);

      strbuf_append(&sb, MEMORY_EXPORT_TEXT_TITLE "\n\n");

      if (fact_count > 0) {
         strbuf_append(&sb, "## Facts\n");
         for (int i = 0; i < fact_count; i++) {
            one_line(set.facts[i].text);
            if (strbuf_appendf(&sb, "- %s\n", facts[i].text) < 0)
               break;
         }
         strbuf_append(&sb, "\n");
      }

      if (pref_count > 0) {
         strbuf_append(&sb, "## Preferences\n");
         for (int i = 0; i < pref_count; i++) {
            one_line(set.prefs[i].category);
            one_line(set.prefs[i].value);
            if (strbuf_appendf(&sb, "- %s: %s\n", prefs[i].category, prefs[i].value) < 0)
               break;
         }
      }

      const char *text_err = NULL;
      char *text_buf = NULL;
      if (strbuf_oom(&sb)) {
         strbuf_free(&sb);
         text_err = "Memory allocation failed";
      } else if (!(text_buf = strbuf_steal(&sb))) {
         text_err = "Memory allocation failed";
      }

      if (text_err) {
         json_object_object_add(resp_payload, "success", json_object_new_boolean(0));
         json_object_object_add(resp_payload, "error", json_object_new_string(text_err));
      } else {
         json_object_object_add(resp_payload, "success", json_object_new_boolean(1));
         json_object_object_add(resp_payload, "format", json_object_new_string("text"));
         json_object_object_add(resp_payload, "data", json_object_new_string(text_buf));
         json_object_object_add(resp_payload, "fact_count", json_object_new_int(fact_count));
         json_object_object_add(resp_payload, "pref_count", json_object_new_int(pref_count));
      }
      free(text_buf);

   } else {
      /* --- DAWN JSON export --- */
      const memory_entity_t *entities = set.entities;
      const int entity_count = set.entity_count;

      /* Build export JSON */
      json_object *export_obj = json_object_new_object();
      json_object_object_add(export_obj, "version", json_object_new_int(1));
      json_object_object_add(export_obj, "format", json_object_new_string("dawn_memory"));
      json_object_object_add(export_obj, "exported_at", json_object_new_int64((int64_t)time(NULL)));

      /* Facts array */
      json_object *facts_arr = json_object_new_array();
      for (int i = 0; i < fact_count; i++) {
         json_object *f = json_object_new_object();
         json_object_object_add(f, "fact_text", json_object_new_string(facts[i].text));
         json_object_object_add(f, "confidence", json_object_new_double(facts[i].confidence));
         json_object_object_add(f, "source", json_object_new_string(facts[i].source));
         json_object_object_add(f, "created_at", json_object_new_int64(facts[i].created_at));
         json_object_object_add(f, "origin", json_object_new_int(facts[i].origin));
         json_object_object_add(f, "outside", json_object_new_int(facts[i].outside));
         if (facts[i].expires_at > 0) {
            json_object_object_add(f, "expires_at", json_object_new_int64(facts[i].expires_at));
         }
         json_object_array_add(facts_arr, f);
      }
      json_object_object_add(export_obj, "facts", facts_arr);

      /* Preferences array */
      json_object *prefs_arr = json_object_new_array();
      for (int i = 0; i < pref_count; i++) {
         json_object *p = json_object_new_object();
         json_object_object_add(p, "category", json_object_new_string(prefs[i].category));
         json_object_object_add(p, "value", json_object_new_string(prefs[i].value));
         json_object_object_add(p, "confidence", json_object_new_double(prefs[i].confidence));
         json_object_object_add(p, "source", json_object_new_string(prefs[i].source));
         json_object_object_add(p, "created_at", json_object_new_int64(prefs[i].created_at));
         json_object_object_add(p, "outside", json_object_new_int(prefs[i].outside));
         json_object_array_add(prefs_arr, p);
      }
      json_object_object_add(export_obj, "preferences", prefs_arr);

      /* Entities array */
      json_object *entities_arr = json_object_new_array();
      for (int i = 0; i < entity_count; i++) {
         json_object *e = json_object_new_object();
         json_object_object_add(e, "name", json_object_new_string(entities[i].name));
         json_object_object_add(e, "entity_type", json_object_new_string(entities[i].entity_type));
         json_object_object_add(e, "mention_count", json_object_new_int(entities[i].mention_count));
         json_object_object_add(e, "first_seen", json_object_new_int64(entities[i].first_seen));

         /* Its card's outgoing relations, aliases' included (an alias
          * entity's own list is empty: its rows belong to its canonical). */
         json_object *rels_arr = json_object_new_array();
         for (int r = first_card_row(set.rels, set.rel_count, entities[i].id);
              r < set.rel_count && set.rels[r].card_id == entities[i].id; r++) {
            const memory_relation_t *row = &set.rels[r].rel;
            json_object *rel = json_object_new_object();
            json_object_object_add(rel, "relation", json_object_new_string(row->relation));
            json_object_object_add(rel, "object_name", json_object_new_string(row->object_name));
            json_object_object_add(rel, "confidence", json_object_new_double(row->confidence));
            json_object_object_add(rel, "mention_count", json_object_new_int(row->mention_count));
            json_object_array_add(rels_arr, rel);
         }
         json_object_object_add(e, "relations", rels_arr);

         json_object_array_add(entities_arr, e);
      }
      json_object_object_add(export_obj, "entities", entities_arr);

      json_object_object_add(resp_payload, "success", json_object_new_boolean(1));
      json_object_object_add(resp_payload, "format", json_object_new_string("json"));
      json_object_object_add(resp_payload, "data", export_obj);
      json_object_object_add(resp_payload, "fact_count", json_object_new_int(fact_count));
      json_object_object_add(resp_payload, "pref_count", json_object_new_int(pref_count));
      json_object_object_add(resp_payload, "entity_count", json_object_new_int(entity_count));
   }
   export_set_free(&set);
}
