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
 * The memory graph over the WebSocket: get_memory_graph (built off the
 * service thread by memory_graph_submit, answered to each asking tab with its
 * own req), and the pushes that say it changed: memory_graph_changed and
 * memory_learned (strong overrides of the no-ops in memory_db_consolidation.c).
 * The graph is ids and each entity's name and type; get_memory_items reads the
 * text and details of the items it names (memory_items.h).
 */

#include <json-c/json.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "config/dawn_config.h"
#include "core/session_manager.h"
#include "logging.h"
#include "memory/memory_graph.h"
#include "memory/memory_items.h"
#include "webui/webui_handlers.h"
#include "webui/webui_internal.h"
#include "webui/webui_protocol.h"
#include "webui/webui_server.h"

#define RESPONSE_TYPE "get_memory_graph_response"

/* A waiter's cookie: this mark, then the request's req (no mark: it had none). */
#define COOKIE_HAS_REQ 'r'
_Static_assert(WEBUI_REQ_MAX + 2 <= MEMORY_GRAPH_COOKIE_MAX, "a req fits a waiter's cookie");

/* "entity:12345" and the like: a prefix and an int64. */
#define ITEM_ID_MAX 40

static json_object *item_id(const char *prefix, int64_t id) {
   char buf[ITEM_ID_MAX];
   snprintf(buf, sizeof(buf), "%s:%lld", prefix, (long long)id);
   return json_object_new_string(buf);
}

static const char *kind_prefix(memory_graph_kind_t kind) {
   switch (kind) {
      case MEMORY_GRAPH_ENTITY:
         return "entity";
      case MEMORY_GRAPH_FACT:
         return "fact";
      case MEMORY_GRAPH_SUMMARY:
         return "summary";
   }
   return "fact";
}

static void add_conversation(json_object *o, int64_t conversation_id) {
   if (conversation_id > 0) {
      json_object_object_add(o, "conversation_id", json_object_new_int64(conversation_id));
   }
}

/* The reply's payload, without req. */
static json_object *graph_payload(const memory_graph_t *g) {
   json_object *p = json_object_new_object();
   json_object_object_add(p, "success", json_object_new_boolean(1));
   json_object_object_add(p, "version", json_object_new_string(g->version));
   json_object_object_add(p, "truncated", json_object_new_boolean(g->truncated));

   json_object *entities = json_object_new_array_ext(g->n_entities);
   for (int i = 0; i < g->n_entities; i++) {
      const memory_graph_entity_t *e = &g->entities[i];
      json_object *o = json_object_new_object();
      json_object_object_add(o, "item_id", item_id("entity", e->id));
      json_object_object_add(o, "name", json_object_new_string(e->name));
      json_object_object_add(o, "entity_type", json_object_new_string(e->entity_type));
      if (e->self) {
         json_object_object_add(o, "self", json_object_new_boolean(1));
      }
      json_object_object_add(o, "fact_count", json_object_new_int(e->fact_count));
      json_object *ids = json_object_new_array_ext(e->fact_n);
      for (int k = 0; k < e->fact_n; k++) {
         json_object_array_add(ids, item_id("fact", g->entity_fact_ids[e->fact_off + k]));
      }
      json_object_object_add(o, "fact_ids", ids);
      json_object_array_add(entities, o);
   }
   json_object_object_add(p, "entities", entities);

   json_object *facts = json_object_new_array_ext(g->n_facts);
   for (int i = 0; i < g->n_facts; i++) {
      json_object *o = json_object_new_object();
      json_object_object_add(o, "item_id", item_id("fact", g->facts[i].id));
      add_conversation(o, g->facts[i].conversation_id);
      json_object_array_add(facts, o);
   }
   json_object_object_add(p, "facts", facts);

   json_object *relations = json_object_new_array_ext(g->n_relations);
   for (int i = 0; i < g->n_relations; i++) {
      const memory_graph_relation_t *r = &g->relations[i];
      json_object *o = json_object_new_object();
      json_object_object_add(o, "item_id", item_id("relation", r->id));
      json_object_object_add(o, "a", item_id("entity", r->a));
      json_object_object_add(o, "b", item_id("entity", r->b));
      if (r->fact_id > 0) {
         json_object_object_add(o, "fact_id", item_id("fact", r->fact_id));
      }
      add_conversation(o, r->conversation_id);
      json_object_array_add(relations, o);
   }
   json_object_object_add(p, "relations", relations);

   json_object *summaries = json_object_new_array_ext(g->n_summaries);
   for (int i = 0; i < g->n_summaries; i++) {
      json_object *o = json_object_new_object();
      json_object_object_add(o, "item_id", item_id("summary", g->summaries[i].id));
      add_conversation(o, g->summaries[i].conversation_id);
      json_object_array_add(summaries, o);
   }
   json_object_object_add(p, "summaries", summaries);

   json_object *similar = json_object_new_array_ext(g->n_similar);
   for (int i = 0; i < g->n_similar; i++) {
      const memory_graph_pair_t *pr = &g->similar[i];
      json_object *o = json_object_new_object();
      json_object_object_add(o, "a", item_id(kind_prefix(pr->a.kind), pr->a.id));
      json_object_object_add(o, "b", item_id(kind_prefix(pr->b.kind), pr->b.id));
      json_object_array_add(similar, o);
   }
   json_object_object_add(p, "similar", similar);
   return p;
}

static json_object *error_payload(const char *code, const char *message) {
   json_object *p = json_object_new_object();
   json_object_object_add(p, "success", json_object_new_boolean(0));
   json_object_object_add(p, "error_code", json_object_new_string(code));
   json_object_object_add(p, "error", json_object_new_string(message));
   return p;
}

/* The session @p session_id while it is still @p user_id's, retained; NULL
 * otherwise (gone, or logged in as someone else since). */
static session_t *session_of(uint32_t session_id, int user_id) {
   session_t *session = session_get(session_id);
   if (!session) {
      return NULL;
   }
   pthread_mutex_lock(&session->metrics_mutex);
   const int owner = session->metrics.user_id;
   pthread_mutex_unlock(&session->metrics_mutex);
   if (owner != user_id) {
      session_release(session);
      return NULL;
   }
   return session;
}

/* Each waiter's reply: @p payload with its own req (or none), to its tab. */
static void reply_each(int user_id,
                       json_object *payload,
                       const memory_graph_waiter_t *waiters,
                       int n) {
   json_object *frame = json_object_new_object();
   json_object_object_add(frame, "type", json_object_new_string(RESPONSE_TYPE));
   json_object_object_add(frame, "payload", payload);
   for (int i = 0; i < n; i++) {
      session_t *session = session_of(waiters[i].session_id, user_id);
      if (!session) {
         continue;
      }
      if (waiters[i].cookie[0] == COOKIE_HAS_REQ) {
         json_object_object_add(payload, "req", json_object_new_string(waiters[i].cookie + 1));
      } else {
         json_object_object_del(payload, "req");
      }
      const char *text = json_object_to_json_string_ext(frame, JSON_C_TO_STRING_PLAIN);
      char *copy = text ? strdup(text) : NULL;
      if (copy) {
         webui_send_session_json_take(session, copy);
      }
      session_release(session);
   }
   json_object_put(frame);
}

static void deliver_graph(int user_id,
                          const memory_graph_t *graph,
                          const memory_graph_waiter_t *waiters,
                          int n) {
   json_object *payload = graph ? graph_payload(graph)
                                : error_payload("FAILED", "Couldn't read memory. Try again.");
   if (graph) {
      OLOG_INFO("WebUI: memory graph for user %d: %d entities, %d facts, %d summaries, %d "
                "relations, %d similar%s, to %d request(s)",
                user_id, graph->n_entities, graph->n_facts, graph->n_summaries, graph->n_relations,
                graph->n_similar, graph->truncated ? " (truncated)" : "", n);
   }
   reply_each(user_id, payload, waiters, n);
}

/* @p payload as @p type to @p conn, with req when there is one; takes @p payload. */
static void send_reply(ws_connection_t *conn,
                       const char *type,
                       const char *req,
                       json_object *payload) {
   if (req) {
      json_object_object_add(payload, "req", json_object_new_string(req));
   }
   json_object *response = json_object_new_object();
   json_object_object_add(response, "type", json_object_new_string(type));
   json_object_object_add(response, "payload", payload);
   send_json_response(conn, response);
   json_object_put(response);
}

static void send_error(ws_connection_t *conn, const char *req, const char *code, const char *msg) {
   send_reply(conn, RESPONSE_TYPE, req, error_payload(code, msg));
}

/* An integer field of @p payload, or @p fallback when absent or not a number. */
static int int_field(json_object *payload, const char *key, int fallback) {
   json_object *v = NULL;
   if (!payload || !json_object_object_get_ex(payload, key, &v) ||
       !(json_object_is_type(v, json_type_int) || json_object_is_type(v, json_type_double))) {
      return fallback;
   }
   return json_object_get_int(v);
}

void handle_get_memory_graph(ws_connection_t *conn, struct json_object *payload) {
   if (!conn_require_auth(conn)) {
      return;
   }
   char req[WEBUI_REQ_MAX + 1];
   const bool has_req = webui_protocol_payload_req(payload, WEBUI_REQ_MAX, req, sizeof(req));
   if (!g_config.memory.enabled) {
      send_error(conn, has_req ? req : NULL, "MEMORY_DISABLED", "Memory is turned off.");
      return;
   }
   session_t *session = conn_get_session(conn);
   if (!session) {
      send_error(conn, has_req ? req : NULL, "FAILED", "Couldn't read memory. Try again.");
      return;
   }
   /* Built for the session's owner, which a reply is checked against too. */
   pthread_mutex_lock(&session->metrics_mutex);
   const int owner = session->metrics.user_id;
   pthread_mutex_unlock(&session->metrics_mutex);
   if (owner <= 0 || owner != conn->auth_user_id) {
      send_error(conn, has_req ? req : NULL, "FAILED", "Couldn't read memory. Try again.");
      return;
   }
   memory_graph_waiter_t w = { 0 };
   w.session_id = session->session_id;
   w.limit = int_field(payload, "limit", MEMORY_GRAPH_LIMIT_DEFAULT);
   w.facts_per_entity = int_field(payload, "facts_per_entity",
                                  MEMORY_GRAPH_FACTS_PER_ENTITY_DEFAULT);
   if (has_req) {
      w.cookie[0] = COOKIE_HAS_REQ;
      snprintf(w.cookie + 1, sizeof(w.cookie) - 1, "%s", req);
   }
   const int rc = memory_graph_submit(owner, &w, deliver_graph);
   if (rc == MEMORY_GRAPH_BUSY) {
      send_error(conn, has_req ? req : NULL, "BUSY",
                 "Memory is busy with other requests. Try again in a moment.");
   } else if (rc != SUCCESS) {
      send_error(conn, has_req ? req : NULL, "FAILED", "Couldn't read memory. Try again.");
   }
}

/* =============================================================================
 * get_memory_items: a few items by id, read inline (one primary-key read each)
 * ============================================================================= */

#define ITEMS_RESPONSE_TYPE "get_memory_items_response"

void handle_get_memory_items(ws_connection_t *conn, struct json_object *payload) {
   if (!conn_require_auth(conn)) {
      return;
   }
   char req_buf[WEBUI_REQ_MAX + 1];
   const char *req = webui_protocol_payload_req(payload, WEBUI_REQ_MAX, req_buf, sizeof(req_buf))
                         ? req_buf
                         : NULL;
   if (!g_config.memory.enabled) {
      send_reply(conn, ITEMS_RESPONSE_TYPE, req,
                 error_payload("MEMORY_DISABLED", "Memory is turned off."));
      return;
   }
   json_object *list = NULL;
   const int n = payload && json_object_object_get_ex(payload, "item_ids", &list) &&
                         json_object_is_type(list, json_type_array)
                     ? (int)json_object_array_length(list)
                     : 0;
   if (n < 1 || n > MEMORY_ITEMS_MAX) {
      send_reply(conn, ITEMS_RESPONSE_TYPE, req,
                 error_payload("INVALID_PARAM", "item_ids must list 1 to 50 item ids."));
      return;
   }
   _Static_assert(MEMORY_ITEMS_MAX == 50, "the error message names the limit");
   const char *ids[MEMORY_ITEMS_MAX];
   for (int i = 0; i < n; i++) {
      json_object *v = json_object_array_get_idx(list, (size_t)i);
      /* Not a string: no id, left out like a malformed one. */
      ids[i] = json_object_is_type(v, json_type_string) ? json_object_get_string(v) : "";
   }
   json_object *items = NULL;
   if (memory_items_read(conn->auth_user_id, ids, n, &items) != SUCCESS) {
      send_reply(conn, ITEMS_RESPONSE_TYPE, req,
                 error_payload("FAILED", "Couldn't read memory. Try again."));
      return;
   }
   json_object *p = json_object_new_object();
   json_object_object_add(p, "success", json_object_new_boolean(1));
   json_object_object_add(p, "items", items);
   send_reply(conn, ITEMS_RESPONSE_TYPE, req, p);
}

/* =============================================================================
 * Pushes (strong overrides of the no-ops in memory_db_consolidation.c)
 * ============================================================================= */

static void push(int user_id, const char *type, json_object *payload) {
   json_object *root = json_object_new_object();
   json_object_object_add(root, "type", json_object_new_string(type));
   json_object_object_add(root, "payload", payload);
   const int sent = webui_broadcast_json_to_user(user_id, root, true);
   OLOG_INFO("WebUI: Broadcast %s (user=%d) to %d client(s)", type, user_id, sent);
}

void memory_graph_changed_notify(int user_id) {
   if (user_id <= 0) {
      return;
   }
   char version[MEMORY_GRAPH_VERSION_MAX];
   memory_graph_bump_version();
   memory_graph_version(version, sizeof(version));
   json_object *payload = json_object_new_object();
   json_object_object_add(payload, "version", json_object_new_string(version));
   push(user_id, "memory_graph_changed", payload);
}

void memory_learned_notify(int user_id, const int64_t *fact_ids, int n) {
   if (user_id <= 0 || !fact_ids || n <= 0) {
      return;
   }
   char version[MEMORY_GRAPH_VERSION_MAX];
   memory_graph_bump_version();
   memory_graph_version(version, sizeof(version));
   json_object *payload = json_object_new_object();
   json_object *ids = json_object_new_array_ext(n);
   for (int i = 0; i < n; i++) {
      json_object_array_add(ids, item_id("fact", fact_ids[i]));
   }
   json_object_object_add(payload, "item_ids", ids);
   json_object_object_add(payload, "version", json_object_new_string(version));
   push(user_id, "memory_learned", payload);
}
