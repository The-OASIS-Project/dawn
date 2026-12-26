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
 * The coding-agent watcher: gateway events onto coding jobs (checked against
 * the job row, idempotent), the start-up check of open jobs, and the saved
 * cursor.  The gateway and the job store are stubs.
 */

#include <json-c/json.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "auth/auth_db.h"
#include "config/dawn_config.h"
#include "core/conv_event.h"
#include "core/event_payload.h"
#include "core/job_manager.h"
#include "dawn_error.h"
#include "tools/coding_agent_gateway.h"
#include "tools/coding_agent_watch.h"
#include "unity.h"

dawn_config_t g_config;

/* --- the job store: one row, job 42 of user 5 ------------------------------ */

static job_record_t g_row;
static bool g_row_exists;
static char g_end[JOB_STATUS_MAX];
static char g_end_why[64];
static int g_events;
static char g_last_payload[512];
static int g_notices;

int conv_db_job_get(int64_t conv_id, int user_id, job_record_t *out) {
   if (!g_row_exists || conv_id != g_row.id) {
      return AUTH_DB_NOT_FOUND;
   }
   if (user_id != g_row.user_id) {
      return AUTH_DB_FORBIDDEN;
   }
   *out = g_row;
   return AUTH_DB_SUCCESS;
}
int job_manager_set_terminal_if_active(int64_t conv_id,
                                       int user_id,
                                       const char *status,
                                       const char *error_or_null,
                                       time_t finished_at,
                                       int64_t final_message_id) {
   (void)conv_id, (void)user_id, (void)finished_at, (void)final_message_id;
   if (strcmp(g_row.job_status, "queued") != 0 && strcmp(g_row.job_status, "running") != 0) {
      return AUTH_DB_NOT_FOUND;
   }
   snprintf(g_row.job_status, sizeof(g_row.job_status), "%s", status);
   snprintf(g_end, sizeof(g_end), "%s", status);
   snprintf(g_end_why, sizeof(g_end_why), "%s", error_or_null ? error_or_null : "");
   return AUTH_DB_SUCCESS;
}
static char g_last_kind[32];
void conv_event_emit(int64_t conv_id, int user_id, const char *kind, char *payload_owned) {
   (void)conv_id, (void)user_id;
   snprintf(g_last_kind, sizeof(g_last_kind), "%s", kind);
   g_events++;
   snprintf(g_last_payload, sizeof(g_last_payload), "%s", payload_owned ? payload_owned : "");
   free(payload_owned);
}
static char g_notice[512];
static char g_posted[512];
static int64_t g_posted_to;
bool job_notify_user(int user_id, const char *text, int64_t conv_id, int running) {
   (void)user_id, (void)conv_id, (void)running;
   snprintf(g_notice, sizeof(g_notice), "%s", text);
   g_notices++;
   return true;
}
int job_report_post(int64_t parent_conv, int user_id, const char *text) {
   (void)user_id;
   g_posted_to = parent_conv;
   snprintf(g_posted, sizeof(g_posted), "%s", text);
   return SUCCESS;
}
char *llm_context_neutralize(const char *text) {
   return strdup(text);
}
/* Users: 1 an admin, 2 not. */
int auth_db_list_users(auth_user_summary_callback_t callback, void *ctx) {
   auth_user_summary_t u = { .id = 1, .is_admin = true };
   callback(&u, ctx);
   u = (auth_user_summary_t){ .id = 2, .is_admin = false };
   callback(&u, ctx);
   return AUTH_DB_SUCCESS;
}
/* A tab viewing the job's conversation, and DAWN staging its approval there. */
static session_t g_viewer_session;
static bool g_viewer;
static uint32_t g_staged_id;
static int g_dropped;
void coding_requests_drop_unasked(uint32_t id) {
   (void)id;
   g_dropped++;
}
static bool g_still_idle = true;
bool turn_origin_unasked(struct session *session, turn_origin_t *out) {
   (void)session;
   memset(out, 0, sizeof(*out));
   out->turn_number = 3;
   return g_still_idle;
}
session_t *webui_find_reinvoke_viewer(int64_t conv_id, int user_id) {
   (void)conv_id, (void)user_id;
   return g_viewer ? &g_viewer_session : NULL;
}
void session_release(session_t *session) {
   (void)session;
}
uint32_t coding_requests_stage_unasked(struct session *session,
                                       int user_id,
                                       int64_t job,
                                       int64_t conv,
                                       const char *title,
                                       const char *repo,
                                       struct json_object *req,
                                       char *line,
                                       size_t line_len,
                                       bool *already_out,
                                       uint32_t *turn_out) {
   (void)session, (void)user_id, (void)job, (void)conv, (void)title, (void)repo;
   *already_out = false;
   *turn_out = 3;
   if (g_staged_id != 0) {
      coding_gateway_request_line(req, line, line_len);
   }
   return g_staged_id;
}
bool coding_agent_repo_name_ok(const char *repo) {
   return repo && repo[0] != '\0' && strchr(repo, '/') == NULL;
}
bool coding_gateway_request_line(struct json_object *req, char *out, size_t out_len) {
   struct json_object *payload = json_object_object_get(req, "payload");
   struct json_object *v = json_object_object_get(payload, "value");
   if (v == NULL) {
      return false;
   }
   snprintf(out, out_len, "reach the host %s", json_object_get_string(v));
   return true;
}
int conv_db_job_scan_active_kind(const char *kind, job_record_t *out, int max, int *count_out) {
   TEST_ASSERT_EQUAL_STRING(JOB_KIND_CODING, kind);
   const bool open = g_row_exists && (strcmp(g_row.job_status, "queued") == 0 ||
                                      strcmp(g_row.job_status, "running") == 0);
   if (open && max > 0) {
      out[0] = g_row;
   }
   *count_out = open ? 1 : 0;
   return AUTH_DB_SUCCESS;
}
int conv_db_job_set_running(int64_t conv_id, time_t at) {
   (void)conv_id, (void)at;
   snprintf(g_row.job_status, sizeof(g_row.job_status), "running");
   return AUTH_DB_SUCCESS;
}
void job_update_emit(int64_t conv_id, int user_id) {
   (void)conv_id, (void)user_id;
}
int mcp_bridge_interrupt(const char *alias) {
   (void)alias;
   return SUCCESS;
}

/* --- the report-back (its own unit) --------------------------------------- */

static int g_reports;
static char g_report_kind[16];
void coding_report_job_end(int64_t job,
                           int user_id,
                           const char *gw_kind,
                           struct json_object *data) {
   (void)job, (void)user_id, (void)data;
   g_reports++;
   snprintf(g_report_kind, sizeof(g_report_kind), "%s", gw_kind);
}

/* --- the gateway ------------------------------------------------------------ */

static atomic_int g_cancels;
static atomic_int g_polls;
static bool g_has_task = true;  /* task_list finds the task */
static bool g_pending = true;   /* ...with a request waiting */
static int64_t g_run_seq;       /* ...whose latest run began at this sequence */
static bool g_events_on = true; /* task_events has the completion */

const char *coding_gateway_alias(void) {
   return "agents";
}
const char *coding_gateway_jstr(struct json_object *o, const char *key) {
   struct json_object *v = NULL;
   if (o == NULL || !json_object_object_get_ex(o, key, &v) || v == NULL ||
       json_object_is_type(v, json_type_null)) {
      return "";
   }
   return json_object_get_string(v);
}
static bool g_read_fails; /* the job's row can't be read */
bool coding_gateway_ref(int64_t conv_id, char *out, size_t out_len) {
   snprintf(out, out_len, CODING_AGENT_CLIENT_REF_FMT, (long long)conv_id,
            (long long)g_row.created_at);
   return true;
}
/* As the real one: the job only when the name is exactly its row's. */
int coding_gateway_ref_job(const char *client_ref, int64_t *job_out) {
   *job_out = 0;
   if (g_read_fails) {
      return FAILURE;
   }
   char ref[CODING_AGENT_REF_MAX];
   snprintf(ref, sizeof(ref), CODING_AGENT_CLIENT_REF_FMT, (long long)g_row.id,
            (long long)g_row.created_at);
   if (g_row_exists && client_ref && strcmp(client_ref, ref) == 0) {
      *job_out = g_row.id;
   }
   return SUCCESS;
}
void coding_gateway_cancel(int user_id, int64_t conv_id) {
   (void)user_id, (void)conv_id;
   atomic_fetch_add(&g_cancels, 1);
}
static char g_cancelled_ref[CODING_AGENT_REF_MAX];
void coding_gateway_cancel_ref(int user_id, const char *client_ref) {
   (void)user_id;
   snprintf(g_cancelled_ref, sizeof(g_cancelled_ref), "%s", client_ref);
   atomic_fetch_add(&g_cancels, 1);
}
int coding_gateway_call(int user_id,
                        const char *tool,
                        struct json_object *args,
                        struct json_object **out,
                        char **err) {
   (void)user_id;
   json_object_put(args);
   *err = NULL;
   if (strcmp(tool, "task_list") == 0) {
      /* Its status (open again only once revised) and what it waits on. */
      char buf[256];
      snprintf(buf, sizeof(buf),
               "{\"task\":{\"status\":\"completed\"},\"run_seq\":%lld,\"pending\":%s}",
               (long long)g_run_seq,
               g_pending ? "[{\"id\":1,\"kind\":\"domain\",\"payload\":{\"value\":"
                           "\"pypi.org\"}}]"
                         : "[]");
      *out = json_tokener_parse(g_has_task ? buf : "{\"task\":null,\"pending\":[]}");
      return CODING_GW_OK;
   }
   /* task_events: one completion, then nothing new. */
   usleep(10 * 1000);
   if (atomic_fetch_add(&g_polls, 1) == 0 && g_events_on) {
      char buf[256];
      snprintf(buf, sizeof(buf),
               "{\"events\":[{\"seq\":5,\"task_id\":\"t1\",\"client_ref\":"
               "\"job:42.%lld\",\"dawn_user_id\":5,\"kind\":\"completed\","
               "\"data\":{\"summary\":\"done\"}}],\"last_seq\":5}",
               (long long)g_row.created_at);
      *out = json_tokener_parse(buf);
   } else {
      *out = json_tokener_parse("{\"events\":[],\"last_seq\":5}");
   }
   return CODING_GW_OK;
}

/* --- helpers ---------------------------------------------------------------- */

static struct json_object *event(const char *kind, const char *ref, int user) {
   struct json_object *e = json_object_new_object();
   json_object_object_add(e, "task_id", json_object_new_string("t1"));
   json_object_object_add(e, "client_ref", json_object_new_string(ref));
   json_object_object_add(e, "dawn_user_id", json_object_new_int(user));
   json_object_object_add(e, "kind", json_object_new_string(kind));
   struct json_object *data = json_object_new_object();
   json_object_object_add(data, "text", json_object_new_string("working on it"));
   json_object_object_add(data, "secret_field", json_object_new_string("dropped"));
   json_object_object_add(e, "data", data);
   return e;
}

static void apply(const char *kind, const char *ref, int user) {
   struct json_object *e = event(kind, ref, user);
   coding_watch_apply(e);
   json_object_put(e);
}

static void row(const char *status, const char *kind) {
   memset(&g_row, 0, sizeof(g_row));
   g_row.id = 42;
   g_row.user_id = 5;
   snprintf(g_row.job_status, sizeof(g_row.job_status), "%s", status);
   snprintf(g_row.job_kind, sizeof(g_row.job_kind), "%s", kind);
   snprintf(g_row.title, sizeof(g_row.title), "fix the oracle");
   g_row.parent_id = 7;
   g_row.created_at = 1000;
   g_row_exists = true;
}

void setUp(void) {
   row("running", JOB_KIND_CODING);
   g_end[0] = '\0';
   g_events = 0;
   g_notices = 0;
   g_reports = 0;
   g_pending = true;
   g_run_seq = 0;
   g_viewer = false;
   g_staged_id = 0;
   atomic_store(&g_cancels, 0);
   g_read_fails = false;
}

void tearDown(void) {
}

static void test_steps_go_into_the_job(void) {
   apply("progress", "job:42.1000", 5);
   TEST_ASSERT_EQUAL_INT(1, g_events);
   TEST_ASSERT_EQUAL_STRING(CONV_EVENT_AGENT_STEP, g_last_kind);
   TEST_ASSERT_NOT_NULL(strstr(g_last_payload, "\"gw\":\"progress\""));
   TEST_ASSERT_NOT_NULL(strstr(g_last_payload, "working on it"));
   TEST_ASSERT_NULL(strstr(g_last_payload, "secret_field"));
   TEST_ASSERT_EQUAL_STRING("", g_end);
}

static void test_ends(void) {
   apply("completed", "job:42.1000", 5);
   TEST_ASSERT_EQUAL_STRING("done", g_end);
   TEST_ASSERT_EQUAL_INT(1, g_reports); /* reported once, */
   TEST_ASSERT_EQUAL_STRING("completed", g_report_kind);
   apply("completed", "job:42.1000", 5); /* not again on a replay */
   TEST_ASSERT_EQUAL_INT(1, g_reports);
   setUp();
   apply("failed", "job:42.1000", 5);
   TEST_ASSERT_EQUAL_STRING("failed", g_end);
   TEST_ASSERT_EQUAL_STRING("failed", g_report_kind);
   setUp();
   apply("cancelled", "job:42.1000", 5); /* not asked for here */
   TEST_ASSERT_EQUAL_STRING("failed", g_end);
   TEST_ASSERT_EQUAL_STRING("cancelled", g_report_kind);
   TEST_ASSERT_EQUAL_STRING("stopped at the gateway", g_end_why);
   setUp();
   apply("input_required", "job:42.1000", 5);
   TEST_ASSERT_EQUAL_INT(1, g_notices);
   /* What it asks, in DAWN's words, and the same line in its conversation. */
   TEST_ASSERT_EQUAL_STRING("Coding job #42 (fix the oracle) is waiting: it wants to reach the "
                            "host pypi.org.",
                            g_notice);
   TEST_ASSERT_EQUAL_STRING(g_notice, g_posted);
   TEST_ASSERT_EQUAL_INT64(7, g_posted_to);
   TEST_ASSERT_EQUAL_STRING(CONV_EVENT_AGENT_REQUEST, g_last_kind);
   TEST_ASSERT_EQUAL_STRING("", g_end);
   g_pending = false; /* replayed after the answer: no notice */
   apply("input_required", "job:42.1000", 5);
   TEST_ASSERT_EQUAL_INT(1, g_notices);
   apply("started", "job:42.1000", 5); /* state only */
   apply("whatever_new", "job:42.1000", 5);
   TEST_ASSERT_EQUAL_STRING(CONV_EVENT_AGENT_REQUEST, g_last_kind);
}

/* A tab on the job's conversation: DAWN stages the approval and asks there
 * itself, naming it for the user's yes; nothing staged (busy, or another
 * preview open): the plain notice. */
static void test_dawn_asks_with_a_viewer(void) {
   g_viewer = true;
   g_staged_id = 4;
   g_dropped = 0;
   g_still_idle = true;
   apply("input_required", "job:42.1000", 5);
   TEST_ASSERT_EQUAL_STRING("Coding job #42 (fix the oracle) is waiting: it wants to reach the "
                            "host pypi.org. Allow it for this task? (approval 4)",
                            g_posted);
   /* The banner stays plain: a yes elsewhere can't answer it. */
   TEST_ASSERT_EQUAL_STRING("Coding job #42 (fix the oracle) is waiting: it wants to reach the "
                            "host pypi.org.",
                            g_notice);
   TEST_ASSERT_EQUAL_INT(0, g_dropped);
   /* A message on its way when it was posted: the approval goes. */
   g_still_idle = false;
   apply("input_required", "job:42.1000", 5);
   TEST_ASSERT_EQUAL_INT(1, g_dropped);
   /* Nothing staged (busy, or another preview open): the plain notice. */
   g_staged_id = 0;
   apply("input_required", "job:42.1000", 5);
   TEST_ASSERT_NULL(strstr(g_posted, "approval"));
}

/* An ended job takes nothing more, and its task, still reporting, is stopped
 * (once): DAWN ended it, by a cancel or otherwise. */
static void test_ended_job_takes_nothing_and_its_task_is_stopped(void) {
   row("failed", JOB_KIND_CODING);
   apply("completed", "job:42.1000", 5);
   TEST_ASSERT_EQUAL_INT(0, atomic_load(&g_cancels)); /* an end needs nothing */
   row("cancelled", JOB_KIND_CODING);
   apply("progress", "job:42.1000", 5);
   apply("tool", "job:42.1000", 5);
   TEST_ASSERT_EQUAL_INT(0, g_events);
   TEST_ASSERT_EQUAL_INT(1, atomic_load(&g_cancels));
}

/* A finished job's work published, merged or closed: on its trail, its status
 * untouched; a word in its conversation only for what GitHub's merge did. */
static void test_after_the_end(void) {
   row("done", JOB_KIND_CODING);
   g_posted[0] = '\0';
   struct json_object *e = event("published", "job:42.1000", 5);
   json_object_object_add(json_object_object_get(e, "data"), "pr_url",
                          json_object_new_string("https://github.com/o/dawn/pull/7"));
   coding_watch_apply(e);
   json_object_put(e);
   TEST_ASSERT_EQUAL_INT(1, g_events);
   TEST_ASSERT_EQUAL_STRING(CONV_EVENT_AGENT_REQUEST, g_last_kind);
   TEST_ASSERT_NOT_NULL(
       strstr(g_last_payload, "\"pr_url\":\"https:\\/\\/github.com")); /* json-c escapes / */
   TEST_ASSERT_NULL(strstr(g_last_payload, "working on it"));          /* only its own fields */
   TEST_ASSERT_EQUAL_STRING("", g_posted);
   TEST_ASSERT_EQUAL_STRING("", g_end);
   TEST_ASSERT_EQUAL_INT(0, atomic_load(&g_cancels));
   e = event("closed", "job:42.1000", 5);
   json_object_object_add(json_object_object_get(e, "data"), "reason",
                          json_object_new_string("user"));
   coding_watch_apply(e);
   json_object_put(e);
   TEST_ASSERT_EQUAL_STRING("", g_posted); /* the user closed it: they know */
   e = event("closed", "job:42.1000", 5);
   json_object_object_add(json_object_object_get(e, "data"), "reason",
                          json_object_new_string("merged"));
   coding_watch_apply(e);
   json_object_put(e);
   TEST_ASSERT_EQUAL_INT64(7, g_posted_to);
   TEST_ASSERT_NOT_NULL(strstr(g_posted, "pull request was merged, so I closed the job"));
   e = event("merged", "job:42.1000", 5);
   json_object_object_add(json_object_object_get(e, "data"), "unpublished", json_object_new_int(2));
   coding_watch_apply(e);
   json_object_put(e);
   TEST_ASSERT_NOT_NULL(strstr(g_posted, "2 newer commits on its branch are not published"));
   e = event("merged", "job:42.1000", 5); /* only edits left: no word about publishing */
   json_object_object_add(json_object_object_get(e, "data"), "uncommitted", json_object_new_int(3));
   coding_watch_apply(e);
   json_object_put(e);
   TEST_ASSERT_NOT_NULL(
       strstr(g_posted, "but 3 changed files were never committed. Close the job"));
   TEST_ASSERT_EQUAL_STRING("", g_end);
}

/* The gateway's updater: only an update that needs the operator reaches the admins. */
static void test_update_events(void) {
   const char *results[] = { "updated", "failed", "rolled_back", "needs_review" };
   for (size_t i = 0; i < sizeof(results) / sizeof(results[0]); i++) {
      struct json_object *e = json_object_new_object();
      json_object_object_add(e, "task_id", json_object_new_string(""));
      json_object_object_add(e, "kind", json_object_new_string("update"));
      struct json_object *data = json_object_new_object();
      json_object_object_add(data, "result", json_object_new_string(results[i]));
      json_object_object_add(data, "to", json_object_new_string("1.0.0"));
      json_object_object_add(e, "data", data);
      coding_watch_apply(e);
      json_object_put(e);
   }
   TEST_ASSERT_EQUAL_INT(1, g_notices); /* the admin, once */
   TEST_ASSERT_NOT_NULL(strstr(g_notice, "Claude Agent SDK (1.0.0)"));
   TEST_ASSERT_EQUAL_INT(0, g_events);
}

/* A completed end's files to check go onto the job's trail, one per line: the
 * path, then a tab and its reason when it has one. */
static void test_end_keeps_files_to_check(void) {
   struct json_object *e = event("completed", "job:42.1000", 5);
   struct json_object *data = json_object_object_get(e, "data");
   struct json_object *check = json_object_new_array();
   struct json_object *c = json_object_new_object();
   json_object_object_add(c, "path", json_object_new_string("src/a.c"));
   json_object_object_add(c, "why", json_object_new_string("a reason"));
   json_object_array_add(check, c);
   c = json_object_new_object();
   json_object_object_add(c, "path", json_object_new_string("CLAUDE.md"));
   json_object_array_add(check, c);
   json_object_object_add(data, "to_check", check);
   json_object_object_add(data, "to_check_count", json_object_new_int(2));
   coding_watch_apply(e);
   json_object_put(e);
   TEST_ASSERT_EQUAL_STRING(CONV_EVENT_AGENT_END, g_last_kind);
   TEST_ASSERT_NOT_NULL_MESSAGE(
       strstr(g_last_payload, "\"to_check\":\"src\\/a.c\\ta reason\\nCLAUDE.md\""), g_last_payload);
   TEST_ASSERT_NOT_NULL_MESSAGE(strstr(g_last_payload, "\"to_check_count\":2"), g_last_payload);
}

/* A replayed end of an earlier run (the job was revised since): the job stays
 * as it is, whether the revision still runs or has ended too. */
static void test_stale_end_of_a_revised_job(void) {
   row("running", JOB_KIND_CODING);
   g_pending = false;
   g_run_seq = 50; /* the revision began at 50; the replayed end is at 7 */
   struct json_object *e = event("completed", "job:42.1000", 5);
   json_object_object_add(e, "seq", json_object_new_int64(7));
   coding_watch_apply(e);
   json_object_put(e);
   TEST_ASSERT_EQUAL_STRING("", g_end);
   TEST_ASSERT_EQUAL_INT(0, g_reports);
   e = event("completed", "job:42.1000", 5); /* the revision's own end */
   json_object_object_add(e, "seq", json_object_new_int64(60));
   coding_watch_apply(e);
   json_object_put(e);
   TEST_ASSERT_EQUAL_STRING("done", g_end);
}

/* A deleted job's task is stopped; its end needs nothing. */
static void test_deleted_job(void) {
   g_row_exists = false;
   apply("completed", "job:43.1000", 5);
   TEST_ASSERT_EQUAL_INT(0, atomic_load(&g_cancels));
   apply("progress", "job:43.1000", 5);
   TEST_ASSERT_EQUAL_INT(1, atomic_load(&g_cancels));
}

/* A task named for an earlier job given the same id (a restored database)
 * takes nothing from the job now holding it, and is stopped. */
static void test_task_of_an_earlier_job_with_the_id(void) {
   apply("progress", "job:42.999", 5);
   apply("completed", "job:42.999", 5);
   TEST_ASSERT_EQUAL_INT(0, g_events);
   TEST_ASSERT_EQUAL_STRING("", g_end);
   TEST_ASSERT_EQUAL_INT(1, atomic_load(&g_cancels));
   TEST_ASSERT_EQUAL_STRING("job:42.999", g_cancelled_ref);
}

/* A task whose job can't be read is left alone: it may be a live job's. */
static void test_unreadable_job_is_left_alone(void) {
   g_read_fails = true;
   apply("progress", "job:42.1000", 5);
   apply("completed", "job:42.1000", 5);
   TEST_ASSERT_EQUAL_INT(0, g_events);
   TEST_ASSERT_EQUAL_STRING("", g_end);
   TEST_ASSERT_EQUAL_INT(0, atomic_load(&g_cancels));
}

/* Another user's job, a job of another kind, a task DAWN didn't start, and a
 * system event are all left alone. */
static void test_not_ours(void) {
   apply("completed", "job:42.1000", 6);
   apply("completed", "other-ref", 5);
   row("running", "");
   apply("completed", "job:42.1000", 5);
   struct json_object *sys = json_tokener_parse(
       "{\"task_id\":\"\",\"kind\":\"update\",\"data\":{\"result\":\"updated\"}}");
   coding_watch_apply(sys);
   json_object_put(sys);
   TEST_ASSERT_EQUAL_STRING("", g_end);
   TEST_ASSERT_EQUAL_INT(0, g_events);
   TEST_ASSERT_EQUAL_INT(0, atomic_load(&g_cancels));
}

/* The agent's text is kept whole-character and capped; lists are joined. */
static void test_agent_payload(void) {
   char big[5000];
   memset(big, 'x', sizeof(big));
   memcpy(big + 4094, "\xe2\x80\x94", 3); /* a dash across the cap */
   big[sizeof(big) - 1] = '\0';
   struct json_object *data = json_object_new_object();
   json_object_object_add(data, "error", json_object_new_string(big));
   struct json_object *commits = json_object_new_array();
   json_object_array_add(commits, json_object_new_string("abc fix"));
   json_object_array_add(commits, json_object_new_string("def test"));
   json_object_object_add(data, "commits", commits);
   static const char *const fields[] = { "error", "commits", "request_ids", "input", NULL };
   static const char *const scrubbed[] = { "input", NULL };
   struct json_object *ids = json_object_new_array();
   json_object_array_add(ids, json_object_new_int(3));
   json_object_object_add(data, "request_ids", ids);
   json_object_object_add(data, "input",
                          json_object_new_string("curl -H 'Authorization: Bearer abc123' "
                                                 "KEY=sk-live-1234 x"));
   json_object_object_add(data, "repo", json_object_new_string("not listed"));
   char *p = event_payload_agent("completed", 7, 0, data, fields, scrubbed);
   json_object_put(data);
   struct json_object *o = json_tokener_parse(p);
   TEST_ASSERT_NOT_NULL(o);
   const char *error = json_object_get_string(json_object_object_get(o, "error"));
   TEST_ASSERT_EQUAL_INT(4094, (int)strlen(error));
   TEST_ASSERT_EQUAL_STRING("abc fix\ndef test",
                            json_object_get_string(json_object_object_get(o, "commits")));
   TEST_ASSERT_TRUE(json_object_is_type(json_object_object_get(o, "request_ids"), json_type_array));
   const char *input = json_object_get_string(json_object_object_get(o, "input"));
   TEST_ASSERT_NULL(strstr(input, "abc123"));
   TEST_ASSERT_NULL(strstr(input, "sk-live"));
   TEST_ASSERT_NOT_NULL(strstr(input, "curl"));
   TEST_ASSERT_NULL(json_object_object_get(o, "repo"));
   json_object_put(o);
   free(p);

   /* Paths and URLs are kept; a JWT and a long mixed key are not. */
   data = json_object_new_object();
   json_object_object_add(data, "input",
                          json_object_new_string(
                              "Read /home/dawn-agent/work/abcd1234/src/tools/coding_agent_watch.c "
                              "https://github.com/The-OASIS-Project/dawn/pull/123/files "
                              "eyJhbGciOiJIUzI1NiJ9.eyJzdWIiOiIxIn0.sig "
                              "TOKEN=a1b2c3d4e5f6a7b8c9d0a1b2c3d4e5f6a7b8c9d0x"));
   p = event_payload_agent("request", 8, 0, data, fields, scrubbed);
   json_object_put(data);
   o = json_tokener_parse(p);
   input = json_object_get_string(json_object_object_get(o, "input"));
   TEST_ASSERT_NOT_NULL(strstr(input, "src/tools/coding_agent_watch.c"));
   TEST_ASSERT_NOT_NULL(strstr(input, "github.com/The-OASIS-Project/dawn/pull/123"));
   TEST_ASSERT_NULL(strstr(input, "eyJhbGci"));
   TEST_ASSERT_NULL(strstr(input, "a1b2c3d4e5f6"));

   /* A list cut at the cap ends on a whole character. */
   json_object_put(o);
   free(p);
   data = json_object_new_object();
   struct json_object *list = json_object_new_array();
   char dashes[700];
   for (size_t k = 0; k + 3 < sizeof(dashes); k += 3) {
      memcpy(dashes + k, "\xe2\x80\x94", 3);
      dashes[k + 3] = '\0';
   }
   for (int k = 0; k < 8; k++) {
      json_object_array_add(list, json_object_new_string(dashes));
   }
   json_object_object_add(data, "commits", list);
   p = event_payload_agent("completed", 9, 0, data, fields, scrubbed);
   json_object_put(data);
   o = json_tokener_parse(p);
   const char *joined = json_object_get_string(json_object_object_get(o, "commits"));
   const size_t clen = strlen(joined);
   TEST_ASSERT_TRUE(clen <= EVENT_AGENT_TEXT_CAP);
   TEST_ASSERT_EQUAL_HEX8(0x94, (unsigned char)joined[clen - 1]);
   TEST_ASSERT_EQUAL_INT(9, json_object_get_int(json_object_object_get(o, "gw_seq")));
   json_object_put(o);
   free(p);
}

/* The report at a job's end, as an end's payload keeps it from @p len bytes of
 * 'r' with a dash across @p dash_at (0: none); another field of the same
 * length is cut at the usual cap. */
static char *report_payload(size_t len, size_t dash_at) {
   char *big = malloc(len + 1);
   TEST_ASSERT_NOT_NULL(big);
   memset(big, 'r', len);
   if (dash_at > 0) {
      memcpy(big + dash_at, "\xe2\x80\x94", 3);
   }
   big[len] = '\0';
   struct json_object *data = json_object_new_object();
   json_object_object_add(data, EVENT_AGENT_REPORT_FIELD, json_object_new_string(big));
   json_object_object_add(data, "error", json_object_new_string(big));
   static const char *const fields[] = { EVENT_AGENT_REPORT_FIELD, "error", NULL };
   char *p = event_payload_agent("completed", 1, 0, data, fields, NULL);
   json_object_put(data);
   free(big);
   TEST_ASSERT_NOT_NULL(p);
   return p;
}

static size_t field_len(const char *payload, const char *key, const char **text_out) {
   struct json_object *o = json_tokener_parse(payload);
   TEST_ASSERT_NOT_NULL(o);
   static char last[4];
   const char *t = json_object_get_string(json_object_object_get(o, key));
   const size_t n = t ? strlen(t) : 0;
   snprintf(last, sizeof(last), "%s", n >= 3 ? t + n - 3 : "");
   if (text_out) {
      *text_out = last; /* its last three bytes */
   }
   json_object_put(o);
   return n;
}

/* The agent's report is kept whole for the job's view, to its own cap and on a
 * whole character past it; every other field still stops at the usual cap. */
static void test_agent_report_kept_whole(void) {
   const size_t sizes[] = { EVENT_AGENT_TEXT_CAP + 1, 20000 };
   for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
      char *p = report_payload(sizes[i], 0);
      TEST_ASSERT_EQUAL_size_t(sizes[i], field_len(p, EVENT_AGENT_REPORT_FIELD, NULL));
      TEST_ASSERT_EQUAL_size_t(EVENT_AGENT_TEXT_CAP, field_len(p, "error", NULL));
      free(p);
   }
   /* Over its cap, with a dash across the cut: the dash goes, whole. */
   char *p = report_payload(EVENT_AGENT_REPORT_CAP + 100, EVENT_AGENT_REPORT_CAP - 1);
   const char *tail = NULL;
   TEST_ASSERT_EQUAL_size_t(EVENT_AGENT_REPORT_CAP - 1,
                            field_len(p, EVENT_AGENT_REPORT_FIELD, &tail));
   TEST_ASSERT_EQUAL_STRING("rrr", tail);
   free(p);
   /* A dash ending right at the cap stays. */
   p = report_payload(EVENT_AGENT_REPORT_CAP + 100, EVENT_AGENT_REPORT_CAP - 3);
   TEST_ASSERT_EQUAL_size_t(EVENT_AGENT_REPORT_CAP, field_len(p, EVENT_AGENT_REPORT_FIELD, &tail));
   TEST_ASSERT_EQUAL_STRING("\xe2\x80\x94", tail);
   free(p);
}

/* Start-up: the missed events come first (the completion ends the job, with
 * its result kept), the cursor is saved, mode 600; nothing is left to check. */
static void test_thread_catches_up_then_saves_the_cursor(void) {
   char dir[] = "/tmp/dawn-cw-XXXXXX";
   TEST_ASSERT_NOT_NULL(mkdtemp(dir));
   snprintf(g_config.paths.data_dir_resolved, sizeof(g_config.paths.data_dir_resolved), "%s", dir);
   g_row.created_at = time(NULL) - 60;
   g_has_task = false; /* would fail the job, were it still open after the catch-up */
   atomic_store(&g_polls, 0);
   TEST_ASSERT_EQUAL_INT(SUCCESS, coding_watch_start());
   for (int i = 0; i < 200 && atomic_load(&g_polls) < 3; i++) {
      usleep(10 * 1000);
   }
   coding_watch_stop();
   TEST_ASSERT_EQUAL_STRING("done", g_end);
   TEST_ASSERT_EQUAL_STRING(CONV_EVENT_AGENT_END, g_last_kind);
   TEST_ASSERT_NOT_NULL(strstr(g_last_payload, "\"summary\":\"done\""));

   char path[512];
   snprintf(path, sizeof(path), "%s/coding_agent_agents.cursor", dir);
   FILE *f = fopen(path, "r");
   TEST_ASSERT_NOT_NULL(f);
   long long seq = 0;
   TEST_ASSERT_EQUAL_INT(1, fscanf(f, "%lld", &seq));
   fclose(f);
   TEST_ASSERT_EQUAL_INT(5, (int)seq);
   struct stat st;
   TEST_ASSERT_EQUAL_INT(0, stat(path, &st));
   TEST_ASSERT_EQUAL_INT(0600, st.st_mode & 0777);
   unlink(path);

   /* A job still open after the catch-up with no task at the gateway fails,
    * and its possible start is stopped. */
   row("running", JOB_KIND_CODING);
   g_row.created_at = time(NULL) - 60;
   g_end[0] = '\0';
   g_events_on = false;
   atomic_store(&g_polls, 0);
   TEST_ASSERT_EQUAL_INT(SUCCESS, coding_watch_start());
   for (int i = 0; i < 200 && atomic_load(&g_polls) < 3; i++) {
      usleep(10 * 1000);
   }
   coding_watch_stop();
   TEST_ASSERT_EQUAL_STRING("failed", g_end);
   TEST_ASSERT_EQUAL_STRING("the gateway has no record of it", g_end_why);
   TEST_ASSERT_EQUAL_INT(1, atomic_load(&g_cancels));
   unlink(path);
   rmdir(dir);
}

int main(void) {
   UNITY_BEGIN();
   RUN_TEST(test_steps_go_into_the_job);
   RUN_TEST(test_ends);
   RUN_TEST(test_end_keeps_files_to_check);
   RUN_TEST(test_dawn_asks_with_a_viewer);
   RUN_TEST(test_ended_job_takes_nothing_and_its_task_is_stopped);
   RUN_TEST(test_after_the_end);
   RUN_TEST(test_update_events);
   RUN_TEST(test_stale_end_of_a_revised_job);
   RUN_TEST(test_deleted_job);
   RUN_TEST(test_task_of_an_earlier_job_with_the_id);
   RUN_TEST(test_unreadable_job_is_left_alone);
   RUN_TEST(test_not_ours);
   RUN_TEST(test_agent_payload);
   RUN_TEST(test_agent_report_kept_whole);
   RUN_TEST(test_thread_catches_up_then_saves_the_cursor);
   return UNITY_END();
}
