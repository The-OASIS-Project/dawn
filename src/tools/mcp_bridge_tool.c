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
 * MCP bridge: slot table + pre-generated trampolines + dispatch. Each upstream
 * MCP tool is registered as a native DAWN tool whose callback is a compile-time
 * trampoline that forwards to mcp_bridge_dispatch() with the owning slot. The
 * tool registry shallow-copies metadata, so all pointers handed to it point at
 * slot-owned storage in the static s_slots[] table (stable for process life).
 *
 * Heap-metadata deviation (std-H1): the design proposed heap-allocated metadata
 * for runtime-discovered tools. A fixed static slot array (cap 64) is simpler
 * and equally correct here: the registry copies the struct and the slot keeps
 * the pointed-to strings/params alive. No per-tool heap metadata is needed.
 */

#include <json-c/json.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "auth/auth_db.h"
#include "auth/auth_db_mcp.h"
#include "config/dawn_config.h"
#include "core/session_manager.h"
#include "dawn_error.h"
#include "llm/llm_tools.h"
#include "logging.h"
#include "tools/mcp_bridge.h"
#include "tools/mcp_bridge_schema.h"
#include "tools/mcp_client.h"
#include "tools/mcp_transport_http.h"
#include "tools/mcp_transport_http_sse.h"
#include "tools/tool_registry.h"

#ifdef DAWN_ENABLE_CODE_PROJECTS
#include "tools/code_project_db.h"
#include "tools/code_project_namemap.h"

/* Translate one clean identifier arg (LLM namespace) to cbm's path-derived graph
 * namespace in place. Only `project` and `qualified_name` carry the slug; bare
 * symbol names (function_name) and search patterns are left untouched. */
static void namemap_translate_arg(struct json_object *args, const char *key) {
   struct json_object *v = NULL;
   if (!json_object_object_get_ex(args, key, &v) || !json_object_is_type(v, json_type_string)) {
      return;
   }
   const char *clean = json_object_get_string(v);
   char graph[CONFIG_PATH_MAX];
   code_project_namemap_to_graph(clean, graph, sizeof(graph));
   if (graph[0] != '\0' && strcmp(graph, clean) != 0) {
      json_object_object_add(args, key, json_object_new_string(graph)); /* replaces existing key */
   }
}

/* Whether a cbm argument the model gave names a project @p uid may see: their
 * own or a global one.  `project` is the whole value; a `qualified_name` names
 * a project only before its first '.' (a bare one is a symbol, not a project).
 * Absent is fine; anything else (another user's project, an unknown name, a
 * failed lookup) is not, so a refusal doesn't tell which. */
static bool cbm_arg_visible(int64_t uid, struct json_object *args, const char *key, bool prefix) {
   struct json_object *v = NULL;
   if (!json_object_object_get_ex(args, key, &v)) {
      return true;
   }
   if (!json_object_is_type(v, json_type_string)) {
      return false;
   }
   const char *value = json_object_get_string(v);
   const char *dot = prefix ? strchr(value, '.') : NULL;
   if (prefix && dot == NULL) {
      return true;
   }
   const size_t len = dot != NULL ? (size_t)(dot - value) : strlen(value);
   char name[CODE_PROJECT_NAME_MAX];
   if (len == 0 || len >= sizeof(name)) {
      return false;
   }
   memcpy(name, value, len);
   name[len] = '\0';
   bool visible = false;
   return code_project_db_check_visible(uid, name, &visible) == AUTH_DB_SUCCESS && visible;
}
#endif

/* One registered bridged tool. */
typedef struct {
   bool in_use;
   bool dangerous;
   char server_alias[TOOL_NAME_MAX];
   char upstream_tool_name[TOOL_NAME_MAX];
   char dawn_tool_name[TOOL_NAME_MAX];
   mcp_client_t *client;
   char *description;      /* wrapped; owned */
   mcp_param_set_t params; /* owned (moved in at registration) */
} mcp_slot_t;

static mcp_slot_t s_slots[MCP_BRIDGE_MAX_SLOTS];
static int s_slot_count;
static pthread_mutex_t s_slots_mutex = PTHREAD_MUTEX_INITIALIZER;

/* One configured upstream server; owns the client for the bridge's lifetime.
 * The slot is kept even when the startup connect fails so the server can be
 * reconnected lazily on first use (e.g. a proxy still spawning its child at
 * boot). NOTE: a server's LLM-facing tools are registered only at startup, while
 * the tool registry is still unlocked (it locks after tools_register_all). A
 * lazy reconnect therefore restores the *connection* — enough for direct callers
 * like the code-graph provider — but cannot add tools to the locked registry;
 * those appear on the next daemon restart. */
typedef struct {
   char alias[MCP_SERVER_ALIAS_MAX];
   mcp_client_t *client;
   bool in_use;
   bool interrupted;      /* mcp_bridge_interrupt(): no more calls until shutdown */
   bool declared_gateway; /* config role = "agent_gateway" */
   bool agent_gateway;    /* declared, and its tools/list was a gateway's (kept) */
   bool mismatch_warned;  /* declared, but a tools/list wasn't a gateway's: said once */
} mcp_server_entry_t;

static mcp_server_entry_t s_servers[MCP_SERVERS_MAX];
static int s_server_count;

static char *mcp_bridge_dispatch(mcp_slot_t *slot,
                                 const char *action,
                                 char *value,
                                 int *should_respond);

/* --------------------------------------------------------------------------
 * Pre-generated trampolines (one per slot; cap = MCP_BRIDGE_MAX_SLOTS = 64)
 * -------------------------------------------------------------------------- */

#define MCP_TRAMPOLINE(N)                                    \
   static char *mcp_cb_##N(const char *a, char *v, int *r) { \
      return mcp_bridge_dispatch(&s_slots[N], a, v, r);      \
   }

/* clang-format off */
MCP_TRAMPOLINE(0)  MCP_TRAMPOLINE(1)  MCP_TRAMPOLINE(2)  MCP_TRAMPOLINE(3)
MCP_TRAMPOLINE(4)  MCP_TRAMPOLINE(5)  MCP_TRAMPOLINE(6)  MCP_TRAMPOLINE(7)
MCP_TRAMPOLINE(8)  MCP_TRAMPOLINE(9)  MCP_TRAMPOLINE(10) MCP_TRAMPOLINE(11)
MCP_TRAMPOLINE(12) MCP_TRAMPOLINE(13) MCP_TRAMPOLINE(14) MCP_TRAMPOLINE(15)
MCP_TRAMPOLINE(16) MCP_TRAMPOLINE(17) MCP_TRAMPOLINE(18) MCP_TRAMPOLINE(19)
MCP_TRAMPOLINE(20) MCP_TRAMPOLINE(21) MCP_TRAMPOLINE(22) MCP_TRAMPOLINE(23)
MCP_TRAMPOLINE(24) MCP_TRAMPOLINE(25) MCP_TRAMPOLINE(26) MCP_TRAMPOLINE(27)
MCP_TRAMPOLINE(28) MCP_TRAMPOLINE(29) MCP_TRAMPOLINE(30) MCP_TRAMPOLINE(31)
MCP_TRAMPOLINE(32) MCP_TRAMPOLINE(33) MCP_TRAMPOLINE(34) MCP_TRAMPOLINE(35)
MCP_TRAMPOLINE(36) MCP_TRAMPOLINE(37) MCP_TRAMPOLINE(38) MCP_TRAMPOLINE(39)
MCP_TRAMPOLINE(40) MCP_TRAMPOLINE(41) MCP_TRAMPOLINE(42) MCP_TRAMPOLINE(43)
MCP_TRAMPOLINE(44) MCP_TRAMPOLINE(45) MCP_TRAMPOLINE(46) MCP_TRAMPOLINE(47)
MCP_TRAMPOLINE(48) MCP_TRAMPOLINE(49) MCP_TRAMPOLINE(50) MCP_TRAMPOLINE(51)
MCP_TRAMPOLINE(52) MCP_TRAMPOLINE(53) MCP_TRAMPOLINE(54) MCP_TRAMPOLINE(55)
MCP_TRAMPOLINE(56) MCP_TRAMPOLINE(57) MCP_TRAMPOLINE(58) MCP_TRAMPOLINE(59)
MCP_TRAMPOLINE(60) MCP_TRAMPOLINE(61) MCP_TRAMPOLINE(62) MCP_TRAMPOLINE(63)
    /* clang-format on */

    static const tool_callback_fn s_trampolines[MCP_BRIDGE_MAX_SLOTS] = {
       mcp_cb_0,  mcp_cb_1,  mcp_cb_2,  mcp_cb_3,  mcp_cb_4,  mcp_cb_5,  mcp_cb_6,  mcp_cb_7,
       mcp_cb_8,  mcp_cb_9,  mcp_cb_10, mcp_cb_11, mcp_cb_12, mcp_cb_13, mcp_cb_14, mcp_cb_15,
       mcp_cb_16, mcp_cb_17, mcp_cb_18, mcp_cb_19, mcp_cb_20, mcp_cb_21, mcp_cb_22, mcp_cb_23,
       mcp_cb_24, mcp_cb_25, mcp_cb_26, mcp_cb_27, mcp_cb_28, mcp_cb_29, mcp_cb_30, mcp_cb_31,
       mcp_cb_32, mcp_cb_33, mcp_cb_34, mcp_cb_35, mcp_cb_36, mcp_cb_37, mcp_cb_38, mcp_cb_39,
       mcp_cb_40, mcp_cb_41, mcp_cb_42, mcp_cb_43, mcp_cb_44, mcp_cb_45, mcp_cb_46, mcp_cb_47,
       mcp_cb_48, mcp_cb_49, mcp_cb_50, mcp_cb_51, mcp_cb_52, mcp_cb_53, mcp_cb_54, mcp_cb_55,
       mcp_cb_56, mcp_cb_57, mcp_cb_58, mcp_cb_59, mcp_cb_60, mcp_cb_61, mcp_cb_62, mcp_cb_63,
    };

/* --------------------------------------------------------------------------
 * Dispatch
 * -------------------------------------------------------------------------- */

/* Every dispatch_error() call site is a genuine hard failure (tool unavailable,
 * auth required, access/admin denied), so prepend TOOL_RESULT_ERROR_MARK here
 * once to red the WebUI tool pill. The mark is stripped before the text reaches
 * the LLM (see TOOL_DEVELOPMENT_GUIDE.md § Signaling a Failure). */
static char *dispatch_error(int *should_respond, const char *msg) {
   if (should_respond != NULL) {
      *should_respond = 1;
   }
   size_t len = strlen(msg);
   char *out = malloc(len + 2);
   if (out == NULL) {
      return NULL;
   }
   out[0] = TOOL_RESULT_ERROR_MARK[0];
   memcpy(out + 1, msg, len + 1);
   return out;
}

/*
 * Forward one LLM tool call to the upstream MCP server via tools/call.
 *
 * ARG DELIVERY: prefer the executor's raw-args hook (the original typed JSON the
 * LLM sent), which the (action, value) packing flattens lossily. Fall back to
 * `value` when there is no executor context (e.g. the unit test invokes the
 * callback directly with JSON in `value`).
 */
static char *mcp_bridge_dispatch(mcp_slot_t *slot,
                                 const char *action,
                                 char *value,
                                 int *should_respond) {
   (void)action; /* MCP tools/call has no separate action; all args are in the JSON object */

   if (slot == NULL || !slot->in_use || slot->client == NULL) {
      return dispatch_error(should_respond, "MCP tool is not available.");
   }

   /* Fail closed: bridged MCP tools require an authenticated user session. The
    * registry's tool_get_current_user_id() falls back to the default voice user
    * when no session context is set, which would let any non-session caller bypass both gates
    * below (sec-S1). */
   session_t *cmd_sess = session_get_command_context();
   if (cmd_sess == NULL || session_effective_user_id(cmd_sess) <= 0) {
      return dispatch_error(should_respond, "MCP tools require an authenticated user session.");
   }
   int64_t uid = cmd_sess->metrics.user_id;

   /* Per-call MCP access re-check (sec-H4): visibility can change mid-session. */
   bool allowed = false;
   if (auth_db_mcp_check_access(uid, slot->server_alias, &allowed) != AUTH_DB_SUCCESS || !allowed) {
      OLOG_WARNING("MCP bridge: user %lld denied access to server '%s'", (long long)uid,
                   slot->server_alias);
      return dispatch_error(should_respond, "Access to this MCP server is not enabled for you.");
   }

   /* cbm dangerous-tool denylist (sec-M1): admin-only invocation. */
   if (slot->dangerous) {
      bool is_admin = false;
      if (auth_db_mcp_user_is_admin(uid, &is_admin) != AUTH_DB_SUCCESS || !is_admin) {
         OLOG_WARNING("MCP bridge: non-admin user %lld blocked from dangerous tool '%s'",
                      (long long)uid, slot->dawn_tool_name);
         return dispatch_error(should_respond, "This MCP tool is restricted to administrators.");
      }
   }

   /* Build tools/call params: { "name": <upstream>, "arguments": <args> }. */
   const char *args_json = llm_tools_current_raw_args();
   if (args_json == NULL) {
      args_json = value; /* no executor context (unit test path) */
   }
   struct json_object *p = json_object_new_object();
   json_object_object_add(p, "name", json_object_new_string(slot->upstream_tool_name));
   struct json_object *args = (args_json != NULL && args_json[0] != '\0')
                                  ? json_tokener_parse(args_json)
                                  : NULL;
   if (args == NULL || !json_object_is_type(args, json_type_object)) {
      if (args != NULL) {
         json_object_put(args);
      }
      args = json_object_new_object();
   }
   /* Who the caller is comes from DAWN, never from a model's arguments. */
   json_object_object_del(args, "dawn_user_id");

#ifdef DAWN_ENABLE_CODE_PROJECTS
   /* Auto-fill `project` from the session's active project for cbm tools when the
    * LLM omitted it, after re-checking the user can still see that project
    * (sec-H4 per-call visibility). Then translate the LLM's clean identifiers
    * into cbm's path-derived namespace so the on-disk slug/paths never have to be
    * known (or seen) by the LLM (the result is scrubbed symmetrically below). */
   if (strcmp(slot->server_alias, "cbm") == 0) {
      /* A project the model names is checked like the one filled in below:
       * cbm holds every user's graphs. */
      if (!cbm_arg_visible(uid, args, "project", false) ||
          !cbm_arg_visible(uid, args, "qualified_name", true)) {
         json_object_put(args);
         json_object_put(p);
         return dispatch_error(should_respond, "No such project.");
      }
      struct json_object *existing = NULL;
      if (!json_object_object_get_ex(args, "project", &existing)) {
         char active[64] = { 0 };
         pthread_mutex_lock(&cmd_sess->llm_config_mutex);
         snprintf(active, sizeof(active), "%s", cmd_sess->active_project_name);
         pthread_mutex_unlock(&cmd_sess->llm_config_mutex);
         bool visible = false;
         if (active[0] != '\0' &&
             code_project_db_check_visible(uid, active, &visible) == AUTH_DB_SUCCESS && visible) {
            json_object_object_add(args, "project", json_object_new_string(active));
         }
      }
      namemap_translate_arg(args, "project");
      namemap_translate_arg(args, "qualified_name");
   }
#endif

   json_object_object_add(p, "arguments", args);

   char *result = NULL;
   int rc = mcp_client_call(slot->client, "tools/call", json_object_to_json_string(p), 0, NULL,
                            NULL, &result);
   json_object_put(p);

   if (should_respond != NULL) {
      *should_respond = 1;
   }
   /* The tool's own failure (isError) is still its text: the model reads why,
    * marked as an error. */
   const bool tool_error = rc == MCP_ERR_TOOL && result != NULL;
   if ((rc == SUCCESS || tool_error) && result != NULL) {
#ifdef DAWN_ENABLE_CODE_PROJECTS
      /* Strip cbm's graph-name prefix and absolute source_root paths out of the
       * result so no slug or filesystem layout reaches the LLM (symmetric with
       * the outbound translation above). */
      if (strcmp(slot->server_alias, "cbm") == 0) {
         char *scrubbed = code_project_namemap_scrub(result);
         if (scrubbed != NULL) {
            free(result);
            result = scrubbed;
         }
      }
#endif
      if (tool_error) {
         const size_t len = strlen(TOOL_RESULT_ERROR_MARK) + strlen(result) + 1;
         char *marked = malloc(len);
         if (marked != NULL) {
            snprintf(marked, len, "%s%s", TOOL_RESULT_ERROR_MARK, result);
         }
         free(result);
         return marked ? marked : strdup(TOOL_RESULT_ERROR_MARK "MCP tool reported an error.");
      }
      return result;
   }
   free(result);
   OLOG_ERROR("MCP bridge: tools/call '%s' on '%s' failed (rc=%d)", slot->upstream_tool_name,
              slot->server_alias, rc);
   return strdup(TOOL_RESULT_ERROR_MARK "MCP tool call failed.");
}

/* --------------------------------------------------------------------------
 * Registration
 * -------------------------------------------------------------------------- */

size_t mcp_bridge_result_size_hint(struct json_object *tool) {
   struct json_object *meta = NULL;
   struct json_object *hint = NULL;
   if (!tool || !json_object_object_get_ex(tool, "_meta", &meta) ||
       !json_object_is_type(meta, json_type_object) ||
       !json_object_object_get_ex(meta, "anthropic/maxResultSizeChars", &hint) ||
       !json_object_is_type(hint, json_type_int)) {
      return 0;
   }
   const int64_t chars = json_object_get_int64(hint);
   if (chars <= 0) {
      return 0;
   }
   return (uint64_t)chars < MCP_BRIDGE_MAX_RESULT_CHARS ? (size_t)chars
                                                        : MCP_BRIDGE_MAX_RESULT_CHARS;
}

int mcp_bridge_register_tool(mcp_client_t *client,
                             const char *server_alias,
                             const char *upstream_tool_name,
                             const char *dawn_tool_name,
                             const char *description,
                             mcp_param_set_t *params,
                             bool dangerous,
                             tool_action_kind_t kind,
                             size_t max_result_chars) {
   if (client == NULL || server_alias == NULL || upstream_tool_name == NULL ||
       dawn_tool_name == NULL || params == NULL) {
      return FAILURE;
   }

   pthread_mutex_lock(&s_slots_mutex);
   if (s_slot_count >= MCP_BRIDGE_MAX_SLOTS) {
      pthread_mutex_unlock(&s_slots_mutex);
      OLOG_ERROR("MCP bridge: slot table full (%d)", MCP_BRIDGE_MAX_SLOTS);
      return FAILURE;
   }
   int idx = s_slot_count;
   mcp_slot_t *slot = &s_slots[idx];
   memset(slot, 0, sizeof(*slot));
   slot->dangerous = dangerous;
   slot->client = client;
   snprintf(slot->server_alias, sizeof(slot->server_alias), "%s", server_alias);
   snprintf(slot->upstream_tool_name, sizeof(slot->upstream_tool_name), "%s", upstream_tool_name);
   snprintf(slot->dawn_tool_name, sizeof(slot->dawn_tool_name), "%s", dawn_tool_name);
   slot->description = mcp_schema_wrap_description(server_alias, description);
   /* Move ownership: null the source set immediately (not just on success) so the
    * failure path below frees it exactly once. Otherwise both the slot and the
    * caller free the same array -> double free (only reachable when the registry
    * rejects the insert, e.g. locked/full/duplicate). */
   slot->params = *params;
   params->params = NULL;
   params->param_count = 0;

   tool_metadata_t meta;
   memset(&meta, 0, sizeof(meta));
   meta.name = slot->dawn_tool_name;
   meta.device_string = slot->dawn_tool_name;
   meta.description = slot->description;
   meta.params = slot->params.params;
   meta.param_count = slot->params.param_count;
   meta.device_type = TOOL_DEVICE_TYPE_GETTER;
   meta.results = TOOL_RESULTS_OUTSIDE; /* an upstream server's text */
   /* What an upstream tool does is the server's claim, not something DAWN can
    * check: its kind comes from mcp_bridge_tool_kind(). */
   meta.default_kind = kind;
   /* tool_capability_t is a set of flags; any OR of them is valid */
   // NOLINTNEXTLINE(clang-analyzer-optin.core.EnumCastOutOfRange)
   meta.capabilities = TOOL_CAP_NETWORK | (dangerous ? TOOL_CAP_DANGEROUS : TOOL_CAP_NONE);
   meta.default_local = true;
   meta.default_remote = true;
   meta.callback = s_trampolines[idx];
   meta.max_result_chars = max_result_chars < MCP_BRIDGE_MAX_RESULT_CHARS
                               ? max_result_chars
                               : MCP_BRIDGE_MAX_RESULT_CHARS;
   if (tool_registry_register(&meta) != SUCCESS) {
      OLOG_ERROR("MCP bridge: failed to register tool '%s'", dawn_tool_name);
      free(slot->description);
      slot->description = NULL;
      mcp_param_set_free(&slot->params);
      memset(slot, 0, sizeof(*slot));
      pthread_mutex_unlock(&s_slots_mutex);
      return FAILURE;
   }

   slot->in_use = true;
   s_slot_count++;
   pthread_mutex_unlock(&s_slots_mutex);

   OLOG_INFO("MCP bridge: registered tool '%s' (server '%s'%s)", dawn_tool_name, server_alias,
             dangerous ? ", dangerous" : "");
   return SUCCESS;
}

/* --------------------------------------------------------------------------
 * Lifecycle
 * -------------------------------------------------------------------------- */

/* cbm mutating-tool denylist (sec-M1): registered TOOL_CAP_DANGEROUS + admin-only
 * invocation. Matched on the upstream tool name. */
static bool is_dangerous_tool(const char *upstream_name) {
   static const char *const denylist[] = { "index_repository", "delete_project", "manage_adr",
                                           NULL };
   for (int i = 0; denylist[i] != NULL; i++) {
      if (strcmp(upstream_name, denylist[i]) == 0) {
         return true;
      }
   }
   return false;
}

/* cbm's lookups, by upstream name.  DAWN knows the cbm server (alias "cbm", as
 * code projects call it): these only query its code graph, so they read.  A cbm
 * tool on neither this list nor the denylist acts until it is added here. */
static bool is_cbm_lookup_tool(const char *upstream_name) {
   static const char *const lookups[] = { "search_graph",     "query_graph",
                                          "trace_path",       "get_code_snippet",
                                          "get_graph_schema", "get_architecture",
                                          "search_code",      NULL };
   for (int i = 0; lookups[i] != NULL; i++) {
      if (strcmp(upstream_name, lookups[i]) == 0) {
         return true;
      }
   }
   return false;
}

tool_action_kind_t mcp_bridge_tool_kind(const char *alias, const char *upstream, bool read_only) {
   if (is_dangerous_tool(upstream)) {
      return TOOL_KIND_ACT;
   }
   if (strcmp(alias, "cbm") == 0) {
      return is_cbm_lookup_tool(upstream) ? TOOL_KIND_READ : TOOL_KIND_ACT;
   }
   /* Another server: the operator's word.  read_only says it changes nothing,
    * not that it never reaches the hosts a call names, so a fetch. */
   return read_only ? TOOL_KIND_FETCH : TOOL_KIND_ACT;
}

/* Tools intentionally NOT exposed to the LLM because a native DAWN tool already
 * covers them with cleaner output. cbm's list_projects duplicates the native
 * `code_project list` (clean names + per-user visibility scoping), so hide it to
 * avoid the dual-tool confusion. Internal callers (e.g. the namemap capture) use
 * mcp_bridge_call_tool, which bypasses the registry, so they are unaffected. */
static bool is_hidden_tool(const char *alias, const char *upstream_name) {
#ifdef DAWN_ENABLE_CODE_PROJECTS
   if (strcmp(alias, "cbm") == 0 && strcmp(upstream_name, "list_projects") == 0) {
      return true;
   }
#else
   (void)alias;
   (void)upstream_name;
#endif
   return false;
}

/* The `tools` array of a connected server's tools/list, parsed (caller puts
 * *root_out), or NULL. */
static struct json_object *server_tools(mcp_client_t *client, struct json_object **root_out) {
   *root_out = NULL;
   char *tools_json = mcp_client_tools_json_dup(client);
   if (tools_json == NULL) {
      return NULL;
   }
   struct json_object *root = json_tokener_parse(tools_json);
   free(tools_json);
   struct json_object *tools = NULL;
   if (root == NULL || !json_object_object_get_ex(root, "tools", &tools) ||
       !json_object_is_type(tools, json_type_array)) {
      if (root != NULL) {
         json_object_put(root);
      }
      return NULL;
   }
   *root_out = root;
   return tools;
}

/* A server declared a gateway whose tools/list is a gateway's is marked one
 * (kept until shutdown); a declared server listing other tools is said. */
static bool note_agent_gateway(const char *alias, bool declared, struct json_object *tools) {
   if (!declared) {
      return false;
   }
   const bool gateway = mcp_schema_is_agent_gateway(tools);
   bool warn = false;
   pthread_mutex_lock(&s_slots_mutex);
   for (int i = 0; i < s_server_count; i++) {
      if (s_servers[i].in_use && strcmp(s_servers[i].alias, alias) == 0) {
         if (gateway) {
            s_servers[i].agent_gateway = true;
         } else {
            warn = !s_servers[i].mismatch_warned;
            s_servers[i].mismatch_warned = true;
         }
         break;
      }
   }
   pthread_mutex_unlock(&s_slots_mutex);
   if (warn) {
      OLOG_WARNING("MCP bridge: server '%s' is declared an agent gateway but doesn't list "
                   "task_start and task_events",
                   alias);
   }
   return gateway;
}

/* Register every tool from a connected server's cached tools/list result. A
 * server that is or looks like an agent gateway has none registered: its tools
 * are for DAWN's coding-agent code only. */
static void register_server_tools(const char *alias,
                                  bool declared_gateway,
                                  bool read_only,
                                  mcp_client_t *client) {
   struct json_object *root = NULL;
   struct json_object *tools = server_tools(client, &root);
   if (tools == NULL) {
      OLOG_WARNING("MCP bridge: server '%s' tools/list missing or not understood", alias);
      return;
   }
   if (declared_gateway || mcp_schema_is_agent_gateway(tools)) {
      const bool gateway = note_agent_gateway(alias, declared_gateway, tools);
      OLOG_INFO("MCP bridge: server '%s' %s; none of its tools go to the model", alias,
                gateway            ? "is an agent gateway"
                : declared_gateway ? "is declared an agent gateway"
                                   : "looks like an agent gateway but isn't declared one");
      json_object_put(root);
      return;
   }

   int registered = 0;
   int n = json_object_array_length(tools);
   for (int i = 0; i < n; i++) {
      struct json_object *tool = json_object_array_get_idx(tools, i);
      struct json_object *name_obj = NULL;
      if (tool == NULL || !json_object_object_get_ex(tool, "name", &name_obj)) {
         continue;
      }
      const char *upstream = json_object_get_string(name_obj);
      if (upstream == NULL || upstream[0] == '\0') {
         continue;
      }
      if (is_hidden_tool(alias, upstream)) {
         OLOG_INFO("MCP bridge: hiding '%s/%s' from the LLM (covered by native code_project)",
                   alias, upstream);
         continue;
      }
      struct json_object *desc_obj = NULL;
      const char *description = json_object_object_get_ex(tool, "description", &desc_obj)
                                    ? json_object_get_string(desc_obj)
                                    : "";
      struct json_object *schema = NULL;
      json_object_object_get_ex(tool, "inputSchema", &schema);
      if (mcp_schema_takes_user_id(schema)) {
         OLOG_WARNING("MCP bridge: not offering '%s/%s' (it takes dawn_user_id)", alias, upstream);
         continue;
      }

      mcp_param_set_t params = { 0 };
      if (mcp_schema_translate(schema, upstream, &params) != SUCCESS) {
         OLOG_WARNING("MCP bridge: skipping tool '%s/%s' (schema rejected)", alias, upstream);
         continue;
      }

      char dawn_name[TOOL_NAME_MAX];
      snprintf(dawn_name, sizeof(dawn_name), "%s_%s", alias, upstream);

      if (mcp_bridge_register_tool(client, alias, upstream, dawn_name, description, &params,
                                   is_dangerous_tool(upstream),
                                   mcp_bridge_tool_kind(alias, upstream, read_only),
                                   mcp_bridge_result_size_hint(tool)) == SUCCESS) {
         registered++;
      } else {
         mcp_param_set_free(&params); /* register failed: reclaim (move didn't happen) */
      }
   }
   json_object_put(root);
   OLOG_INFO("MCP bridge: registered %d tool(s) from server '%s'", registered, alias);
}

/** A server's bearer token from secrets.toml [secrets.mcp], by name, or NULL. */
static const char *mcp_secret(const char *name) {
   for (int i = 0; i < g_secrets.mcp_count && i < MCP_SECRETS_MAX; i++) {
      if (strcmp(g_secrets.mcp[i].name, name) == 0 && g_secrets.mcp[i].token[0] != '\0') {
         return g_secrets.mcp[i].token;
      }
   }
   return NULL;
}

int mcp_bridge_init(void) {
   const dawn_config_t *cfg = config_get();
   if (cfg == NULL || !cfg->mcp.enabled) {
      return SUCCESS; /* bridge disabled */
   }

   for (int i = 0; i < cfg->mcp.server_count && i < MCP_SERVERS_MAX; i++) {
      const mcp_server_config_t *srv = &cfg->mcp.servers[i];
      if (!srv->enabled) {
         continue;
      }
      /* Every admin gets each configured server out of the box, whether or not
       * it is up now (config requires an alias only on an enabled server). */
      if (srv->alias[0] != '\0' && auth_db_is_ready()) {
         auth_db_mcp_grant_all_admins(srv->alias);
      }
      if (s_server_count >= MCP_SERVERS_MAX) {
         break;
      }

      /* Bearer token: the env var named in config if it has a value, else the
       * [secrets.mcp] entry. A configured source that yields nothing is said. */
      const char *token = NULL;
      if (srv->auth_bearer_env[0] != '\0') {
         token = getenv(srv->auth_bearer_env);
         if (token != NULL && token[0] == '\0') {
            token = NULL;
         }
         if (token == NULL) {
            OLOG_WARNING("MCP %s: env %s is not set", srv->alias, srv->auth_bearer_env);
         }
      }
      if (token == NULL && srv->auth_bearer_token_secret[0] != '\0') {
         token = mcp_secret(srv->auth_bearer_token_secret);
         if (token == NULL) {
            OLOG_WARNING("MCP %s: no token '%s' in [secrets.mcp] of secrets.toml", srv->alias,
                         srv->auth_bearer_token_secret);
         }
      }

      mcp_client_opts_t opts = {
         .name = srv->alias,
         .transport_factory = strcmp(srv->transport, "http") == 0 ? mcp_transport_http_create
                                                                  : mcp_transport_http_sse_create,
         .url = srv->url,
         .bearer_token = token,
         .tls_verify = srv->tls_verify,
         .connect_timeout_seconds = srv->request_timeout_seconds,
         .idle_close_seconds = srv->idle_close_seconds,
         .request_timeout_ms = (srv->request_timeout_seconds > 0 ? srv->request_timeout_seconds
                                                                 : 30) *
                               1000L,
         .client_name = "DAWN",
         .client_version = "1.0",
      };
      mcp_client_t *client = mcp_client_create(&opts);
      if (client == NULL) {
         OLOG_WARNING("MCP bridge: failed to create client for server '%s'", srv->alias);
         continue;
      }

      /* Register the slot up front, regardless of the connect outcome: a server
       * that isn't ready at startup (e.g. mcp-proxy still spawning its stdio
       * child) must remain reconnectable. Destroying it here would lose it until
       * a full daemon restart and make `dawn-admin mcp reset` a no-op for it. */
      int idx = s_server_count;
      snprintf(s_servers[idx].alias, sizeof(s_servers[idx].alias), "%s", srv->alias);
      s_servers[idx].client = client;
      s_servers[idx].in_use = true;
      s_servers[idx].declared_gateway = strcmp(srv->role, MCP_SERVER_ROLE_AGENT_GATEWAY) == 0;
      s_server_count++;

      /* Register tools only here, at startup, while the registry is still
       * unlocked. A later lazy reconnect cannot add tools (see mcp_server_entry_t
       * note), so this is the one chance to expose this server's LLM tools. */
      if (mcp_client_connect(client) == SUCCESS) {
         register_server_tools(srv->alias, s_servers[idx].declared_gateway,
                               strcmp(srv->capabilities, "read_only") == 0, client);
      } else {
         OLOG_WARNING("MCP bridge: server '%s' (%s) not ready at startup; will connect on "
                      "first use",
                      srv->alias, srv->url);
      }
   }

   int connected = 0;
   for (int i = 0; i < s_server_count; i++) {
      if (s_servers[i].in_use && mcp_client_state(s_servers[i].client) == MCP_STATE_CONNECTED) {
         connected++;
      }
   }
   OLOG_INFO("MCP bridge: %d configured server(s), %d connected", s_server_count, connected);

#ifdef DAWN_ENABLE_CODE_PROJECTS
   /* The cbm name-translation map (clean project name <-> cbm path slug).  A
    * no-op if cbm isn't up; a later lazy reconnect builds it (see
    * mcp_bridge_ensure_connected). */
   if (auth_db_is_ready()) {
      code_project_namemap_capture();
   }
#endif
   return SUCCESS;
}

void mcp_bridge_shutdown(void) {
   pthread_mutex_lock(&s_slots_mutex);
   for (int i = 0; i < s_slot_count; i++) {
      mcp_slot_t *slot = &s_slots[i];
      if (!slot->in_use) {
         continue;
      }
      free(slot->description);
      slot->description = NULL;
      mcp_param_set_free(&slot->params);
      slot->in_use = false;
   }
   s_slot_count = 0;
   pthread_mutex_unlock(&s_slots_mutex);

   /* Shut down + free the clients the bridge owns (registered tools that still
    * reference them are torn down with the registry at process exit). Held under
    * the slots mutex so a concurrent call_tool/reconnect can't read a freed
    * client pointer from the table (sec-S4). */
   pthread_mutex_lock(&s_slots_mutex);
   for (int i = 0; i < s_server_count; i++) {
      if (s_servers[i].in_use && s_servers[i].client != NULL) {
         mcp_client_destroy(s_servers[i].client);
         s_servers[i].client = NULL;
         s_servers[i].in_use = false;
      }
   }
   s_server_count = 0;
   pthread_mutex_unlock(&s_slots_mutex);
}

int mcp_bridge_status_text(char *out, size_t out_len, int *bytes_written_out) {
   if (out == NULL || out_len == 0) {
      return FAILURE;
   }
   int off = 0;
   pthread_mutex_lock(&s_slots_mutex);
   if (s_server_count == 0) {
      off = snprintf(out, out_len, "MCP bridge: no servers connected.\n");
   } else {
      for (int i = 0; i < s_server_count && off < (int)out_len; i++) {
         int tools = 0;
         for (int j = 0; j < s_slot_count; j++) {
            if (s_slots[j].in_use && strcmp(s_slots[j].server_alias, s_servers[i].alias) == 0) {
               tools++;
            }
         }
         const char *state;
         switch (mcp_client_state(s_servers[i].client)) {
            case MCP_STATE_CONNECTED:
               state = "connected";
               break;
            case MCP_STATE_DISABLED:
               state = "disabled";
               break;
            case MCP_STATE_DISCONNECTED:
               state = "disconnected";
               break;
            default:
               state = "connecting";
               break;
         }
         off += snprintf(out + off, out_len - off, "%s: %s, %d tool(s)%s\n", s_servers[i].alias,
                         state, tools,
                         s_servers[i].agent_gateway ? " (agent gateway)"
                         : s_servers[i].declared_gateway
                             ? " (declared agent gateway, not confirmed)"
                             : "");
      }
   }
   pthread_mutex_unlock(&s_slots_mutex);
   if (bytes_written_out != NULL) {
      *bytes_written_out = off;
   }
   return SUCCESS;
}

int mcp_bridge_reconnect(int *connected_out) {
   /* Snapshot the client pointers under the lock so a concurrent shutdown or
    * call_tool can't tear the table out from under us (sec-S4), then run the
    * blocking reset/connect without holding the lock. Restores connectivity for
    * servers that were down at startup; it does not (re)register tools — the
    * registry is locked post-init (see mcp_server_entry_t note). */
   mcp_client_t *clients[MCP_SERVERS_MAX];
   int n = 0;
   pthread_mutex_lock(&s_slots_mutex);
   for (int i = 0; i < s_server_count; i++) {
      if (s_servers[i].in_use && s_servers[i].client != NULL) {
         clients[n++] = s_servers[i].client;
      }
   }
   pthread_mutex_unlock(&s_slots_mutex);

   int connected = 0;
   for (int i = 0; i < n; i++) {
      mcp_client_reset(clients[i]);
      if (mcp_client_connect(clients[i]) == SUCCESS) {
         connected++;
      }
   }
   if (connected_out != NULL) {
      *connected_out = connected;
   }
   return SUCCESS;
}

int mcp_bridge_interrupt(const char *server_alias) {
   if (server_alias == NULL) {
      return FAILURE;
   }
   mcp_client_t *client = NULL;
   pthread_mutex_lock(&s_slots_mutex);
   for (int i = 0; i < s_server_count; i++) {
      if (s_servers[i].in_use && strcmp(s_servers[i].alias, server_alias) == 0) {
         s_servers[i].interrupted = true; /* latched: no call reconnects it */
         client = s_servers[i].client;
         break;
      }
   }
   pthread_mutex_unlock(&s_slots_mutex);
   if (client == NULL) {
      return FAILURE;
   }
   /* Fails every call in flight and stops the transport (an http POST aborts).
    * The client is freed only by mcp_bridge_shutdown(), so it outlives this. */
   mcp_client_shutdown(client);
   return SUCCESS;
}

int mcp_bridge_ensure_connected(const char *server_alias) {
   if (server_alias == NULL) {
      return FAILURE;
   }
   if (mcp_bridge_server_connected(server_alias) == SUCCESS) {
      return SUCCESS; /* fast path: already connected, no blocking work */
   }

   /* Disconnected (or never connected at startup). Find the slot, then run the
    * blocking connect without holding the slot lock. mcp_client_connect() is
    * internally serialized, so a concurrent caller racing the same server is
    * safe — the loser observes CONNECTED and returns immediately. Connectivity
    * is all that's restored here; tool registration happened (or didn't) at
    * startup and cannot be redone against the locked registry. */
   mcp_client_t *client = NULL;
   pthread_mutex_lock(&s_slots_mutex);
   for (int i = 0; i < s_server_count; i++) {
      if (s_servers[i].in_use && strcmp(s_servers[i].alias, server_alias) == 0 &&
          !s_servers[i].interrupted) {
         client = s_servers[i].client;
         break;
      }
   }
   pthread_mutex_unlock(&s_slots_mutex);
   if (client == NULL) {
      return FAILURE; /* not a configured server */
   }
   if (mcp_client_connect(client) != SUCCESS) {
      return FAILURE;
   }

#ifdef DAWN_ENABLE_CODE_PROJECTS
   /* A cbm that comes up via lazy reconnect (down at boot) needs its
    * name-translation map rebuilt — the startup capture only fired once, when
    * cbm wasn't up. Without this the map stays empty and the LLM must use
    * raw cbm graph slugs. Only the slow path reaches here (the fast path above
    * returns on an already-connected server), so this runs once per reconnect,
    * not per call; the nested call_tool inside capture hits the fast path, so no
    * recursion. */
   if (strcmp(server_alias, "cbm") == 0) {
      code_project_namemap_capture();
   }
#endif
   return SUCCESS;
}

int mcp_bridge_server_connected(const char *server_alias) {
   if (server_alias == NULL) {
      return FAILURE;
   }
   int connected = FAILURE;
   pthread_mutex_lock(&s_slots_mutex);
   for (int i = 0; i < s_server_count; i++) {
      if (s_servers[i].in_use && strcmp(s_servers[i].alias, server_alias) == 0) {
         if (mcp_client_state(s_servers[i].client) == MCP_STATE_CONNECTED) {
            connected = SUCCESS;
         }
         break;
      }
   }
   pthread_mutex_unlock(&s_slots_mutex);
   return connected;
}

int mcp_bridge_call_tool(const char *server_alias,
                         const char *tool_name,
                         const char *args_json,
                         long timeout_ms,
                         char **result_out) {
   if (result_out != NULL) {
      *result_out = NULL;
   }
   if (server_alias == NULL || tool_name == NULL) {
      return FAILURE;
   }

   /* Self-heal: reconnect a server that wasn't ready at startup before the call
    * (mcp_client_call also lazily reconnects; doing it here surfaces a genuinely
    * down server as the clean "no connected server" failure below). The return
    * is intentionally not checked — a failed reconnect leaves the slot's client
    * NULL, which the lookup below catches and reports. Note: this restores the
    * connection only; it does NOT register the server's tools (the registry is
    * locked post-init — see mcp_bridge_ensure_connected). */
   mcp_bridge_ensure_connected(server_alias);

   mcp_client_t *client = NULL;
   pthread_mutex_lock(&s_slots_mutex);
   for (int i = 0; i < s_server_count; i++) {
      if (s_servers[i].in_use && strcmp(s_servers[i].alias, server_alias) == 0 &&
          !s_servers[i].interrupted) {
         client = s_servers[i].client;
         break;
      }
   }
   pthread_mutex_unlock(&s_slots_mutex);
   if (client == NULL) {
      OLOG_WARNING("MCP bridge: no connected server '%s' for tool '%s'", server_alias, tool_name);
      return FAILURE;
   }

   struct json_object *p = json_object_new_object();
   json_object_object_add(p, "name", json_object_new_string(tool_name));
   struct json_object *args = (args_json != NULL && args_json[0] != '\0')
                                  ? json_tokener_parse(args_json)
                                  : NULL;
   if (args == NULL || !json_object_is_type(args, json_type_object)) {
      if (args != NULL) {
         json_object_put(args);
      }
      args = json_object_new_object();
   }
   json_object_object_add(p, "arguments", args);

   int rc = mcp_client_call(client, "tools/call", json_object_to_json_string(p), timeout_ms, NULL,
                            NULL, result_out);
   json_object_put(p);
   return rc == SUCCESS ? SUCCESS : FAILURE;
}

bool mcp_bridge_is_agent_gateway(const char *server_alias) {
   if (server_alias == NULL) {
      return false;
   }
   bool gateway = false;
   bool declared = false;
   mcp_client_t *client = NULL;
   pthread_mutex_lock(&s_slots_mutex);
   for (int i = 0; i < s_server_count; i++) {
      if (s_servers[i].in_use && strcmp(s_servers[i].alias, server_alias) == 0) {
         gateway = s_servers[i].agent_gateway;
         declared = s_servers[i].declared_gateway;
         client = s_servers[i].client;
         break;
      }
   }
   pthread_mutex_unlock(&s_slots_mutex);
   /* Declared but not marked yet: whichever path connected it (startup, a
    * call's lazy reconnect, `mcp reset`), its tools/list is in the client now. */
   if (declared && !gateway && client != NULL && mcp_client_state(client) == MCP_STATE_CONNECTED) {
      struct json_object *root = NULL;
      struct json_object *tools = server_tools(client, &root);
      if (tools != NULL) {
         gateway = note_agent_gateway(server_alias, declared, tools);
         json_object_put(root);
      }
   }
   return gateway;
}
