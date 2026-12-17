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
 * What an extraction reply proposes, read once (memory_candidates_parse), and
 * storing a proposed fact with its subject and relations
 * (memory_store_candidate), as the consolidator decides.
 */

#include "memory/memory_candidates.h"

#include <json-c/json.h>
#include <stdlib.h>
#include <string.h>

#include "auth/auth_db.h"
#include "config/dawn_config.h"
#include "core/buf_printf.h"
#include "core/iso8601.h"
#include "dawn_error.h"
#include "logging.h"
#include "memory/memory_db.h"
#include "memory/memory_db_aliases.h"
#include "memory/memory_db_consolidation.h"
#include "memory/memory_db_provenance.h"
#include "memory/memory_embeddings.h"
#include "memory/memory_embeddings_internal.h"
#include "memory/memory_predicate_dedup.h"
#include "utils/string_utils.h"

#ifdef ENABLE_WEBUI
#include "webui/webui_server.h"
#endif

/* =============================================================================
 * A reply's JSON
 *
 * LLMs often wrap JSON in markdown code blocks or include preamble text.
 * This function extracts the JSON object from such responses.
 * ============================================================================= */

struct json_object *memory_extraction_parse_json(const char *response) {
   if (!response || response[0] == '\0') {
      return NULL;
   }

   struct json_object *root = NULL;

   /* First try direct parse (pure JSON) */
   root = json_tokener_parse(response);
   if (root) {
      return root;
   }

   /* Look for JSON in markdown code block: ```json ... ``` or ``` ... ``` */
   const char *json_block_start = strstr(response, "```json");
   if (json_block_start) {
      json_block_start += 7; /* Skip "```json" */
   } else {
      json_block_start = strstr(response, "```");
      if (json_block_start) {
         json_block_start += 3; /* Skip "```" */
      }
   }

   if (json_block_start) {
      /* Skip any newline after opening ``` */
      while (*json_block_start == '\n' || *json_block_start == '\r') {
         json_block_start++;
      }

      const char *json_block_end = strstr(json_block_start, "```");
      if (json_block_end) {
         size_t len = json_block_end - json_block_start;
         char *json_str = malloc(len + 1);
         if (json_str) {
            memcpy(json_str, json_block_start, len);
            json_str[len] = '\0';
            root = json_tokener_parse(json_str);
            free(json_str);
            if (root) {
               return root;
            }
         }
      }
   }

   /* Last resort: find first '{' or '[' and try to parse from there */
   const char *brace = strchr(response, '{');
   const char *bracket = strchr(response, '[');
   const char *start = NULL;
   if (brace && bracket)
      start = (brace < bracket) ? brace : bracket;
   else if (brace)
      start = brace;
   else
      start = bracket;

   if (start) {
      root = json_tokener_parse(start);
      if (root) {
         return root;
      }
   }

   return NULL;
}

/* =============================================================================
 * Parsing
 * ============================================================================= */

static const char *str_field(struct json_object *obj, const char *key) {
   struct json_object *v = NULL;
   return json_object_object_get_ex(obj, key, &v) ? json_object_get_string(v) : NULL;
}

/* Room for @p more items of @p size in *@p arr (holding @p n of @p *cap). */
static int grow(void **arr, int *cap, int n, int more, size_t size) {
   if (n + more <= *cap) {
      return SUCCESS;
   }
   int want = *cap ? *cap * 2 : 16;
   while (want < n + more) {
      want *= 2;
   }
   void *bigger = realloc(*arr, (size_t)want * size);
   if (!bigger) {
      return FAILURE;
   }
   *arr = bigger;
   *cap = want;
   return SUCCESS;
}

static int parse_relations(struct json_object *fact, int user_id, memory_candidates_t *out) {
   struct json_object *rels_arr = NULL;
   if (!json_object_object_get_ex(fact, "relations", &rels_arr) ||
       !json_object_is_type(rels_arr, json_type_array)) {
      return SUCCESS;
   }
   const int rel_count = (int)json_object_array_length(rels_arr);
   for (int r = 0; r < rel_count; r++) {
      struct json_object *rel = json_object_array_get_idx(rels_arr, r);
      /* "predicate"; the older "relation" key is still accepted. */
      const char *pred = str_field(rel, "predicate");
      if (!pred) {
         pred = str_field(rel, "relation");
      }
      const char *subj = str_field(rel, "subject");
      const char *obj = str_field(rel, "object");
      if (!subj || !pred || !obj) {
         continue;
      }
      if (grow((void **)&out->rels, &out->rel_cap, out->n_rels, 1, sizeof(*out->rels)) != SUCCESS) {
         return FAILURE;
      }
      memory_candidate_rel_t *cr = &out->rels[out->n_rels];
      memset(cr, 0, sizeof(*cr));
      cr->subject = subj;
      cr->predicate = pred;
      memory_predicate_canonicalize(user_id, pred, cr->canon, sizeof(cr->canon));
      cr->object = obj;
      const char *vf = str_field(rel, "valid_from");
      const char *vt = str_field(rel, "valid_to");
      cr->valid_from = vf ? iso8601_parse_date_utc(vf) : 0;
      cr->valid_to = vt ? iso8601_parse_date_utc(vt) : 0;
      /* Only an INVERTED range is bad data: valid_to == valid_from is a
       * single-day event (a bare date resolves to UTC midnight), and the range
       * is inclusive downstream. */
      if (cr->valid_from != 0 && cr->valid_to != 0 && cr->valid_to < cr->valid_from) {
         OLOG_WARNING("memory_extraction: dropping a relation's inverted validity range "
                      "[%ld..%ld]",
                      (long)cr->valid_from, (long)cr->valid_to);
         cr->valid_from = 0;
         cr->valid_to = 0;
      }
      out->n_rels++;
   }
   return SUCCESS;
}

const char *memory_candidates_entity_type(const char *type) {
   static const char *const k_types[] = { "person", "pet", "place", "org", "thing", NULL };
   for (int t = 0; type && k_types[t]; t++) {
      if (strcmp(type, k_types[t]) == 0) {
         return k_types[t];
      }
   }
   return "thing";
}

static int parse_entities(struct json_object *root, memory_candidates_t *out) {
   struct json_object *arr = NULL;
   if (!json_object_object_get_ex(root, "entities", &arr) ||
       !json_object_is_type(arr, json_type_array)) {
      return SUCCESS;
   }
   const int count = (int)json_object_array_length(arr);
   for (int i = 0; i < count; i++) {
      struct json_object *entity = json_object_array_get_idx(arr, i);
      const char *name = str_field(entity, "name");
      const char *type = str_field(entity, "type");
      if (!name || !type) {
         continue;
      }
      if (grow((void **)&out->entities, &out->entity_cap, out->n_entities, 1,
               sizeof(*out->entities)) != SUCCESS) {
         return FAILURE;
      }
      out->entities[out->n_entities].name = name;
      out->entities[out->n_entities].type = memory_candidates_entity_type(type);
      out->n_entities++;
   }
   return SUCCESS;
}

int memory_candidates_parse(struct json_object *root, int user_id, memory_candidates_t *out) {
   if (!root || !out) {
      return FAILURE;
   }
   if (parse_entities(root, out) != SUCCESS) {
      return FAILURE;
   }
   struct json_object *facts_arr = NULL;
   if (!json_object_object_get_ex(root, "facts", &facts_arr) ||
       !json_object_is_type(facts_arr, json_type_array)) {
      return SUCCESS;
   }
   const int count = (int)json_object_array_length(facts_arr);
   for (int i = 0; i < count; i++) {
      struct json_object *fact = json_object_array_get_idx(facts_arr, i);
      const char *text = str_field(fact, "text");
      if (!text || !*text) {
         continue;
      }
      if (grow((void **)&out->items, &out->cap, out->count, 1, sizeof(*out->items)) != SUCCESS) {
         return FAILURE;
      }
      memory_candidate_t *c = &out->items[out->count];
      memset(c, 0, sizeof(*c));
      c->text = text;
      c->subject = str_field(fact, "subject");
      /* Only the two values extraction may claim; anything else the model
       * writes is stored as inferred, so the word surfaces show is true. */
      const char *claimed = str_field(fact, "source");
      c->told = claimed && strcmp(claimed, "explicit") == 0;
      struct json_object *conf_obj = NULL;
      c->confidence = json_object_object_get_ex(fact, "confidence", &conf_obj)
                          ? (float)json_object_get_double(conf_obj)
                          : 0.7f;
      c->expires_at = str_field(fact, "expires_at");
      c->json = fact;
      c->first_rel = out->n_rels;
      if (parse_relations(fact, user_id, out) != SUCCESS) {
         return FAILURE;
      }
      c->n_rels = out->n_rels - c->first_rel;
      out->count++;
   }
   return SUCCESS;
}

/* Whether @p name is the assistant's (its name, or "assistant"). */
static bool is_assistant(const char *name, const char *ai_canonical) {
   if (!name || !*name) {
      return false;
   }
   char canonical[MEMORY_ENTITY_NAME_MAX];
   memory_make_canonical_name(name, canonical, sizeof(canonical));
   if (strcmp(canonical, "dawn") == 0) {
      return false;
   }
   return strcmp(canonical, "assistant") == 0 || strcmp(canonical, "the assistant") == 0 ||
          (ai_canonical[0] && strcmp(canonical, ai_canonical) == 0);
}

bool memory_candidates_about_assistant(const memory_candidates_t *c, int idx, const char *ai_name) {
   if (!c || idx < 0 || idx >= c->count) {
      return false;
   }
   char ai_canonical[MEMORY_ENTITY_NAME_MAX] = { 0 };
   if (ai_name) {
      memory_make_canonical_name(ai_name, ai_canonical, sizeof(ai_canonical));
   }
   return is_assistant(c->items[idx].subject, ai_canonical);
}

int memory_candidates_drop_assistant(memory_candidates_t *c, const char *ai_name) {
   if (!c) {
      return 0;
   }
   char ai_canonical[MEMORY_ENTITY_NAME_MAX] = { 0 };
   if (ai_name) {
      memory_make_canonical_name(ai_name, ai_canonical, sizeof(ai_canonical));
   }
   int dropped = 0;
   for (int r = 0; r < c->n_rels; r++) {
      if (!c->rels[r].dropped && is_assistant(c->rels[r].subject, ai_canonical)) {
         c->rels[r].dropped = true;
         dropped++;
      }
   }
   int kept = 0;
   for (int i = 0; i < c->count; i++) {
      if (is_assistant(c->items[i].subject, ai_canonical)) {
         dropped++;
         continue;
      }
      c->items[kept++] = c->items[i];
   }
   c->count = kept;
   if (dropped > 0) {
      OLOG_INFO("memory_extraction: %d fact(s)/relation(s) about the assistant itself not stored",
                dropped);
   }
   return dropped;
}

void memory_candidates_free(memory_candidates_t *c) {
   if (!c) {
      return;
   }
   free(c->items);
   free(c->rels);
   free(c->entities);
   memset(c, 0, sizeof(*c));
}

/* =============================================================================
 * The batch's store
 * ============================================================================= */

/* Entities a batch resolves held in memory: the entities[] array plus the
 * subjects its facts and relations name.  Beyond this an entity still resolves,
 * by an upsert per lookup. */
#define STORE_ENTITY_MAX 128

/* Open relations a batch remembers having stated.  Beyond this a statement
 * counts as a mention again, as it would in another batch. */
#define STORE_STATED_MAX 128

struct memory_store {
   int user_id;
   int64_t conversation_id;
   const memory_provenance_t *prov;
   int64_t created_at; /* the conversation's creation: what every row is stored with */
   /* Once a user-self entity exists, a new "user" entity is aliased to it
    * rather than promoted (see memory_store_entities). */
   bool user_self_exists;
   struct {
      char canonical[MEMORY_ENTITY_NAME_MAX];
      int64_t id;
   } entity_map[STORE_ENTITY_MAX];
   int entity_count;
   int64_t fresh[STORE_ENTITY_MAX]; /* entities the batch created (link candidates, orphans) */
   int fresh_count;
   /* The open relations the batch stated, by the upsert's key and the
    * conversation stating them: stated again from that conversation in this
    * batch, one is not mentioned again. */
   struct {
      int64_t subject;
      int64_t object;
      int64_t conv;
      char relation[MEMORY_RELATION_MAX];
      char *value; /* the literal object (NULL: an entity) */
   } stated[STORE_STATED_MAX];
   int stated_count;
   int facts_total;
   int facts_null_subject;
};

memory_store_t *memory_store_open(int user_id,
                                  int64_t conversation_id,
                                  const memory_provenance_t *prov) {
   memory_store_t *st = calloc(1, sizeof(*st));
   if (!st) {
      return NULL;
   }
   st->user_id = user_id;
   st->conversation_id = conversation_id;
   st->prov = prov;

   /* Rows take the conversation's creation time, so a reextract keeps the
    * natural spread recency ranking relies on.  0 (no conversation, or none
    * found) stores with the current time. */
   if (conversation_id > 0) {
      int lookup_rc = conv_db_get_created_at(conversation_id, &st->created_at);
      if (lookup_rc != AUTH_DB_SUCCESS && lookup_rc != AUTH_DB_NOT_FOUND) {
         OLOG_WARNING("memory_extraction: conv_db_get_created_at failed for conv %lld (rc=%d) — "
                      "facts/summaries will use NOW() instead of conv time",
                      (long long)conversation_id, lookup_rc);
      }
   }

   int64_t self_id = 0;
   st->user_self_exists = memory_db_entity_get_user_self_id(user_id, &self_id) ==
                              MEMORY_DB_SUCCESS &&
                          self_id > 0;
   return st;
}

int memory_store_fresh_entities(const memory_store_t *st, const int64_t **ids) {
   *ids = st ? st->fresh : NULL;
   return st ? st->fresh_count : 0;
}

int64_t memory_store_created_at(const memory_store_t *st) {
   return st ? st->created_at : 0;
}

static void map_add(memory_store_t *st, const char *canonical, int64_t id) {
   if (st->entity_count < STORE_ENTITY_MAX) {
      safe_strscpy(st->entity_map[st->entity_count].canonical, canonical);
      st->entity_map[st->entity_count].id = id;
      st->entity_count++;
   }
}

static int64_t map_find(const memory_store_t *st, const char *canonical) {
   for (int m = 0; m < st->entity_count; m++) {
      if (strcmp(st->entity_map[m].canonical, canonical) == 0) {
         return st->entity_map[m].id;
      }
   }
   return 0;
}

static void fresh_add(memory_store_t *st, int64_t id) {
   if (st->fresh_count < STORE_ENTITY_MAX) {
      st->fresh[st->fresh_count++] = id;
   } else {
      OLOG_WARNING("memory_extraction: fresh-entity array full (max %d), entity %lld not tracked",
                   STORE_ENTITY_MAX, (long long)id);
   }
}

void memory_store_entities(memory_store_t *st, const memory_candidates_t *c) {
   if (!st || !c) {
      return;
   }
   for (int i = 0; i < c->n_entities; i++) {
      const char *ent_name = c->entities[i].name;
      const char *ent_type = c->entities[i].type;
      char canonical[MEMORY_ENTITY_NAME_MAX];
      memory_make_canonical_name(ent_name, canonical, sizeof(canonical));

      bool was_created = false;
      int64_t eid = 0;
      if (memory_db_entity_upsert_at(st->user_id, ent_name, ent_type, canonical, st->created_at,
                                     st->created_at, &was_created, &eid) != MEMORY_DB_SUCCESS ||
          eid == 0) {
         continue;
      }
      OLOG_INFO("memory_extraction: entity %lld type=%s %s", (long long)eid, ent_type,
                was_created ? "[new]" : "[updated]");

      if (was_created && memory_embeddings_available()) {
         memory_embeddings_embed_and_store_entity(eid, st->user_id, ent_name);
      }
      if (was_created) {
         fresh_add(st, eid);
      }

      /* The user's own entity: promoted when its name is the user's real name
       * and none exists yet.  Errors are logged and extraction goes on. */
      if (was_created && !st->user_self_exists) {
         bool promoted = false;
         int prom_rc = memory_db_entity_maybe_auto_promote_user_self(st->user_id, eid, canonical,
                                                                     &promoted);
         if (prom_rc != MEMORY_DB_SUCCESS) {
            OLOG_WARNING("memory_extraction: auto-promote-user-self DB error for entity %ld "
                         "(rc=%d)",
                         (long)eid, prom_rc);
         }
         if (promoted) {
            st->user_self_exists = true;
         }
      }
      /* The abstract "user" entity is the user-self entity: linked to it. */
      if (was_created && st->user_self_exists) {
         int alias_rc = memory_db_entity_maybe_alias_user_to_self(st->user_id, eid, canonical,
                                                                  NULL);
         if (alias_rc != MEMORY_DB_SUCCESS) {
            OLOG_WARNING("memory_extraction: alias-user-to-self DB error for entity %ld "
                         "(rc=%d)",
                         (long)eid, alias_rc);
         }
      }

      if (st->entity_count < STORE_ENTITY_MAX) {
         map_add(st, canonical, eid);
      } else {
         OLOG_WARNING("memory_extraction: entity map full (max %d), skipping entity %lld",
                      STORE_ENTITY_MAX, (long long)eid);
      }
   }
}

/* @p name's entity: one the batch resolved, else upserted as a "thing" (0 on
 * failure). */
static int64_t resolve_subject(memory_store_t *st, const char *name) {
   char canonical[MEMORY_ENTITY_NAME_MAX];
   memory_make_canonical_name(name, canonical, sizeof(canonical));
   int64_t id = map_find(st, canonical);
   if (id != 0) {
      return id;
   }
   bool created = false;
   if (memory_db_entity_upsert_at(st->user_id, name, "thing", canonical, st->created_at,
                                  st->created_at, &created, &id) != MEMORY_DB_SUCCESS ||
       id <= 0) {
      return 0;
   }
   map_add(st, canonical, id);
   if (created && st->fresh_count < STORE_ENTITY_MAX) {
      st->fresh[st->fresh_count++] = id;
   }
   return id;
}

void memory_store_reinforce(memory_store_t *st,
                            int64_t fact_id,
                            bool now_told,
                            const memory_provenance_t *prov) {
   if (!st || fact_id <= 0) {
      return;
   }
   if (!prov) {
      prov = st->prov;
   }
   memory_fact_t existing;
   const bool read = memory_db_fact_get(fact_id, st->user_id, &existing) == MEMORY_DB_SUCCESS;
   /* Unreadable: as if it were at the default 0.7. */
   const float new_conf = read ? existing.confidence + 0.1f : 0.8f;
   memory_db_fact_update_confidence(fact_id, st->user_id, new_conf > 1.0f ? 1.0f : new_conf);
   /* Outside text can't make a fact the user's own word. */
   if (now_told && read && strcmp(existing.source, "explicit") != 0 &&
       !(prov && outside_is_tainted(prov->outside))) {
      memory_db_fact_mark_explicit(fact_id, st->user_id);
   }
   if (prov && prov->conv_id > 0) {
      memory_db_fact_provenance_extend(fact_id, st->user_id, prov->conv_id, prov->msg_id_start,
                                       prov->msg_id_end);
   }
}

/* Store @p c's relation @p r as stated by fact @p fact_id. */
static void store_relation(memory_store_t *st,
                           const memory_candidate_rel_t *r,
                           int64_t fact_id,
                           const char *fact_id_origin,
                           const memory_provenance_t *prov,
                           memory_store_result_t *out) {
   const char *canon_pred = r->canon;

   const int64_t r_subj_id = resolve_subject(st, r->subject);
   if (r_subj_id == 0) {
      return;
   }
   /* The object: an entity when one has its name, else a literal value (no
    * upsert: objects are often dates or numbers). */
   char r_obj_canon[MEMORY_ENTITY_NAME_MAX];
   memory_make_canonical_name(r->object, r_obj_canon, sizeof(r_obj_canon));
   int64_t r_obj_id = map_find(st, r_obj_canon);
   if (r_obj_id == 0) {
      memory_entity_t found;
      if (memory_db_entity_get_by_name(st->user_id, r_obj_canon, &found) == MEMORY_DB_SUCCESS) {
         r_obj_id = found.id;
      }
   }

   /* Deleted meanwhile (a forget): the relation goes with it, as it would
    * have had it been stored first. */
   memory_fact_t fact_check;
   if (memory_db_fact_get(fact_id, st->user_id, &fact_check) != MEMORY_DB_SUCCESS) {
      OLOG_WARNING("memory_extraction: fact_id=%lld vanished before relation "
                   "store — relation not stored [diag origin=%s conv=%lld]",
                   (long long)fact_id, fact_id_origin, prov ? (long long)prov->conv_id : -1L);
      return;
   }

   /* Stated before in this batch, from the same conversation: one mention,
    * the row as the first statement left it. */
   const int64_t conv = prov ? prov->conv_id : 0;
   const char *value = (r_obj_id == 0) ? r->object : NULL;
   const bool open = r->valid_to <= 0;
   for (int i = 0; open && i < st->stated_count; i++) {
      if (st->stated[i].subject == r_subj_id && st->stated[i].object == r_obj_id &&
          st->stated[i].conv == conv && strcmp(st->stated[i].relation, canon_pred) == 0 &&
          (value ? st->stated[i].value && strcmp(st->stated[i].value, value) == 0
                 : !st->stated[i].value)) {
         return;
      }
   }

   /* The consolidator closes what a new value ends (close_relation). */
   int64_t rel_id = 0;
   bool created = false;
   memory_db_relation_create_ex(st->user_id, r_subj_id, canon_pred, r_obj_id,
                                (r_obj_id == 0) ? r->object : NULL, fact_id, 0.8f, r->valid_from,
                                r->valid_to, prov, &rel_id, &created);
   if (created && out->n_new_relations < MEMORY_STORE_NEW_RELATIONS_MAX) {
      out->new_relation_valid_to[out->n_new_relations] = r->valid_to > 0 ? r->valid_to : 0;
      out->new_relation_ids[out->n_new_relations++] = rel_id;
   } else if (created) {
      out->relations_overflow = true;
   }
   if (open && rel_id > 0 && st->stated_count < STORE_STATED_MAX) {
      char *copy = value ? strdup(value) : NULL;
      if (!value || copy) {
         st->stated[st->stated_count].subject = r_subj_id;
         st->stated[st->stated_count].object = r_obj_id;
         st->stated[st->stated_count].conv = conv;
         safe_strscpy(st->stated[st->stated_count].relation, canon_pred);
         st->stated[st->stated_count++].value = copy;
      }
   }
   /* A custom predicate is the model's words: its length only. */
   char pred[48];
   if (memory_predicate_is_standard(canon_pred)) {
      snprintf(pred, sizeof(pred), "%s", canon_pred);
   } else {
      snprintf(pred, sizeof(pred), "custom (%zu bytes)", strlen(canon_pred));
   }
   char obj[48];
   if (r_obj_id > 0) {
      snprintf(obj, sizeof(obj), "#%lld", (long long)r_obj_id);
   } else {
      snprintf(obj, sizeof(obj), "value (%zu bytes)", r->object ? strlen(r->object) : 0);
   }
   OLOG_INFO("memory_extraction: relation %lld: #%lld %s %s valid [%ld..%ld] [%s]",
             (long long)rel_id, (long long)r_subj_id, pred, obj, (long)r->valid_from,
             (long)r->valid_to, rel_id > 0 ? (created ? "new" : "known") : "failed");
   OLOG_DEBUG("memory_extraction: relation %lld: (%s, %s, %s)", (long long)rel_id, r->subject,
              canon_pred, r->object);
}

/* A new fact by id and size; its words only in a build that defines DEBUG. */
static void log_stored(int64_t fact_id, const char *text) {
   if (fact_id <= 0) {
      return; /* the failed insert logged its own error */
   }
   OLOG_INFO("memory_extraction: stored fact %lld (%zu bytes)", (long long)fact_id, strlen(text));
   OLOG_DEBUG("memory_extraction: fact %lld: %s", (long long)fact_id, text);
}

/* Store @p text as a new fact, or find the stored fact it says again (opts->same_as,
 * exact text, or with opts->paraphrase a paraphrase), into @p out; the origin tag is
 * for the vanished-fact diagnostic. */
static const char *store_fact_row(memory_store_t *st,
                                  const char *text,
                                  const memory_candidate_t *c,
                                  const memory_provenance_t *prov,
                                  const memory_store_opts_t *opts,
                                  memory_fact_t *seen,
                                  memory_store_result_t *out) {
   const char *source = c->told ? "explicit" : "inferred";
   int64_t repeat_id = 0;
   if (opts && opts->same_as > 0) {
      /* Judged the same by the caller: that fact, while it is current.  The
       * consolidator checks that first and records why it isn't; this check
       * and the one its reinforce makes are backstops. */
      if (memory_db_fact_get(opts->same_as, st->user_id, seen) != MEMORY_DB_SUCCESS ||
          seen->superseded_by != 0) {
         return "same_as"; /* nothing stored */
      }
      repeat_id = opts->same_as;
   } else if (memory_db_fact_find_exact(st->user_id, text, &repeat_id) != MEMORY_DB_SUCCESS) {
      repeat_id = 0;
   } else if (memory_db_fact_get(repeat_id, st->user_id, seen) != MEMORY_DB_SUCCESS) {
      memset(seen, 0, sizeof(*seen));
   }
   if (repeat_id > 0) {
      /* Stored before word for word (or judged the same): reinforce it, as a
       * paraphrase hit is (unless the caller reinforces it itself). */
      out->fact_id = repeat_id;
      out->reused = true;
      if (opts && opts->keep_exact) {
         return "hash_match";
      }
      memory_store_reinforce(st, repeat_id, c->told, prov);
      OLOG_INFO("memory_extraction: repeat of fact %lld", (long long)repeat_id);
      return "hash_match";
   }
   float own[MAX_EMBEDDING_DIMS];
   const float *vec = opts && opts->vec && opts->dims > 0 && !opts->text ? opts->vec : NULL;
   int dims = vec ? opts->dims : 0;
   const bool check = opts && opts->paraphrase;
   if (!vec && check && memory_embeddings_available() &&
       memory_embeddings_embed(text, own, &dims) == SUCCESS && dims > 0) {
      vec = own;
   }
   if (check && vec) {
      int64_t matched_id = 0;
      float score = 0.0f;
      memory_embeddings_nearest_fact(st->user_id, vec, dims,
                                     g_config.memory.paraphrase_dedup_threshold, &matched_id,
                                     &score);
      /* An expired fact the prune hasn't removed yet is no match. */
      const bool read = matched_id > 0 &&
                        memory_db_fact_get(matched_id, st->user_id, seen) == MEMORY_DB_SUCCESS;
      if (read && memory_db_fact_expiry_hidden(seen->expires_at)) {
         matched_id = 0;
      }
      if (matched_id > 0) {
         if (!(opts && opts->keep_exact)) {
            memory_store_reinforce(st, matched_id, false, prov);
         }
         OLOG_INFO("memory_extraction: paraphrase merged into fact %lld score=%.3f",
                   (long long)matched_id, (double)score);
         OLOG_DEBUG("memory_extraction: paraphrase of fact %lld: %s", (long long)matched_id, text);
         out->fact_id = matched_id;
         out->reused = true;
         return "paraphrase_match";
      }
      memory_db_fact_create_at(st->user_id, text, c->confidence, source, prov, st->created_at,
                               &out->fact_id);
      log_stored(out->fact_id, text);
      if (out->fact_id > 0) {
         memory_embeddings_store_precomputed(st->user_id, out->fact_id, vec, dims);
      }
      return "paraphrase_create";
   }
   /* No paraphrase check, or no embedding: store it.  A failed embed is
    * covered by the embedding backfill. */
   memory_db_fact_create_at(st->user_id, text, c->confidence, source, prov, st->created_at,
                            &out->fact_id);
   log_stored(out->fact_id, text);
   if (out->fact_id > 0 && vec) {
      memory_embeddings_store_precomputed(st->user_id, out->fact_id, vec, dims);
   } else if (out->fact_id > 0 && memory_embeddings_available()) {
      memory_embeddings_embed_and_store(st->user_id, out->fact_id, text);
   }
   return "create";
}

int memory_store_candidate(memory_store_t *st,
                           const memory_candidates_t *c,
                           int idx,
                           const memory_store_opts_t *opts,
                           memory_store_result_t *out) {
   memory_store_result_t local = { 0 };
   if (!out) {
      out = &local;
   }
   memset(out, 0, sizeof(*out));
   if (!st || !c || idx < 0 || idx >= c->count) {
      return FAILURE;
   }
   const memory_candidate_t *cand = &c->items[idx];
   const char *text = (opts && opts->text) ? opts->text : cand->text;
   const memory_provenance_t *prov = opts && opts->prov ? opts->prov : st->prov;

   memory_fact_t seen = { 0 }; /* a stored fact said again, as stored */
   const char *origin = store_fact_row(st, text, cand, prov, opts, &seen, out);
   if (out->fact_id <= 0) {
      out->reused = false;
      return FAILURE; /* fact insert/match failed */
   }
   /* Said again: as it is now, before its subject, expiry and relations
    * below change it. */
   if (out->reused) {
      out->has_prior = memory_db_consolidation_fact_state(st->user_id, out->fact_id,
                                                          prov ? prov->conv_id : 0,
                                                          &out->prior) == MEMORY_DB_SUCCESS;
   }
   /* A batch that read outside text sets nothing on a stored fact no such
    * batch taught. */
   const bool onto_clean = out->reused && prov && outside_is_tainted(prov->outside) &&
                           !outside_is_tainted(seen.outside);
   /* Expiry the extraction model attached, for a new fact and a stored one
    * said again alike (a transient fact is often stored first by `remember`
    * and then restated): only ever set, never cleared, and kept whether or not
    * [memory] expire_enabled hides it. */
   if (!onto_clean) {
      const int64_t ref = (cand->expires_at && *cand->expires_at)
                              ? iso8601_parse_date_utc(cand->expires_at)
                              : 0;
      if (ref > 0) {
         const int64_t cutoff = ref + (int64_t)g_config.memory.expire_grace_days * 86400;
         memory_db_fact_set_expires_at(out->fact_id, st->user_id, cutoff);
         OLOG_INFO("memory_extraction: fact %lld set expires_at=%ld "
                   "(grace=%dd, origin=%s)",
                   (long long)out->fact_id, (long)cutoff, g_config.memory.expire_grace_days,
                   origin);
      }
   }

   /* The subject the fact is about, as the fact's entity.  Without one the
    * fact stays reachable by similarity, not through the graph.  A stored
    * fact said again keeps the subject it has; one with none gets it under
    * the expiry's rule. */
   const bool keeps_subject = out->reused &&
                              (onto_clean || !out->has_prior || out->prior.subject_entity_id != 0);
   int64_t subject_entity_id = 0;
   if (!keeps_subject && cand->subject && *cand->subject) {
      subject_entity_id = resolve_subject(st, cand->subject);
   }
   st->facts_total++;
   if (subject_entity_id > 0) {
      memory_db_fact_set_subject_entity(out->fact_id, st->user_id, subject_entity_id);
   } else if (!keeps_subject) {
      st->facts_null_subject++;
      OLOG_WARNING("memory_extraction: fact %lld stored with NULL subject_entity_id "
                   "(subject %s)",
                   (long long)out->fact_id,
                   cand->subject && *cand->subject ? "unresolved" : "missing");
   }

   if (!(opts && opts->no_relations)) {
      for (int r = 0; r < cand->n_rels; r++) {
         if (!c->rels[cand->first_rel + r].dropped) {
            store_relation(st, &c->rels[cand->first_rel + r], out->fact_id, origin, prov, out);
         }
      }
   }
   return SUCCESS;
}

void memory_store_close(memory_store_t *st) {
   if (!st) {
      return;
   }
   if (st->facts_total > 0) {
      OLOG_INFO("memory_extraction: store summary — %d facts processed, %d with NULL "
                "subject_entity_id (%.1f%%)",
                st->facts_total, st->facts_null_subject,
                100.0 * (double)st->facts_null_subject / (double)st->facts_total);
   }
   /* The entities the batch created that none of its facts, relations or
    * links ended up naming: noise nothing would ever remove. */
   int orphans = 0;
   if (memory_db_entity_delete_orphans(st->user_id, st->fresh, st->fresh_count, &orphans) ==
           MEMORY_DB_SUCCESS &&
       orphans > 0) {
      OLOG_INFO("memory_extraction: %d new entities nothing named were removed", orphans);
   }
   if (st->entity_count > 0) {
      memory_embeddings_invalidate_entity_cache_for_user(st->user_id);
   }
   for (int i = 0; i < st->stated_count; i++) {
      free(st->stated[i].value);
   }
   free(st);
}

int64_t memory_extraction_store_summary(int user_id,
                                        int64_t conversation_id,
                                        const char *session_id,
                                        struct json_object *root,
                                        int message_count,
                                        int duration_seconds,
                                        const memory_provenance_t *prov,
                                        int64_t created_at) {
   int64_t summary_id = 0;
   if (!root) {
      return 0;
   }
   /* Process summary */
   struct json_object *summary_obj, *topics_arr;
   if (json_object_object_get_ex(root, "summary", &summary_obj)) {
      const char *summary = json_object_get_string(summary_obj);

      /* Build topics string */
      char topics[MEMORY_TOPICS_MAX] = { 0 };
      if (json_object_object_get_ex(root, "topics", &topics_arr) &&
          json_object_is_type(topics_arr, json_type_array)) {
         int count = json_object_array_length(topics_arr);
         size_t toff = 0;
         size_t trem = MEMORY_TOPICS_MAX;
         for (int i = 0; i < count && trem > 1; i++) {
            const char *topic = json_object_get_string(json_object_array_get_idx(topics_arr, i));
            /* No substring filter — LLM-emitted topic string. */
            if (topic && topic[0] != '\0') {
               if (toff > 0) {
                  BUF_PRINTF(topics, toff, trem, ", ");
               }
               BUF_PRINTF(topics, toff, trem, "%s", topic);
            }
         }
      }

      /* No substring filter on summary — LLM-paraphrased timeline of the
       * conversation.  See trust-tier rationale in atlas
       * INJECTION_FILTER.md §"Filtering at the trust boundary, not after
       * paraphrase". */
      {
         int crc = memory_db_summary_create_at(user_id, session_id, summary, topics, "neutral",
                                               message_count, duration_seconds, prov, created_at,
                                               &summary_id);
         if (crc == MEMORY_DB_SUCCESS && summary_id > 0) {
            /* Embed-at-create so the semantic summary adapter sees this
             * row immediately.  Failure is silent — the recompute worker
             * picks up unembedded rows on next boot. */
            (void)memory_embeddings_embed_and_store_summary(user_id, summary_id, summary);
         }
         OLOG_INFO("memory_extraction: stored summary for session %s", session_id);
      }
   }

   /* Process title — auto-rename conversation if not locked (atomic check-and-set) */
   struct json_object *title_obj;
   if (json_object_object_get_ex(root, "title", &title_obj)) {
      const char *title = json_object_get_string(title_obj);
      if (title && title[0] != '\0' && conversation_id > 0) {
         char safe_title[48];
         safe_strscpy(safe_title, title);
         utf8_truncate(safe_title, 40);

         int rc = conv_db_auto_title(conversation_id, user_id, safe_title);
         if (rc == AUTH_DB_SUCCESS) {
#ifdef ENABLE_WEBUI
            webui_broadcast_conversation_renamed(user_id, conversation_id, safe_title);
#endif
            OLOG_INFO("memory_extraction: auto-titled conversation %lld",
                      (long long)conversation_id);
         }
      }
   }

   return summary_id;
}
