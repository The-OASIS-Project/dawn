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
 * Moving memories in and out of the WebUI.  export_memories answers in one
 * frame (memory_export.c builds it).  An import is an HTTP upload, read on the
 * libwebsockets thread;
 * the import itself (parse, match, write) runs on a detached worker holding
 * the user's memory-job slot, which answers with a memory_import frame to the
 * user's browser tabs (by user id: the worker holds no connection).  The
 * WebSocket request this replaced, import_memories, is answered "reload".
 */

#include "webui/webui_memory_transfer.h"

#include <json-c/json.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

/* First buffer for a body sent without a Content-Length. */
#define UPLOAD_INITIAL_CAP (64u * 1024u)

#define ERR_BUSY "Memory is busy with another change; try again shortly."
#define ERR_RELOAD "This page is out of date. Reload it to import memories."

struct memory_import_upload {
   int user_id;
   memory_import_opts_t opts;
   char *body;
   size_t len;
   size_t cap;
   bool too_large;
};

typedef struct {
   memory_import_opts_t opts;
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

int webui_memory_import_upload_start(struct lws *wsi, memory_import_upload_t **out, int user_id) {
   *out = NULL;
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
   up->opts.user_id = user_id;
   up->opts.commit = arg_is(wsi, "commit=", "1");
   up->opts.include_forgotten = arg_is(wsi, "forgotten=", "1");
   up->opts.as_in_file = arg_is(wsi, "as_in_file=", "1");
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
   json_object_object_add(payload, "import_id", json_object_new_int64(job->import_id));
   json_object_object_add(payload, "committed", json_object_new_boolean(job->opts.commit));
   json_object_object_add(payload, "max_bytes", json_object_new_int64(MEMORY_IMPORT_MAX_BYTES));
   json_object *frame = json_object_new_object();
   json_object_object_add(frame, "type", json_object_new_string("memory_import"));
   json_object_object_add(frame, "payload", payload);
   if (job->opts.commit && (added > 0 || glosses > 0)) {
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
   if (!webui_memory_job_claim(up->user_id)) {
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

/**
 * @brief Export all memories for the current user
 *
 * Supports two formats:
 * - "json": DAWN's own file (facts, preferences, entities and their relations)
 * - "text": Human-readable text (portable to other AIs)
 */
void handle_export_memories(ws_connection_t *conn, struct json_object *payload) {
   if (!conn_require_auth(conn)) {
      return;
   }

   json_object *response = json_object_new_object();
   json_object_object_add(response, "type", json_object_new_string("export_memories_response"));
   json_object *resp_payload = json_object_new_object();

   /* Parse format (default: "json") */
   const char *format = "json";
   if (payload) {
      json_object *fmt_obj;
      if (json_object_object_get_ex(payload, "format", &fmt_obj)) {
         format = json_object_get_string(fmt_obj);
      }
   }

   /* Validate format */
   if (strcmp(format, "json") != 0 && strcmp(format, "text") != 0) {
      json_object_object_add(resp_payload, "success", json_object_new_boolean(0));
      json_object_object_add(resp_payload, "error",
                             json_object_new_string("Invalid format (use 'json' or 'text')"));
      json_object_object_add(response, "payload", resp_payload);
      send_json_response(conn, response);
      json_object_put(response);
      return;
   }
   /* Copy format before response is freed (format may point into payload JSON) */
   const bool is_text = (strcmp(format, "text") == 0);

   memory_export_fill(conn->auth_user_id, is_text, resp_payload);

   json_object_object_add(response, "payload", resp_payload);
   send_json_response(conn, response);
   json_object_put(response);

   OLOG_INFO("WebUI: User %d exported memories (format=%s)", conn->auth_user_id,
             is_text ? "text" : "json");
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
