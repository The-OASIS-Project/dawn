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
 * The WebUI protocol's version and feature flags (webui_protocol.h).
 */

#include "webui/webui_protocol.h"

#include <json-c/json.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "logging.h"
#include "utils/string_utils.h"
#include "webui/webui_email_client.h"
#include "webui/webui_memory_batches.h"

/* The feature flags, one line in docs/WEBSOCKET_PROTOCOL.md each.  Names are
 * stable snake_case; a flag is never removed while the protocol version
 * stands. */
static const char *const s_features[] = {
   /* POST /api/auth/logout with the socket open is safe: force_logout, then
    * close 4002 on the login's connections, the music socket closed by the
    * server, the reply at once with the cookie cleared. */
   "logout_closes_sockets",
   /* One login per app: login takes "app", every other request names its app
    * with ?app=, and each app's login lives in its own cookie
    * (dawn_session_<app>), so apps open in one browser don't share a login. */
   "app_logins",
   /* A text turn takes images only by id (image_ids); images[] is ignored.  A
    * bad, missing or foreign id, or too many, refuses the whole turn with
    * IMAGE_UNAVAILABLE / IMAGE_LIMIT / IMAGE_ERROR and saves nothing. */
   "image_turns_by_id",
   /* A text turn with no words but image_ids runs with just the images; one
    * with neither is refused with EMPTY_MESSAGE instead of dropped. */
   "image_only_turns",
   /* A text frame may carry client_ref; that turn's user transcript echo and
    * every error raised for it carry it back unchanged. */
   "turn_refs",
   /* A text frame may carry its documents as `attachments`; the daemon defuses
    * each body and builds the inlined form itself, so a document can't end its
    * own span. */
   "document_attachments",
   /* A text frame may carry from_visual: true for a prompt sent by a rendered
    * visual; no confirm counts in that turn.  A client sends a visual's prompt
    * only to a daemon advertising this, never as an ordinary turn. */
   "visual_prompt_guard",
   /* A login the daemon couldn't check (its database down or busy) is never
    * reported as ended: SERVICE_UNAVAILABLE on the socket, 503 over HTTP, a
    * connecting socket closed with 1013; a shutdown closes sockets with 1012
    * first.  So UNAUTHORIZED, authenticated:false and 4002 mean it ended. */
   "login_unavailable",
   /* A message may carry `req` in its payload: every error and every reply
    * sent as a JSON response to that connection while the message is handled
    * echoes it, and an error also names the message's type as request_type. */
   "request_refs",
   /* One turn per conversation: a turn sent while another runs on its
    * conversation waits (turn_waiting, then the reply; or turn_unsent if
    * stopped first, nothing saved), and stop_other_reply stops the turn it
    * waits for. */
   "turn_wait",
   /* A reply the user stops mid-stream is saved as far as it streamed: its
    * stream_end has reason "stopped" (will_persist when it is saved), its
    * message_appended and its rows wherever they are read carry stopped: true. */
   "stopped_replies_saved",
   /* A login ends after 7 days with no use (what the user's own actions send;
    * heartbeats, reconnects and automatic requests don't count), never more
    * than 30 days after sign-in; expires_at is on the session frame, every
    * pong and /api/auth/status. */
   "login_expiry",
   /* get_memory_graph answers (MEMORY_DISABLED while memory is off), and the
    * daemon pushes memory_graph_changed and memory_learned; memory_batch
    * carries change, and its fact ops subject_entity_id. */
   "memory_graph",
   /* get_memory_graph_response's entities carry name and entity_type, and
    * get_memory_items reads up to 50 graph items (entity, fact, summary,
    * relation) by item id. */
   "memory_items",
   /* context_injection and load_conversation_response carry context_items,
    * every memory item the model's context holds for the conversation, and
    * context_items_changed pushes the set when it changes without a turn. */
   "context_items",
#ifdef HAVE_ART_THUMBS
   /* GET /api/music/art/<art> takes size=64 or size=128: that thumbnail once
    * the music scan has made it, else the full cover cached for an hour.  Not
    * advertised by a build that can't make thumbnails. */
   "music_art_sizes",
   /* size=256 is a thumbnail size too, with the same rules as 64 and 128.
    * Each size added later gets its own flag, so a client asks only for the
    * sizes the daemon makes. */
   "music_art_size_256",
#endif
   /* A memory import is an upload: POST /api/memory/import answers 202 with an
    * import_id and the memory_import frame brings the result; the
    * import_memories request is answered with an error telling the page to
    * reload. */
   "memory_import_upload",
   /* A memory export is a download, GET /api/memory/export?format=json|text;
    * its JSON is version 2 (every kind of memory), which the import reads
    * fully; the import takes as_in_file; the export_memories request is
    * answered with an error telling the page to reload. */
   "memory_restore",
   /* The import takes replace=1 (a version 2 file replaces the user's memory
    * in one transaction, with a copy of what was there saved for
    * MEMORY_EXPORT_SAVED_DAYS) and from=saved (put that copy back);
    * GET /api/memory/export/saved downloads the copy. */
   "memory_replace",
   /* A reply's [words](conversation:ID) and [words](conversation:ID#MSG)
    * links name only conversations its user may open (the rest are saved as
    * their words), and an assistant row in load_conversation_response and
    * message_appended carries conversation_refs, the ones it may open now,
    * with their titles. */
   "conversation_refs",
   /* A question whose turn ended with no reply the user didn't stop (the
    * request failed, the model couldn't be reached, or it ended without a
    * word) is marked: its rows carry failed {reason, reasoning?}, and
    * turn_failed tells the user's browsers when a saved question is marked. */
   "failed_turns_marked",
};

/* The email panel's check (webui_email_panel.c); a build without the panel has
 * none, and the flag isn't advertised. */
#pragma weak webui_email_client_enabled
/* Memory's (webui_memory_batches.c): likewise. */
#pragma weak webui_memory_batches_enabled

/* Flags that depend on how the daemon runs, each with its check.  Same rules
 * as s_features. */
static const struct {
   const char *name;
   bool (*on)(void);
} s_runtime_features[] = {
   /* The mail panel's verbs answer: email_list, email_search, email_read,
    * email_set_flags, email_unread_counts (docs/WEBSOCKET_PROTOCOL.md, Email). */
   { "email_client", webui_email_client_enabled },
   /* A text turn may carry email_refs (one email the user attached, by account
    * and message id); the model reads it with the email tool, and the question
    * row comes back with email_ref (docs/WEBSOCKET_PROTOCOL.md, Email). */
   { "email_refs", webui_email_client_enabled },
   /* What memory learned per batch: list_memory_batches, undo_memory_batch,
    * keep_memory_op, and the memory_batch push (docs/WEBSOCKET_PROTOCOL.md,
    * Memory, Consolidation).  While memory is enabled. */
   { "memory_batches", webui_memory_batches_enabled },
};

static bool append_feature(char *out, size_t size, size_t *len, bool first, const char *name) {
   const int n = snprintf(out + *len, size - *len, "%s\"%s\"", first ? "" : ",", name);
   if (n < 0 || (size_t)n >= size - *len)
      return false;
   *len += (size_t)n;
   return true;
}

size_t webui_protocol_json_max_len(void) {
   char head[64];
   size_t len = (size_t)snprintf(head, sizeof(head), "\"protocol\":%d,\"features\":[",
                                 WEBUI_PROTOCOL_VERSION);
   for (size_t i = 0; i < sizeof(s_features) / sizeof(s_features[0]); i++) {
      len += strlen(s_features[i]) + 3; /* quotes and a comma */
   }
   for (size_t i = 0; i < sizeof(s_runtime_features) / sizeof(s_runtime_features[0]); i++) {
      len += strlen(s_runtime_features[i].name) + 3;
   }
   return len + 1; /* the closing bracket (one comma fewer than counted) */
}

/* Not every flag fit: none are sent (a client then assumes the oldest DAWN). */
static size_t overflow(char *out) {
   OLOG_ERROR("webui_protocol: the feature flags don't fit their buffer; none advertised");
   out[0] = '\0';
   return 0;
}

size_t webui_protocol_json_members(char *out, size_t size) {
   if (!out || size == 0) {
      return 0;
   }
   size_t len = 0;
   int n = snprintf(out, size, "\"protocol\":%d,\"features\":[", WEBUI_PROTOCOL_VERSION);
   if (n < 0 || (size_t)n >= size) {
      return overflow(out);
   }
   len = (size_t)n;
   bool first = true;
   for (size_t i = 0; i < sizeof(s_features) / sizeof(s_features[0]); i++) {
      if (!append_feature(out, size, &len, first, s_features[i])) {
         return overflow(out);
      }
      first = false;
   }
   for (size_t i = 0; i < sizeof(s_runtime_features) / sizeof(s_runtime_features[0]); i++) {
      if (!s_runtime_features[i].on || !s_runtime_features[i].on())
         continue;
      if (!append_feature(out, size, &len, first, s_runtime_features[i].name)) {
         return overflow(out);
      }
      first = false;
   }
   if (len + 2 > size) {
      return overflow(out);
   }
   out[len++] = ']';
   out[len] = '\0';
   return len;
}

/* A client-supplied string for the log: at most out_size - 1 printable ASCII
 * characters, anything else as '?'. */
static void printable(const char *in, char *out, size_t out_size) {
   size_t i = 0;
   for (; in && in[i] && i + 1 < out_size; i++) {
      const unsigned char c = (unsigned char)in[i];
      out[i] = (c >= 0x20 && c < 0x7f) ? (char)c : '?';
   }
   out[i] = '\0';
}

void webui_protocol_note_client(struct json_object *payload, bool *noted) {
   if (!payload || !noted || *noted) {
      return;
   }
   struct json_object *client = NULL;
   if (!json_object_object_get_ex(payload, "client", &client) ||
       !json_object_is_type(client, json_type_object)) {
      return;
   }
   *noted = true;
   struct json_object *field = NULL;
   char name[48] = "?";
   char version[32] = "?";
   int protocol = 0;
   if (json_object_object_get_ex(client, "name", &field)) {
      printable(json_object_get_string(field), name, sizeof(name));
   }
   if (json_object_object_get_ex(client, "version", &field)) {
      printable(json_object_get_string(field), version, sizeof(version));
   }
   if (json_object_object_get_ex(client, "protocol", &field)) {
      protocol = json_object_get_int(field);
   }
   if (protocol != WEBUI_PROTOCOL_VERSION) {
      OLOG_WARNING("WebUI: client %s %s speaks protocol %d; this server speaks %d", name, version,
                   protocol, WEBUI_PROTOCOL_VERSION);
   } else {
      OLOG_INFO("WebUI: client %s %s (protocol %d)", name, version, protocol);
   }
}

/* A client string safe to echo back: at most max bytes, no control characters,
 * valid UTF-8 (one bad byte closes the client's socket). */
static bool echo_ok(const char *s, size_t len, size_t max) {
   if (!s || len > max)
      return false;
   for (size_t i = 0; i < len; i++) {
      const unsigned char c = (unsigned char)s[i];
      if (c < 0x20 || c == 0x7f)
         return false;
   }
   return utf8_is_valid(s, len);
}

bool webui_protocol_echo_ok(const char *s) {
   return s && echo_ok(s, strlen(s), WEBUI_REQ_MAX);
}

bool webui_protocol_payload_req(struct json_object *payload,
                                size_t max,
                                char *out,
                                size_t out_size) {
   struct json_object *req_obj;
   if (!payload || !out || out_size == 0 || !json_object_object_get_ex(payload, "req", &req_obj) ||
       !json_object_is_type(req_obj, json_type_string))
      return false;
   const char *req = json_object_get_string(req_obj);
   const size_t len = (size_t)json_object_get_string_len(req_obj);
   /* strlen too: an embedded NUL would cut the echo short of what was checked */
   if (!req || strlen(req) != len || len >= out_size || !echo_ok(req, len, max))
      return false;
   memcpy(out, req, len + 1);
   return true;
}

/* The request this thread is handling (see webui_protocol_request_begin). */
static __thread const void *t_request_owner;
static __thread char t_request_type[WEBUI_REQ_MAX + 1];
static __thread char t_request_req[WEBUI_REQ_MAX + 1];
static __thread bool t_request_has_type; /* an empty one is echoed too */
static __thread bool t_request_has_req;

void webui_protocol_request_begin(const void *owner,
                                  const char *type,
                                  struct json_object *payload) {
   t_request_owner = owner;
   t_request_has_type = webui_protocol_echo_ok(type);
   snprintf(t_request_type, sizeof(t_request_type), "%s", t_request_has_type ? type : "");
   t_request_has_req = webui_protocol_payload_req(payload, WEBUI_REQ_MAX, t_request_req,
                                                  sizeof(t_request_req));
}

void webui_protocol_request_end(void) {
   t_request_owner = NULL;
   t_request_has_type = false;
   t_request_has_req = false;
}

bool webui_protocol_request_stamp(const void *owner, struct json_object *payload, bool with_type) {
   if (!owner || owner != t_request_owner || !json_object_is_type(payload, json_type_object))
      return false;
   if (with_type && t_request_has_type && !json_object_object_get_ex(payload, "request_type", NULL))
      json_object_object_add(payload, "request_type", json_object_new_string(t_request_type));
   if (!t_request_has_req || json_object_object_get_ex(payload, "req", NULL))
      return false;
   json_object_object_add(payload, "req", json_object_new_string(t_request_req));
   return true;
}
