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
 * Moving memories in and out of the WebUI.  An export is a download,
 * GET /api/memory/export: the file is written to a temporary file and served
 * from it.  It is built on the WebSocket service thread, which serves every
 * client: about 87 ms for 16,000 rows on a Jetson Orin; a build over
 * EXPORT_BUILD_BUDGET_MS (about 45,000 rows) is the point to move it to a
 * worker.  An import is an HTTP upload, read on the libwebsockets
 * thread; the import itself (parse, match, write) runs on a detached worker holding
 * the user's memory-job slot, which answers with a memory_import frame to the
 * user's browser tabs (by user id: the worker holds no connection).  The
 * WebSocket requests these replaced, export_memories and import_memories,
 * are answered "reload".
 */

#include "webui/webui_memory_transfer.h"

#include <json-c/json.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "auth/auth_db.h"
#include "config/dawn_config.h"
#include "core/session_prefix.h"
#include "dawn_error.h"
#include "logging.h"
#include "memory/memory_export.h"
#include "memory/memory_graph.h"
#include "memory/memory_import.h"
#include "tools/document_note_glosses.h"
#include "webui/webui_handlers.h"
#include "webui/webui_internal.h"

/* 202 Accepted: libwebsockets names no constant for it. */
#define HTTP_STATUS_IMPORT_ACCEPTED 202u

/* Room for a reply's headers: the security headers (~430 bytes), the status,
 * the type and the length. */
#define REPLY_HEADERS_MAX 1024
/* A JSON reply this file writes: an error (its fixed text) or the 202's ids. */
#define REPLY_BODY_MAX 256
/* A query argument this route reads (commit=, format=, forgotten=,
 * as_in_file=) or a Content-Length: a few characters each. */
#define SHORT_HEADER_MAX 32

/* An import's audit details: its outcome and row counts (never a memory's
 * text). */
#define AUDIT_DETAILS_MAX 128

/* First buffer for a body sent without a Content-Length. */
#define UPLOAD_INITIAL_CAP (64u * 1024u)

#define ERR_BUSY "Memory is busy with another change; try again shortly."
#define ERR_RELOAD "This page is out of date. Reload it to import memories."
#define ERR_EXPORT_BUSY "Memory is busy with another change; export when it has finished."
#define ERR_RELOAD_EXPORT "This page is out of date. Reload it to export memories."

struct memory_import_upload {
   int user_id;
   char username[AUTH_USERNAME_MAX]; /* for the audit log */
   char ip[AUTH_IP_MAX];
   memory_import_opts_t opts;
   char *body;
   size_t len;
   size_t cap;
   bool too_large;
};

typedef struct {
   memory_import_opts_t opts;
   char username[AUTH_USERNAME_MAX];
   char ip[AUTH_IP_MAX];
   uint32_t import_id;
   char *body;
   size_t len;
} import_job_t;

/* Ids a tab matches its frame by (a tab's import outlives no restart). */
static atomic_uint s_next_import_id;

/* Reply @p status with the JSON @p body.  The close code. */
static int send_json(struct lws *wsi, unsigned int status, const char *body) {
   unsigned char buffer[LWS_PRE + REPLY_HEADERS_MAX];
   unsigned char *start = &buffer[LWS_PRE];
   unsigned char *p = start;
   unsigned char *end = &buffer[sizeof(buffer) - 1];
   const size_t len = strlen(body);
   if (lws_add_http_header_status(wsi, status, &p, end) ||
       lws_add_http_header_by_token(wsi, WSI_TOKEN_HTTP_CONTENT_TYPE,
                                    (unsigned char *)"application/json", 16, &p, end) ||
       lws_add_http_header_content_length(wsi, (unsigned long)len, &p, end) ||
       webui_add_security_headers(wsi, &p, end) || lws_finalize_http_header(wsi, &p, end)) {
      return LWS_CLOSE_CONNECTION;
   }
   if (lws_write(wsi, start, (size_t)(p - start), LWS_WRITE_HTTP_HEADERS) >= 0) {
      lws_write(wsi, (unsigned char *)body, len, LWS_WRITE_HTTP_FINAL);
   }
   return LWS_CLOSE_CONNECTION;
}

/* @p error is one of this file's fixed strings (no quote or backslash to escape). */
static int send_error(struct lws *wsi, unsigned int status, const char *error) {
   char body[REPLY_BODY_MAX];
   snprintf(body, sizeof(body), "{\"success\":false,\"error\":\"%s\",\"max_bytes\":%u}", error,
            MEMORY_IMPORT_MAX_BYTES);
   return send_json(wsi, status, body);
}

/* Query argument @p name ("commit=") equal to @p value. */
static bool arg_is(struct lws *wsi, const char *name, const char *value) {
   char buf[SHORT_HEADER_MAX];
   const char *v = lws_get_urlarg_by_name(wsi, name, buf, sizeof(buf));
   return v && strcmp(v, value) == 0;
}

static int start_job(struct lws *wsi, memory_import_upload_t *up, bool claimed);

/* POST .../import?from=saved: no body is read; the import puts back the copy
 * the last Replace saved, read by the worker.  Under the user's memory-job
 * slot (no Replace of theirs can be running), a copy a committed Replace left
 * waiting is put in place first, so it is found; one that can't be is left to
 * the worker, which says so. */
static int start_saved(struct lws *wsi, const auth_session_t *session) {
   const int user_id = session->user_id;
   if (!webui_memory_job_claim(user_id)) {
      return send_error(wsi, HTTP_STATUS_CONFLICT, ERR_BUSY);
   }
   if (memory_export_saved_settle(user_id) == SUCCESS && memory_export_saved_at(user_id) == 0) {
      webui_memory_job_release(user_id);
      return send_json(wsi, HTTP_STATUS_NOT_FOUND,
                       "{\"success\":false,\"error\":\"" MEMORY_EXPORT_SAVED_NONE_TEXT "\"}");
   }
   memory_import_upload_t *up = calloc(1, sizeof(*up));
   if (!up) {
      webui_memory_job_release(user_id);
      return send_error(wsi, HTTP_STATUS_INTERNAL_SERVER_ERROR, "Out of memory");
   }
   up->user_id = user_id;
   snprintf(up->username, sizeof(up->username), "%s", session->username);
   snprintf(up->ip, sizeof(up->ip), "unknown");
   lws_get_peer_simple(wsi, up->ip, sizeof(up->ip));
   up->opts = (memory_import_opts_t){
      .user_id = user_id,
      .commit = arg_is(wsi, "commit=", "1"),
      .include_forgotten = arg_is(wsi, "forgotten=", "1"),
      .as_in_file = true,
      .replace = true,
      .from_saved = true,
      .format = MEMORY_IMPORT_FORMAT_JSON,
   };
   return start_job(wsi, up, true);
}

int webui_memory_import_upload_start(struct lws *wsi,
                                     memory_import_upload_t **out,
                                     const auth_session_t *session) {
   const int user_id = session->user_id;
   *out = NULL;
   if (arg_is(wsi, "from=", "saved")) {
      return start_saved(wsi, session); /* no body */
   }
   char cl[SHORT_HEADER_MAX];
   size_t expect = 0;
   if (lws_hdr_copy(wsi, cl, sizeof(cl), WSI_TOKEN_HTTP_CONTENT_LENGTH) > 0) {
      char *endp = NULL;
      const long long n = strtoll(cl, &endp, 10);
      if (*endp != '\0' || n < 0 || (unsigned long long)n > MEMORY_IMPORT_MAX_BYTES) {
         OLOG_INFO("memory_import: user %d upload refused: too large", user_id);
         return send_error(wsi, HTTP_STATUS_REQ_ENTITY_TOO_LARGE, "File too large");
      }
      if (n == 0) {
         OLOG_INFO("memory_import: user %d upload refused: empty", user_id);
         return send_error(wsi, HTTP_STATUS_BAD_REQUEST, "Empty file");
      }
      expect = (size_t)n;
   }

   memory_import_upload_t *up = calloc(1, sizeof(*up));
   if (up) {
      up->cap = expect > 0 ? expect + 1 : UPLOAD_INITIAL_CAP;
      up->body = malloc(up->cap);
   }
   if (!up || !up->body) {
      free(up);
      return send_error(wsi, HTTP_STATUS_INTERNAL_SERVER_ERROR, "Out of memory");
   }
   up->user_id = user_id;
   snprintf(up->username, sizeof(up->username), "%s", session->username);
   snprintf(up->ip, sizeof(up->ip), "unknown");
   lws_get_peer_simple(wsi, up->ip, sizeof(up->ip));
   up->opts.user_id = user_id;
   up->opts.commit = arg_is(wsi, "commit=", "1");
   up->opts.include_forgotten = arg_is(wsi, "forgotten=", "1");
   up->opts.as_in_file = arg_is(wsi, "as_in_file=", "1");
   up->opts.replace = arg_is(wsi, "replace=", "1");
   up->opts.format = arg_is(wsi, "format=", "json")   ? MEMORY_IMPORT_FORMAT_JSON
                     : arg_is(wsi, "format=", "text") ? MEMORY_IMPORT_FORMAT_TEXT
                                                      : MEMORY_IMPORT_FORMAT_AUTO;
   *out = up;
   return 0;
}

int webui_memory_import_upload_body(struct lws *wsi,
                                    memory_import_upload_t *up,
                                    const void *data,
                                    size_t len) {
   (void)wsi;
   if (up->too_large || len == 0) {
      return 0; /* read to the end, answered at completion */
   }
   if (len > MEMORY_IMPORT_MAX_BYTES - up->len) {
      up->too_large = true;
      return 0;
   }
   if (up->len + len >= up->cap) {
      size_t cap = up->cap * 2;
      if (cap < up->len + len + 1) {
         cap = up->len + len + 1;
      }
      if (cap > (size_t)MEMORY_IMPORT_MAX_BYTES + 1) {
         cap = (size_t)MEMORY_IMPORT_MAX_BYTES + 1;
      }
      char *grown = realloc(up->body, cap);
      if (!grown) {
         OLOG_ERROR("WebUI: memory import upload: out of memory at %zu bytes", up->len);
         return LWS_CLOSE_CONNECTION;
      }
      up->body = grown;
      up->cap = cap;
   }
   memcpy(up->body + up->len, data, len);
   up->len += len;
   return 0;
}

void webui_memory_import_upload_free(memory_import_upload_t *up) {
   if (up) {
      free(up->body);
      free(up);
   }
}

/* The rows a Replace's report says it removed, all kinds together. */
static int replace_removed(json_object *payload) {
   json_object *rp = NULL;
   json_object *removes = NULL;
   int n = 0;
   if (json_object_object_get_ex(payload, "replace", &rp) &&
       json_object_object_get_ex(rp, "removes", &removes)) {
      json_object_object_foreach(removes, key, val) {
         (void)key;
         n += json_object_get_int(val);
      }
   }
   return n;
}

/* Whether a commit's run completed.  One that stopped part way was stopped by
 * a failed write or the daemon going down: no more work is started after it. */
static bool import_completed(json_object *payload) {
   json_object *v = NULL;
   return payload && json_object_object_get_ex(payload, "success", &v) &&
          json_object_get_boolean(v);
}

static void *import_worker(void *arg) {
   import_job_t *job = (import_job_t *)arg;
   const int user_id = job->opts.user_id;
   int added = 0;
   json_object *payload = memory_import_run(&job->opts, job->body, job->len, &added);
   free(job->body);
   job->body = NULL;
   const bool replaced = job->opts.replace && job->opts.commit && import_completed(payload);
   if (replaced) {
      /* Conversations still open were sent the old USER MEMORY: their next
       * turn sends the new one.  Nothing is marked removed, so item lines
       * already sent stay (for a file of the same store, the same memories
       * under new ids).  Before the reply, as Delete All's. */
      (void)session_withdraw_forgotten(user_id, true);
   }
   int glosses = 0;
   if (job->opts.commit && import_completed(payload)) {
      /* Notes' memory glosses aren't in a file: any note without one gets it
       * (none when they all have one).  Not after an import that was refused,
       * which changes nothing, or one that stopped: importing the file again
       * finishes both. */
      (void)document_note_glosses_rebuild(user_id, &glosses, NULL, NULL);
   }
   /* Free the user's slot before replying, so a tab acting on the reply at
    * once (Import after a preview) isn't told it's busy. */
   webui_memory_job_release(user_id);

   if (!payload) {
      payload = json_object_new_object();
      json_object_object_add(payload, "success", json_object_new_boolean(0));
      json_object_object_add(payload, "error", json_object_new_string("Out of memory"));
   }
   if (job->opts.commit) {
      /* Counts only: never a memory's text. */
      json_object *ok = NULL;
      json_object *stopped = NULL;
      const bool done = json_object_object_get_ex(payload, "success", &ok) &&
                        json_object_get_boolean(ok);
      const bool part = json_object_object_get_ex(payload, "stopped", &stopped) &&
                        json_object_get_boolean(stopped);
      char details[AUDIT_DETAILS_MAX];
      if (job->opts.replace) {
         snprintf(details, sizeof(details), "%s%s, %d rows removed, %d rows added",
                  job->opts.from_saved ? "saved copy put back, " : "",
                  done ? "complete" : "failed (nothing changed)",
                  done ? replace_removed(payload) : 0, done ? added : 0);
      } else {
         snprintf(details, sizeof(details), "%s, %d rows added",
                  done ? "complete" : (part ? "stopped" : "failed"), added);
      }
      auth_db_log_event(job->opts.replace ? "MEMORY_REPLACED" : "MEMORY_IMPORTED", job->username,
                        job->ip, details);
   }
   json_object_object_add(payload, "import_id", json_object_new_int64(job->import_id));
   json_object_object_add(payload, "committed", json_object_new_boolean(job->opts.commit));
   json_object_object_add(payload, "max_bytes", json_object_new_int64(MEMORY_IMPORT_MAX_BYTES));
   json_object *frame = json_object_new_object();
   json_object_object_add(frame, "type", json_object_new_string("memory_import"));
   json_object_object_add(frame, "payload", payload);
   if (job->opts.commit && (added > 0 || glosses > 0 || replaced)) {
      memory_graph_changed_notify(user_id);
   }
   webui_broadcast_json_to_user(user_id, frame, /*browsers_only=*/true);
   free(job);
   return NULL;
}

int webui_memory_import_upload_complete(struct lws *wsi, memory_import_upload_t *up) {
   if (up->too_large) {
      OLOG_INFO("memory_import: user %d upload refused: too large", up->user_id);
      webui_memory_import_upload_free(up);
      return send_error(wsi, HTTP_STATUS_REQ_ENTITY_TOO_LARGE, "File too large");
   }
   if (up->len == 0) {
      OLOG_INFO("memory_import: user %d upload refused: empty", up->user_id);
      webui_memory_import_upload_free(up);
      return send_error(wsi, HTTP_STATUS_BAD_REQUEST, "Empty file");
   }
   return start_job(wsi, up, false);
}

/* The user's memory-job slot claimed (unless the caller has, @p claimed) and
 * the worker started on @p up (freed): 202 {import_id}, or 409 while another
 * memory job of the user's runs. */
static int start_job(struct lws *wsi, memory_import_upload_t *up, bool claimed) {
   if (!claimed && !webui_memory_job_claim(up->user_id)) {
      OLOG_INFO("memory_import: user %d upload refused: busy (%zu bytes)", up->user_id, up->len);
      webui_memory_import_upload_free(up);
      return send_error(wsi, HTTP_STATUS_CONFLICT, ERR_BUSY);
   }
   import_job_t *job = calloc(1, sizeof(*job));
   if (!job) {
      webui_memory_job_release(up->user_id);
      webui_memory_import_upload_free(up);
      return send_error(wsi, HTTP_STATUS_INTERNAL_SERVER_ERROR, "Out of memory");
   }
   const unsigned int id = atomic_fetch_add(&s_next_import_id, 1) + 1;
   job->opts = up->opts;
   memcpy(job->username, up->username, sizeof(job->username));
   memcpy(job->ip, up->ip, sizeof(job->ip));
   job->import_id = id;
   job->body = up->body; /* the worker's now */
   job->len = up->len;
   up->body = NULL;
   webui_memory_import_upload_free(up);

   pthread_t thread;
   pthread_attr_t attr;
   pthread_attr_init(&attr);
   pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
   const int rc = pthread_create(&thread, &attr, import_worker, job);
   pthread_attr_destroy(&attr);
   if (rc != 0) {
      OLOG_ERROR("WebUI: could not start the memory import worker (%d)", rc);
      webui_memory_job_release(job->opts.user_id);
      free(job->body);
      free(job);
      return send_error(wsi, HTTP_STATUS_INTERNAL_SERVER_ERROR, "Could not start the import");
   }
   char body[REPLY_BODY_MAX];
   snprintf(body, sizeof(body), "{\"import_id\":%u,\"max_bytes\":%u}", id, MEMORY_IMPORT_MAX_BYTES);
   return send_json(wsi, HTTP_STATUS_IMPORT_ACCEPTED, body);
}

/* Room for the download's extra headers: the security headers (~430 bytes),
 * its cache policy and its file name. */
#define EXPORT_HEADERS_MAX 1024

/* An export built on the service thread longer than this holds up every
 * client: the point to move the build to a worker (ms). */
#define EXPORT_BUILD_BUDGET_MS 250

static struct timespec mono_now(void) {
   struct timespec t;
   clock_gettime(CLOCK_MONOTONIC, &t);
   return t;
}

/* The download's extra headers into @p out: the security headers, no caching,
 * and the attachment named "dawn-memory-<@p what>YYYY-MM-DD" with @p when's
 * date.  Their length, or 0. */
static int export_headers(char *out, size_t size, bool text, const char *what, time_t when) {
   char date[sizeof("YYYY-MM-DD")];
   struct tm tm;
   if (!localtime_r(&when, &tm) || strftime(date, sizeof(date), "%Y-%m-%d", &tm) == 0) {
      snprintf(date, sizeof(date), "export");
   }
   int sec_len = 0;
   const char *sec = webui_get_static_security_headers(&sec_len);
   const int len = snprintf(out, size,
                            "%.*sCache-Control: no-store\r\n"
                            "Content-Disposition: attachment; filename=\"dawn-memory-%s%s.%s\"\r\n",
                            sec_len, sec, what, date, text ? "txt" : "json");
   return len > 0 && (size_t)len < size ? len : 0;
}

/* The file for @p user_id written to a temporary file (@p path), with the
 * user's memory-job slot held only while it is built, so it is never read
 * half way through an import or a delete.  The HTTP status to answer with
 * when it isn't made (0: made). */
static unsigned int export_build(int user_id,
                                 bool text,
                                 char *path,
                                 size_t size,
                                 memory_export_counts_t *counts) {
   if (!webui_memory_job_claim(user_id)) {
      return HTTP_STATUS_CONFLICT;
   }
   const struct timespec t0 = mono_now();
   const int rc = memory_export_temp_file(user_id, text ? MEMORY_EXPORT_TEXT : MEMORY_EXPORT_JSON,
                                          path, size, counts);
   const struct timespec t1 = mono_now();
   webui_memory_job_release(user_id);
   if (rc != SUCCESS) {
      return HTTP_STATUS_INTERNAL_SERVER_ERROR;
   }
   const long ms = (long)((t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000);
   if (ms > EXPORT_BUILD_BUDGET_MS) {
      OLOG_WARNING("WebUI: memory export for user %d (%d facts, %d relations) built in %ld ms, "
                   "over the %d ms the service thread can spare",
                   user_id, counts->facts, counts->relations, ms, EXPORT_BUILD_BUDGET_MS);
   } else {
      OLOG_INFO("WebUI: memory export for user %d (%d facts, %d preferences, %d entities, %d "
                "relations, %d summaries, %d contacts) built in %ld ms",
                user_id, counts->facts, counts->preferences, counts->entities, counts->relations,
                counts->summaries, counts->contacts, ms);
   }
   return 0;
}

int webui_memory_export_serve(struct lws *wsi, const auth_session_t *session) {
   char fmt[SHORT_HEADER_MAX];
   const char *f = lws_get_urlarg_by_name(wsi, "format=", fmt, sizeof(fmt));
   if (f && strcmp(f, "json") != 0 && strcmp(f, "text") != 0) {
      return send_json(wsi, HTTP_STATUS_BAD_REQUEST,
                       "{\"success\":false,\"error\":\"Invalid format (use 'json' or 'text')\"}");
   }
   const bool text = f && strcmp(f, "text") == 0;

   /* Files a stop left between writing and serving (this one's name goes as
    * soon as it is open). */
   memory_export_sweep();
   char path[CONFIG_PATH_MAX + NAME_MAX];
   memory_export_counts_t counts;
   const unsigned int refused = export_build(session->user_id, text, path, sizeof(path), &counts);
   if (refused) {
      return send_json(wsi, refused,
                       refused == HTTP_STATUS_CONFLICT
                           ? "{\"success\":false,\"error\":\"" ERR_EXPORT_BUSY "\"}"
                           : "{\"success\":false,\"error\":\"Couldn't read your memory; try "
                             "again.\"}");
   }
   char headers[EXPORT_HEADERS_MAX];
   const int len = export_headers(headers, sizeof(headers), text, "", time(NULL));
   const int n = len > 0
                     ? lws_serve_http_file(wsi, path,
                                           text ? "text/plain; charset=utf-8" : "application/json",
                                           headers, len)
                     : -1;
   /* lws holds the file open from here: the name goes now, the bytes when it
    * closes it (a stop before then leaves nothing for the sweep either). */
   unlink(path);
   if (n < 0) {
      OLOG_ERROR("WebUI: memory export for user %d couldn't be served", session->user_id);
      return LWS_CLOSE_CONNECTION;
   }
   char ip[AUTH_IP_MAX] = "unknown";
   lws_get_peer_simple(wsi, ip, sizeof(ip));
   auth_db_log_event("MEMORY_EXPORTED", session->username, ip, text ? "text" : "json");
   if (n > 0 && lws_http_transaction_completed(wsi)) {
      return LWS_CLOSE_CONNECTION;
   }
   return 0;
}

int webui_memory_export_saved_serve(struct lws *wsi, const auth_session_t *session) {
   char path[CONFIG_PATH_MAX + NAME_MAX];
   const time_t saved_at = memory_export_saved_at(session->user_id);
   if (saved_at == 0 || !memory_export_saved_path(session->user_id, path, sizeof(path))) {
      return send_json(wsi, HTTP_STATUS_NOT_FOUND,
                       "{\"success\":false,\"error\":\"There is no saved copy.\"}");
   }
   char headers[EXPORT_HEADERS_MAX];
   const int len = export_headers(headers, sizeof(headers), false, "before-replace-", saved_at);
   /* The copy stays: it is put back from, until it is replaced or ages out. */
   const int n = len > 0 ? lws_serve_http_file(wsi, path, "application/json", headers, len) : -1;
   if (n < 0) {
      OLOG_ERROR("WebUI: user %d's saved memory copy couldn't be served", session->user_id);
      return LWS_CLOSE_CONNECTION;
   }
   char ip[AUTH_IP_MAX] = "unknown";
   lws_get_peer_simple(wsi, ip, sizeof(ip));
   auth_db_log_event("MEMORY_EXPORTED", session->username, ip, "saved copy");
   if (n > 0 && lws_http_transaction_completed(wsi)) {
      return LWS_CLOSE_CONNECTION;
   }
   return 0;
}

void handle_export_memories(ws_connection_t *conn, struct json_object *payload) {
   (void)payload;
   if (!conn_require_auth(conn)) {
      return;
   }
   json_object *response = json_object_new_object();
   json_object *resp_payload = json_object_new_object();
   json_object_object_add(response, "type", json_object_new_string("export_memories_response"));
   json_object_object_add(resp_payload, "success", json_object_new_boolean(0));
   json_object_object_add(resp_payload, "error", json_object_new_string(ERR_RELOAD_EXPORT));
   json_object_object_add(response, "payload", resp_payload);
   send_json_response(conn, response);
   json_object_put(response);
}

void handle_import_memories(ws_connection_t *conn, struct json_object *payload) {
   (void)payload;
   if (!conn_require_auth(conn)) {
      return;
   }
   json_object *response = json_object_new_object();
   json_object *resp_payload = json_object_new_object();
   json_object_object_add(response, "type", json_object_new_string("import_memories_response"));
   json_object_object_add(resp_payload, "success", json_object_new_boolean(0));
   json_object_object_add(resp_payload, "error", json_object_new_string(ERR_RELOAD));
   json_object_object_add(response, "payload", resp_payload);
   send_json_response(conn, response);
   json_object_put(response);
}
