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
 * Unit tests for the MCP bridge: registration into the tool registry, dispatch
 * forwarding (tools/call) to an MCP server, per-call MCP-access auth, and the
 * dangerous-tool admin denylist. Drives a compact in-test mock MCP server.
 *
 * NOTE: third in-test loopback-HTTP+SSE mock (after test_mcp_transport and
 * test_mcp_client). This is the trigger to extract a shared
 * tests/loopback_http_sse.{c,h} helper -- left as a follow-up to keep this
 * change focused.
 */

#define _GNU_SOURCE /* strcasestr, MSG_NOSIGNAL */

#include <arpa/inet.h>
#include <json-c/json.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "auth/auth_db.h"
#include "auth/auth_db_mcp.h"
#include "config/dawn_config.h"
#include "core/session_manager.h"
#include "dawn_error.h"
#include "tools/code_project_db.h"
#include "tools/mcp_bridge.h"
#include "tools/mcp_bridge_schema.h"
#include "tools/mcp_client.h"
#include "tools/mcp_transport_http_sse.h"
#include "tools/tool_registry.h"
#include "unity.h"

/* session_manager.c is not linked into this test: the thread-local command
 * context is provided here, mirroring test_session_commands.c. */
static __thread session_t *s_test_cmd_ctx;
void session_set_command_context(session_t *session) {
   s_test_cmd_ctx = session;
}
session_t *session_get_command_context(void) {
   return s_test_cmd_ctx;
}
/* The session layer's user rule: its user, the local mic's default voice user,
 * else a guest (0). */
int session_effective_user_id(session_t *session) {
   if (!session) {
      return 0;
   }
   if (session->metrics.user_id > 0) {
      return session->metrics.user_id;
   }
   return session->type == SESSION_TYPE_LOCAL ? 1 : 0;
}

/* llm_tools.c is not linked here; the test drives the callback directly with
 * JSON in `value`, so the raw-args hook reports "no executor context". */
const char *llm_tools_current_raw_args(void) {
   return NULL;
}
/* config_get() (referenced by the unused mcp_bridge_init) is provided by
 * test_tool_registry_stub.c, which this test already links. */

/* --------------------------------------------------------------------------
 * Mock MCP server (handles initialize / tools/list / tools/call)
 * -------------------------------------------------------------------------- */

typedef struct {
   int listen_fd;
   int port;
   pthread_t thread;
   atomic_int stop; /* written by the test thread, read by the server thread */
   pthread_mutex_t mtx;
   int sse_fd;
   int toolscall_count;
   bool saw_user_id; /* a tools/call's arguments named dawn_user_id */
} mock_t;

static void mock_write(mock_t *s, const char *json) {
   char frame[4096];
   snprintf(frame, sizeof(frame), "event: message\ndata: %s\n\n", json);
   pthread_mutex_lock(&s->mtx);
   if (s->sse_fd >= 0 && send(s->sse_fd, frame, strlen(frame), MSG_NOSIGNAL) < 0) {
      close(s->sse_fd);
      s->sse_fd = -1;
   }
   pthread_mutex_unlock(&s->mtx);
}

static void mock_respond(mock_t *s, struct json_object *req) {
   struct json_object *id_obj = NULL;
   if (!json_object_object_get_ex(req, "id", &id_obj)) {
      return;
   }
   int64_t id = json_object_get_int64(id_obj);
   struct json_object *m = NULL;
   const char *method = json_object_object_get_ex(req, "method", &m) ? json_object_get_string(m)
                                                                     : "";
   char resp[1024];
   if (strcmp(method, "initialize") == 0) {
      snprintf(resp, sizeof(resp),
               "{\"jsonrpc\":\"2.0\",\"id\":%lld,\"result\":{\"protocolVersion\":\"2024-11-05\","
               "\"capabilities\":{}}}",
               (long long)id);
      mock_write(s, resp);
   } else if (strcmp(method, "tools/list") == 0) {
      snprintf(resp, sizeof(resp), "{\"jsonrpc\":\"2.0\",\"id\":%lld,\"result\":{\"tools\":[]}}",
               (long long)id);
      mock_write(s, resp);
   } else if (strcmp(method, "tools/call") == 0) {
      const char *called = "?";
      struct json_object *params = NULL;
      struct json_object *name = NULL;
      if (json_object_object_get_ex(req, "params", &params) &&
          json_object_object_get_ex(params, "name", &name)) {
         called = json_object_get_string(name);
      }
      struct json_object *args = NULL;
      const bool user_id = params != NULL &&
                           json_object_object_get_ex(params, "arguments", &args) &&
                           json_object_object_get_ex(args, "dawn_user_id", NULL);
      pthread_mutex_lock(&s->mtx);
      s->toolscall_count++;
      s->saw_user_id = s->saw_user_id || user_id;
      pthread_mutex_unlock(&s->mtx);
      /* A real tools/call result: content parts, and isError for a tool that
       * fails on purpose. */
      const bool fails = strstr(called, "fail") != NULL;
      snprintf(resp, sizeof(resp),
               "{\"jsonrpc\":\"2.0\",\"id\":%lld,\"result\":{\"content\":[{\"type\":\"text\","
               "\"text\":\"%s %s\"}],\"isError\":%s}}",
               (long long)id, fails ? "failed on purpose:" : "called", called,
               fails ? "true" : "false");
      mock_write(s, resp);
   }
}

static void mock_handle_post(mock_t *s, int fd, const char *buf, ssize_t got) {
   int clen = 0;
   const char *cl = strcasestr(buf, "content-length:");
   if (cl != NULL) {
      clen = atoi(cl + strlen("content-length:"));
   }
   char body[4096];
   body[0] = '\0';
   int have = 0;
   const char *split = strstr(buf, "\r\n\r\n");
   if (split != NULL) {
      split += 4;
      have = (int)(got - (split - buf));
      if (have < 0) {
         have = 0;
      }
      if (have > (int)sizeof(body) - 1) {
         have = (int)sizeof(body) - 1;
      }
      memcpy(body, split, have);
      body[have] = '\0';
   }
   while (have < clen && have < (int)sizeof(body) - 1) {
      ssize_t r = recv(fd, body + have, sizeof(body) - 1 - have, 0);
      if (r <= 0) {
         break;
      }
      have += (int)r;
      body[have] = '\0';
   }
   const char *ok = "HTTP/1.1 202 Accepted\r\nContent-Length: 0\r\n\r\n";
   send(fd, ok, strlen(ok), MSG_NOSIGNAL);
   close(fd);

   struct json_object *req = json_tokener_parse(body);
   if (req != NULL) {
      mock_respond(s, req);
      json_object_put(req);
   }
}

static void *mock_main(void *arg) {
   mock_t *s = (mock_t *)arg;
   while (!s->stop) {
      struct pollfd pfd = { .fd = s->listen_fd, .events = POLLIN };
      if (poll(&pfd, 1, 20) <= 0) {
         continue;
      }
      int fd = accept(s->listen_fd, NULL, NULL);
      if (fd < 0) {
         continue;
      }
      char buf[8192];
      ssize_t got = recv(fd, buf, sizeof(buf) - 1, 0);
      if (got <= 0) {
         close(fd);
         continue;
      }
      buf[got] = '\0';
      if (strncmp(buf, "GET", 3) == 0) {
         const char *hdr = "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
                           "Cache-Control: no-cache\r\nConnection: keep-alive\r\n\r\n";
         send(fd, hdr, strlen(hdr), MSG_NOSIGNAL);
         const char *ep = "event: endpoint\ndata: /rpc\n\n";
         send(fd, ep, strlen(ep), MSG_NOSIGNAL);
         pthread_mutex_lock(&s->mtx);
         if (s->sse_fd >= 0) {
            close(s->sse_fd);
         }
         s->sse_fd = fd;
         pthread_mutex_unlock(&s->mtx);
      } else if (strncmp(buf, "POST", 4) == 0) {
         mock_handle_post(s, fd, buf, got);
      } else {
         close(fd);
      }
   }
   pthread_mutex_lock(&s->mtx);
   if (s->sse_fd >= 0) {
      close(s->sse_fd);
   }
   pthread_mutex_unlock(&s->mtx);
   return NULL;
}

static int mock_start(mock_t *s) {
   memset(s, 0, sizeof(*s));
   s->sse_fd = -1;
   pthread_mutex_init(&s->mtx, NULL);
   s->listen_fd = socket(AF_INET, SOCK_STREAM, 0);
   if (s->listen_fd < 0) {
      return FAILURE;
   }
   int yes = 1;
   setsockopt(s->listen_fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
   struct sockaddr_in addr;
   memset(&addr, 0, sizeof(addr));
   addr.sin_family = AF_INET;
   addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
   addr.sin_port = 0;
   if (bind(s->listen_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0 ||
       listen(s->listen_fd, 8) < 0) {
      close(s->listen_fd);
      return FAILURE;
   }
   socklen_t alen = sizeof(addr);
   getsockname(s->listen_fd, (struct sockaddr *)&addr, &alen);
   s->port = ntohs(addr.sin_port);
   return pthread_create(&s->thread, NULL, mock_main, s) == 0 ? SUCCESS : FAILURE;
}

static void mock_stop(mock_t *s) {
   s->stop = 1;
   pthread_join(s->thread, NULL);
   close(s->listen_fd);
   pthread_mutex_destroy(&s->mtx);
}

static int mock_toolscall_count(mock_t *s) {
   pthread_mutex_lock(&s->mtx);
   int v = s->toolscall_count;
   pthread_mutex_unlock(&s->mtx);
   return v;
}

/* --------------------------------------------------------------------------
 * Fixtures
 * -------------------------------------------------------------------------- */

static mock_t g_srv;
static char g_url[128];
static mcp_client_t *g_client;
static int64_t g_admin_uid;

void setUp(void) {
   TEST_ASSERT_EQUAL_INT(SUCCESS, tool_registry_init());
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_init(":memory:"));
   /* First user -> id 1, admin. Dispatch fails closed without a session (sec-S1),
    * so tests push an explicit session context via push_session(). */
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_create_user("admin", "h", true));
   auth_user_t u;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_get_user("admin", &u));
   g_admin_uid = u.id;

   TEST_ASSERT_EQUAL_INT(SUCCESS, mock_start(&g_srv));
   snprintf(g_url, sizeof(g_url), "http://127.0.0.1:%d/sse", g_srv.port);

   mcp_client_opts_t opts = {
      .name = "cbm",
      .transport_factory = mcp_transport_http_sse_create,
      .url = g_url,
      .tls_verify = false,
      .connect_timeout_seconds = 5,
      .request_timeout_ms = 3000,
      .connect_wait_ms = 3000,
   };
   g_client = mcp_client_create(&opts);
   TEST_ASSERT_NOT_NULL(g_client);
   TEST_ASSERT_EQUAL_INT(SUCCESS, mcp_client_connect(g_client));
}

void tearDown(void) {
   session_set_command_context(NULL);
   mcp_bridge_shutdown();
   tool_registry_shutdown();
   if (g_client != NULL) {
      mcp_client_destroy(g_client);
      g_client = NULL;
   }
   mock_stop(&g_srv);
   auth_db_shutdown();
}

static mcp_param_set_t empty_params(void) {
   mcp_param_set_t p = { 0 };
   return p;
}

/* Make @p uid the current caller via a minimal session context. Dispatch now
 * fails closed without a session (sec-S1), so tests set one explicitly. Returns
 * a heap session the caller must clear + free. */
static session_t *push_session(int64_t uid) {
   session_t *s = calloc(1, sizeof(session_t));
   if (s != NULL) {
      s->metrics.user_id = uid;
      session_set_command_context(s);
   }
   return s;
}

/* --------------------------------------------------------------------------
 * Tests
 * -------------------------------------------------------------------------- */

/* Registration lands in the tool registry with the wrapped description + caps. */
static void test_register_into_registry(void) {
   mcp_param_set_t params = empty_params();
   TEST_ASSERT_EQUAL_INT(SUCCESS, mcp_bridge_register_tool(g_client, "cbm", "search_graph",
                                                           "cbm_search_graph", "Search the graph",
                                                           &params, false, TOOL_KIND_ACT, 0));
   const tool_metadata_t *meta = tool_registry_find("cbm_search_graph");
   TEST_ASSERT_NOT_NULL(meta);
   TEST_ASSERT_TRUE((meta->capabilities & TOOL_CAP_NETWORK) != 0);
   TEST_ASSERT_FALSE((meta->capabilities & TOOL_CAP_DANGEROUS) != 0);
   TEST_ASSERT_NOT_NULL(meta->description);
   TEST_ASSERT_NOT_NULL(strstr(meta->description, "[BEGIN UNTRUSTED MCP TOOL DESCRIPTION"));
   TEST_ASSERT_NOT_NULL(meta->callback);
}

/* cbm's lookups read and anything else of cbm's acts, whatever its server says;
 * another server's tools fetch only when it is declared read_only. */
static void test_tool_kind(void) {
   TEST_ASSERT_EQUAL_INT(TOOL_KIND_READ, mcp_bridge_tool_kind("cbm", "search_graph", false));
   TEST_ASSERT_EQUAL_INT(TOOL_KIND_ACT, mcp_bridge_tool_kind("cbm", "index_repository", true));
   TEST_ASSERT_EQUAL_INT(TOOL_KIND_ACT, mcp_bridge_tool_kind("cbm", "a_new_tool", true));
   TEST_ASSERT_EQUAL_INT(TOOL_KIND_ACT, mcp_bridge_tool_kind("web", "search_graph", false));
   TEST_ASSERT_EQUAL_INT(TOOL_KIND_FETCH, mcp_bridge_tool_kind("web", "search_graph", true));
   TEST_ASSERT_EQUAL_INT(TOOL_KIND_ACT, mcp_bridge_tool_kind("web", "index_repository", true));

   /* The registered tool carries the kind it was given. */
   mcp_param_set_t params = empty_params();
   TEST_ASSERT_EQUAL_INT(SUCCESS, mcp_bridge_register_tool(g_client, "cbm", "search_graph",
                                                           "cbm_search_graph", "desc", &params,
                                                           false, TOOL_KIND_READ, 0));
   const tool_metadata_t *meta = tool_registry_find("cbm_search_graph");
   TEST_ASSERT_NOT_NULL(meta);
   TEST_ASSERT_EQUAL_INT(TOOL_KIND_READ, tool_action_kind(meta, NULL, NULL, NULL));
}

/* Granted user -> dispatch forwards a tools/call carrying the upstream name. */
static void test_dispatch_forwards_toolscall(void) {
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_mcp_grant(g_admin_uid, "cbm"));
   mcp_param_set_t params = empty_params();
   TEST_ASSERT_EQUAL_INT(SUCCESS, mcp_bridge_register_tool(g_client, "cbm", "search_graph",
                                                           "cbm_search_graph", "desc", &params,
                                                           false, TOOL_KIND_ACT, 0));
   const tool_metadata_t *meta = tool_registry_find("cbm_search_graph");
   TEST_ASSERT_NOT_NULL(meta);

   session_t *s = push_session(g_admin_uid);
   TEST_ASSERT_NOT_NULL(s);
   int should_respond = 0;
   /* A model can't say who the caller is: dawn_user_id never reaches the server. */
   char *result = meta->callback(NULL, "{\"query\":\"mqtt\",\"dawn_user_id\":5}", &should_respond);
   TEST_ASSERT_NOT_NULL(result);
   TEST_ASSERT_EQUAL_INT(1, should_respond);
   TEST_ASSERT_TRUE(mock_toolscall_count(&g_srv) >= 1);
   pthread_mutex_lock(&g_srv.mtx);
   TEST_ASSERT_FALSE(g_srv.saw_user_id);
   pthread_mutex_unlock(&g_srv.mtx);
   /* The model reads the tool's text, not the JSON-RPC envelope around it. */
   TEST_ASSERT_EQUAL_STRING("called search_graph", result);
   free(result);
   session_set_command_context(NULL);
   free(s);
}

/* A tool's own failure (isError) reaches the model as its text, marked an error. */
static void test_dispatch_marks_a_tool_error(void) {
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_mcp_grant(g_admin_uid, "cbm"));
   mcp_param_set_t params = empty_params();
   TEST_ASSERT_EQUAL_INT(SUCCESS,
                         mcp_bridge_register_tool(g_client, "cbm", "fail_tool", "cbm_fail_tool",
                                                  "desc", &params, false, TOOL_KIND_ACT, 0));
   const tool_metadata_t *meta = tool_registry_find("cbm_fail_tool");
   TEST_ASSERT_NOT_NULL(meta);
   session_t *s = push_session(g_admin_uid);
   int should_respond = 0;
   char *result = meta->callback(NULL, "{}", &should_respond);
   TEST_ASSERT_NOT_NULL(result);
   TEST_ASSERT_EQUAL_INT(0,
                         strncmp(result, TOOL_RESULT_ERROR_MARK, strlen(TOOL_RESULT_ERROR_MARK)));
   TEST_ASSERT_NOT_NULL_MESSAGE(strstr(result, "failed on purpose: fail_tool"), result);
   free(result);
   session_set_command_context(NULL);
   free(s);
}

/* Without a grant, dispatch denies and never forwards. */
static void test_dispatch_denies_without_grant(void) {
   /* No grant for g_admin_uid this test. */
   mcp_param_set_t params = empty_params();
   TEST_ASSERT_EQUAL_INT(SUCCESS, mcp_bridge_register_tool(g_client, "cbm", "search_graph",
                                                           "cbm_search_graph", "desc", &params,
                                                           false, TOOL_KIND_ACT, 0));
   const tool_metadata_t *meta = tool_registry_find("cbm_search_graph");
   session_t *s = push_session(g_admin_uid);
   TEST_ASSERT_NOT_NULL(s);
   int should_respond = 0;
   char *result = meta->callback(NULL, "{}", &should_respond);
   TEST_ASSERT_NOT_NULL(result);
   TEST_ASSERT_NOT_NULL(strstr(result, "not enabled"));
   TEST_ASSERT_EQUAL_INT(0, mock_toolscall_count(&g_srv));
   free(result);
   session_set_command_context(NULL);
   free(s);
}

/* No session context -> dispatch fails closed and never forwards (sec-S1). */
static void test_dispatch_denies_without_session(void) {
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_mcp_grant(g_admin_uid, "cbm"));
   mcp_param_set_t params = empty_params();
   TEST_ASSERT_EQUAL_INT(SUCCESS, mcp_bridge_register_tool(g_client, "cbm", "search_graph",
                                                           "cbm_search_graph", "desc", &params,
                                                           false, TOOL_KIND_ACT, 0));
   const tool_metadata_t *meta = tool_registry_find("cbm_search_graph");
   session_set_command_context(NULL); /* no authenticated caller */
   int should_respond = 0;
   char *result = meta->callback(NULL, "{}", &should_respond);
   TEST_ASSERT_NOT_NULL(result);
   TEST_ASSERT_NOT_NULL(strstr(result, "authenticated"));
   TEST_ASSERT_EQUAL_INT(0, mock_toolscall_count(&g_srv));
   free(result);
}

/* Dangerous tools register with TOOL_CAP_DANGEROUS. */
static void test_dangerous_tool_marked(void) {
   mcp_param_set_t params = empty_params();
   TEST_ASSERT_EQUAL_INT(SUCCESS, mcp_bridge_register_tool(g_client, "cbm", "index_repository",
                                                           "cbm_index_repository", "desc", &params,
                                                           true, TOOL_KIND_ACT, 0));
   const tool_metadata_t *meta = tool_registry_find("cbm_index_repository");
   TEST_ASSERT_NOT_NULL(meta);
   TEST_ASSERT_TRUE((meta->capabilities & TOOL_CAP_DANGEROUS) != 0);
}

/* A non-admin (but access-granted) caller is blocked from a dangerous tool. */
static void test_dangerous_tool_blocks_non_admin(void) {
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_create_user("bob", "h", false));
   auth_user_t bob;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_get_user("bob", &bob));
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_mcp_grant(bob.id, "cbm"));

   mcp_param_set_t params = empty_params();
   TEST_ASSERT_EQUAL_INT(SUCCESS, mcp_bridge_register_tool(g_client, "cbm", "index_repository",
                                                           "cbm_index_repository", "desc", &params,
                                                           true, TOOL_KIND_ACT, 0));
   const tool_metadata_t *meta = tool_registry_find("cbm_index_repository");

   /* Make bob the current caller via a minimal session context. */
   session_t *s = calloc(1, sizeof(session_t));
   TEST_ASSERT_NOT_NULL(s);
   s->metrics.user_id = bob.id;
   session_set_command_context(s);

   int should_respond = 0;
   char *result = meta->callback(NULL, "{}", &should_respond);
   TEST_ASSERT_NOT_NULL(result);
   TEST_ASSERT_NOT_NULL(strstr(result, "administrators"));
   TEST_ASSERT_EQUAL_INT(0, mock_toolscall_count(&g_srv));
   free(result);

   session_set_command_context(NULL);
   free(s);
}

/* The project check exists only in builds with code projects. */
#ifdef DAWN_ENABLE_CODE_PROJECTS
static void add_project(const char *name, int64_t owner, bool global) {
   code_project_t p;
   memset(&p, 0, sizeof(p));
   snprintf(p.name, sizeof(p.name), "%s", name);
   snprintf(p.local_path, sizeof(p.local_path), "/tmp/%s", name);
   snprintf(p.status, sizeof(p.status), "ready");
   p.user_id = owner;
   p.is_global = global;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, code_project_db_create(&p, NULL));
}

/* A project the model names must be one the caller may see; a refusal reads the
 * same for another user's project and one that doesn't exist. */
static void test_cbm_project_must_be_visible(void) {
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_create_user("bob", "h", false));
   auth_user_t bob;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_get_user("bob", &bob));
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_mcp_grant(bob.id, "cbm"));
   add_project("secret", g_admin_uid, false);
   add_project("shared", g_admin_uid, true);
   add_project("mine", bob.id, false);

   mcp_param_set_t params = empty_params();
   TEST_ASSERT_EQUAL_INT(SUCCESS, mcp_bridge_register_tool(g_client, "cbm", "search_graph",
                                                           "cbm_search_graph", "desc", &params,
                                                           false, TOOL_KIND_ACT, 0));
   const tool_metadata_t *meta = tool_registry_find("cbm_search_graph");
   TEST_ASSERT_NOT_NULL(meta);
   session_t *s = push_session(bob.id);
   TEST_ASSERT_NOT_NULL(s);

   static const char *const refused[] = {
      "{\"project\":\"secret\"}",
      "{\"project\":\"nonexistent\"}",
      "{\"qualified_name\":\"secret.main\"}",
      "{\"project\":\"mine\",\"qualified_name\":\"secret.main\"}",
      "{\"project\":7}",
      "{\"project\":\"mine.x\"}",
   };
   for (size_t i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
      char value[128];
      snprintf(value, sizeof(value), "%s", refused[i]);
      int should_respond = 0;
      char *result = meta->callback(NULL, value, &should_respond);
      TEST_ASSERT_NOT_NULL(result);
      TEST_ASSERT_TRUE(tool_result_is_error(result));
      TEST_ASSERT_NOT_NULL(strstr(result, "No such project."));
      free(result);
   }
   TEST_ASSERT_EQUAL_INT(0, mock_toolscall_count(&g_srv));

   static const char *const allowed[] = {
      "{\"project\":\"mine\"}",
      "{\"project\":\"SHARED\"}",
      "{\"qualified_name\":\"shared.main\"}",
      "{\"query\":\"mqtt\"}",
      "{\"project\":\"mine\",\"qualified_name\":\"handle_list\"}",
   };
   for (size_t i = 0; i < sizeof(allowed) / sizeof(allowed[0]); i++) {
      char value[128];
      snprintf(value, sizeof(value), "%s", allowed[i]);
      int should_respond = 0;
      char *result = meta->callback(NULL, value, &should_respond);
      TEST_ASSERT_NOT_NULL(result);
      TEST_ASSERT_EQUAL_STRING("called search_graph", result);
      free(result);
   }
   TEST_ASSERT_EQUAL_INT(5, mock_toolscall_count(&g_srv));

   session_set_command_context(NULL);
   free(s);
}
#endif /* DAWN_ENABLE_CODE_PROJECTS */

/* A tool's result size hint comes from its tools/list _meta, capped. */
static void test_result_size_hint(void) {
   struct json_object *t = json_tokener_parse(
       "{\"name\":\"x\",\"_meta\":{\"anthropic/maxResultSizeChars\":120000}}");
   TEST_ASSERT_EQUAL_UINT64(120000, mcp_bridge_result_size_hint(t));
   json_object_put(t);
   t = json_tokener_parse("{\"name\":\"x\",\"_meta\":{\"anthropic/maxResultSizeChars\":9000000}}");
   TEST_ASSERT_EQUAL_UINT64(MCP_BRIDGE_MAX_RESULT_CHARS, mcp_bridge_result_size_hint(t));
   json_object_put(t);
   t = json_tokener_parse("{\"name\":\"x\",\"_meta\":{\"anthropic/maxResultSizeChars\":\"big\"}}");
   TEST_ASSERT_EQUAL_UINT64(0, mcp_bridge_result_size_hint(t));
   json_object_put(t);
   t = json_tokener_parse("{\"name\":\"x\",\"_meta\":{\"anthropic/maxResultSizeChars\":-5}}");
   TEST_ASSERT_EQUAL_UINT64(0, mcp_bridge_result_size_hint(t));
   json_object_put(t);
   t = json_tokener_parse("{\"name\":\"x\"}");
   TEST_ASSERT_EQUAL_UINT64(0, mcp_bridge_result_size_hint(t));
   json_object_put(t);
}

int main(void) {
   signal(SIGPIPE, SIG_IGN);
   UNITY_BEGIN();
   RUN_TEST(test_result_size_hint);
   RUN_TEST(test_register_into_registry);
   RUN_TEST(test_tool_kind);
   RUN_TEST(test_dispatch_forwards_toolscall);
   RUN_TEST(test_dispatch_marks_a_tool_error);
   RUN_TEST(test_dispatch_denies_without_grant);
   RUN_TEST(test_dispatch_denies_without_session);
   RUN_TEST(test_dangerous_tool_marked);
   RUN_TEST(test_dangerous_tool_blocks_non_admin);
#ifdef DAWN_ENABLE_CODE_PROJECTS
   RUN_TEST(test_cbm_project_must_be_visible);
#endif
   return UNITY_END();
}
