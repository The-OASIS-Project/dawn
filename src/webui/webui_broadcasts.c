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
 * WebUI broadcasts — server-to-client fan-out helpers.
 *
 * Every function in this file iterates the active-connection registry
 * (s_active_connections + s_conn_registry_mutex, declared in
 * webui_internal.h) to push a message to one user's authenticated
 * sessions or to all sessions.  Includes:
 *   - deliver_missed_notifications  (per-connection replay on reconnect)
 *   - scheduler_broadcast_notification / _briefing_notification / route_tts_to_user
 *   - webui_broadcast_conversation_renamed
 *   - webui_broadcast_silent_observation  (silent-observe listener
 *     callback registered with llm_silent_observe in webui_server_init)
 *   - webui_broadcast_context_injection  (Phase 1g-i per-turn focus block)
 *   - webui_broadcast_memory_notice / _memory_proposals_changed
 *
 * Split out of webui_server.c so that file can stay under the size limits
 * in CLAUDE.md.  All cross-module entry points are declared in
 * webui_internal.h; the connection-registry state stays defined in
 * webui_server.c and is reached via the externs in that header.
 */

#include <json-c/json.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "auth/auth_db.h"
#include "auth/auth_db_messages.h"
#include "core/attention/attention.h"
#include "core/conv_event.h"
#include "core/focus/focus_candidate_helpers.h"
#include "core/focus/focus_source.h"
#include "core/image_rehydrate.h" /* image_marker_collect_ids (reply-body image retention) */
#include "core/job_manager.h"
#include "core/job_reinvoke.h"
#include "core/missed_notifications_db.h"
#include "core/scheduler.h"
#include "core/session_compaction.h"
#include "core/session_focus.h"
#include "core/session_stop.h"
#include "core/session_turn_failed.h"
#include "dawn_error.h"
#include "image_store.h"
#include "llm/llm_cache_monitor.h"
#include "llm/llm_turn_blocks.h"
#include "logging.h"
#include "memory/memory_consolidate.h"
#include "memory/memory_db_aliases.h"
#include "memory/memory_db_consolidation.h"
#include "memory/memory_history_loader.h"
#include "tools/calendar_service.h"
#include "utils/string_utils.h"
#include "webui/webui_internal.h"
#include "webui/webui_memory_batches.h"
#include "webui/webui_message_frame.h"
#include "webui/webui_send.h" /* webui_sentence_audio_callback, webui_send_audio_end/_state */
#include "webui/webui_server.h"
#include "webui/webui_turn_ref.h"

/* =============================================================================
 * Scheduler Notification Broadcast
 * ============================================================================= */

/**
 * @brief Deliver queued missed notifications to a newly-authenticated connection.
 *
 * Called after cookie-based authentication completes at WebSocket open. Reads
 * up to 32 queued notifications for the user and emits them as regular
 * scheduler_notification messages with a "missed" flag. Entries remain in the
 * DB until the user explicitly dismisses them (dismiss_missed action), so
 * reloading the page or opening another tab shows the same set.
 */
void deliver_missed_notifications(ws_connection_t *conn) {
   if (!conn || !conn->session || !conn->authenticated || conn->auth_user_id <= 0)
      return;

   missed_notif_t missed[MISSED_NOTIF_DELIVERY_BATCH];
   int count = 0;
   if (missed_notif_get_for_user(conn->auth_user_id, MISSED_NOTIF_DELIVERY_BATCH, missed, &count) !=
           AUTH_DB_SUCCESS ||
       count <= 0)
      return;

   for (int i = 0; i < count; i++) {
      /* Defensively scrub stored free-text before it goes into a WebSocket text
       * frame. Rows persisted before the boundary-safe truncation fix (or any
       * future surprise) may hold invalid UTF-8; an invalid frame fails the
       * connection (RFC 6455 §5.6) and, because missed notifications replay on
       * every reconnect, would wedge the web client in an endless loop. */
      sanitize_utf8_for_json(missed[i].name);
      sanitize_utf8_for_json(missed[i].message);

      json_object *root = json_object_new_object();
      json_object_object_add(root, "type", json_object_new_string("scheduler_notification"));

      json_object *payload = json_object_new_object();
      json_object_object_add(payload, "event_id", json_object_new_int64(missed[i].event_id));
      json_object_object_add(payload, "event_type", json_object_new_string(missed[i].event_type));
      json_object_object_add(payload, "status", json_object_new_string(missed[i].status));
      json_object_object_add(payload, "name", json_object_new_string(missed[i].name));
      json_object_object_add(payload, "message", json_object_new_string(missed[i].message));
      json_object_object_add(payload, "fire_at", json_object_new_int64((int64_t)missed[i].fire_at));
      json_object_object_add(payload, "missed", json_object_new_boolean(true));
      json_object_object_add(payload, "missed_notif_id", json_object_new_int64(missed[i].id));
      if (missed[i].conversation_id > 0) {
         json_object_object_add(payload, "conversation_id",
                                json_object_new_int64(missed[i].conversation_id));
      }

      json_object_object_add(root, "payload", payload);
      const char *json_str = json_object_to_json_string_ext(root, JSON_C_TO_STRING_PLAIN);
      char *json_copy = json_str ? strdup(json_str) : NULL;
      json_object_put(root);

      if (!json_copy)
         continue;

      ws_response_t resp = { .session = conn->session,
                             .type = WS_RESP_SCHEDULER_NOTIFICATION,
                             .scheduler_json = { .json = json_copy } };
      queue_response(&resp);
   }

   /* queue_response() takes ownership of the response strings (freed by free_response) */
   // NOLINTNEXTLINE(clang-analyzer-unix.Malloc)
   OLOG_INFO("WebUI: Delivered %d missed notification(s) to user %d", count, conn->auth_user_id);
}

/**
 * @brief Broadcast scheduler notification to all authenticated WebUI connections
 *
 * Strong symbol that overrides the weak stub in scheduler.c.
 * Queues a response per connected browser client. Satellites are notified
 * separately via satellite_send_response in the scheduler fire logic.
 */
void scheduler_broadcast_notification(const sched_event_t *event, const char *text) {
   if (!event || !text)
      return;

   /* Build JSON notification */
   json_object *root = json_object_new_object();
   json_object_object_add(root, "type", json_object_new_string("scheduler_notification"));

   json_object *payload = json_object_new_object();
   json_object_object_add(payload, "event_id", json_object_new_int64(event->id));
   json_object_object_add(payload, "event_type",
                          json_object_new_string(sched_event_type_to_str(event->event_type)));
   json_object_object_add(payload, "status",
                          json_object_new_string(sched_status_to_str(event->status)));
   /* Scrub free-text (event name + message) before it enters a WS text frame:
    * a name byte-cut mid-glyph at storage, or any stray invalid byte, would fail
    * the frame (RFC 6455 §5.6) and wedge the client on every (re)broadcast. The
    * replay path already does this; the two live broadcasters must match. */
   char name_safe[SCHED_NAME_MAX];
   snprintf(name_safe, sizeof(name_safe), "%s", event->name);
   sanitize_utf8_for_json(name_safe);
   char *text_safe = strdup(text);
   if (text_safe) {
      sanitize_utf8_for_json(text_safe);
   }
   json_object_object_add(payload, "name", json_object_new_string(name_safe));
   json_object_object_add(payload, "message", json_object_new_string(text_safe ? text_safe : text));
   free(text_safe);
   json_object_object_add(payload, "fire_at", json_object_new_int64((int64_t)event->fire_at));

   /* Tell WebUI clients whether TTS audio is being routed to them (skip chime if so) */
   bool tts_routed = (event->source_client_type == SCHED_SOURCE_WEBUI);
   json_object_object_add(payload, "tts_routed", json_object_new_boolean(tts_routed));

   json_object_object_add(root, "payload", payload);
   const char *json_str = json_object_to_json_string_ext(root, JSON_C_TO_STRING_PLAIN);

   /* Queue a response for matching clients.
    * If event has a user_id > 0, only notify that user's connections.
    * If user_id == 0 (system event), broadcast to all authenticated connections. */
   int sent = 0;
   int target_user = event->user_id;
   pthread_mutex_lock(&s_conn_registry_mutex);
   for (int i = 0; i < MAX_ACTIVE_CONNECTIONS; i++) {
      ws_connection_t *conn = s_active_connections[i];
      if (!conn || !conn->session)
         continue;

      /* Skip unauthenticated non-satellite connections.
       * Note: unassigned satellites (user_id=0) receive system-wide events (target_user=0)
       * intentionally, so all devices get broadcast alerts like alarms. */
      if (!conn->authenticated && !conn->is_satellite)
         continue;

      /* Filter by user if event is user-specific */
      if (target_user > 0 && conn->auth_user_id != target_user)
         continue;

      char *json_copy = strdup(json_str);
      if (!json_copy)
         continue;

      ws_response_t resp = { .session = conn->session,
                             .type = WS_RESP_SCHEDULER_NOTIFICATION,
                             .scheduler_json = { .json = json_copy } };
      queue_response(&resp);
      /* queue_response() takes ownership of the response strings (freed by free_response) */
      // NOLINTNEXTLINE(clang-analyzer-unix.Malloc)
      sent++;
   }

   /* Queue as missed notification when no clients were available. Decision is
    * made and the DB insert runs while the conn mutex is still held so a
    * concurrent reconnect cannot slip between "nobody online" and the insert.
    * Only user-specific ringing events are queued; system events (user_id == 0)
    * and transient rebroadcasts (dismiss/timeout) are dropped. */
   bool queued_missed = false;
   if (sent == 0 && target_user > 0 && event->status == SCHED_STATUS_RINGING) {
      missed_notif_insert(target_user, event->id, sched_event_type_to_str(event->event_type),
                          sched_status_to_str(event->status), event->name, text, event->fire_at, 0);
      queued_missed = true;
   }
   pthread_mutex_unlock(&s_conn_registry_mutex);

   if (sent > 0) {
      OLOG_INFO("Scheduler: Broadcast notification to %d client(s): %s", sent, text);
   } else if (queued_missed) {
      OLOG_INFO("Scheduler: No clients for user %d, queued missed: %s", target_user, text);
   } else {
      OLOG_INFO("Scheduler: no recipients for '%s' (target_user=%d, status=%s) — dropped", text,
                target_user, sched_status_to_str(event->status));
   }

   json_object_put(root);
}

void scheduler_broadcast_briefing_notification(const sched_event_t *event,
                                               const char *text,
                                               int64_t conversation_id) {
   if (!event || !text)
      return;

   json_object *root = json_object_new_object();
   json_object_object_add(root, "type", json_object_new_string("scheduler_notification"));

   json_object *payload = json_object_new_object();
   json_object_object_add(payload, "event_id", json_object_new_int64(event->id));
   json_object_object_add(payload, "event_type",
                          json_object_new_string(sched_event_type_to_str(event->event_type)));
   json_object_object_add(payload, "status",
                          json_object_new_string(sched_status_to_str(event->status)));
   char name_safe[SCHED_NAME_MAX];
   snprintf(name_safe, sizeof(name_safe), "%s", event->name);
   sanitize_utf8_for_json(name_safe);
   json_object_object_add(payload, "name", json_object_new_string(name_safe));

   /* Truncate preview to ~80 chars, backing up to a UTF-8 character boundary.
    * A blind byte-cut can split a multibyte sequence, leaving an invalid-UTF-8
    * string that fails the WebSocket text frame (RFC 6455 §5.6) when broadcast
    * or replayed — the whole web client then loops on reconnect.  Scrub any
    * interior invalid bytes too (the boundary cap only fixes the tail). */
   char preview[84];
   size_t text_len = strlen(text);
   size_t copy_len = focus_utf8_safe_cap(text, 80);
   memcpy(preview, text, copy_len);
   if (copy_len < text_len) {
      memcpy(preview + copy_len, "...", 4);
   } else {
      preview[copy_len] = '\0';
   }
   sanitize_utf8_for_json(preview);
   json_object_object_add(payload, "message", json_object_new_string(preview));
   json_object_object_add(payload, "fire_at", json_object_new_int64((int64_t)event->fire_at));

   if (conversation_id > 0) {
      json_object_object_add(payload, "conversation_id", json_object_new_int64(conversation_id));
   }

   json_object_object_add(root, "payload", payload);
   const char *json_str = json_object_to_json_string_ext(root, JSON_C_TO_STRING_PLAIN);

   int sent = 0;
   int target_user = event->user_id;
   pthread_mutex_lock(&s_conn_registry_mutex);
   for (int i = 0; i < MAX_ACTIVE_CONNECTIONS; i++) {
      ws_connection_t *conn = s_active_connections[i];
      if (!conn || !conn->session)
         continue;
      if (!conn->authenticated && !conn->is_satellite)
         continue;
      if (target_user > 0 && conn->auth_user_id != target_user)
         continue;

      char *json_copy = strdup(json_str);
      if (!json_copy)
         continue;

      ws_response_t resp = { .session = conn->session,
                             .type = WS_RESP_SCHEDULER_NOTIFICATION,
                             .scheduler_json = { .json = json_copy } };
      queue_response(&resp);
      /* queue_response() takes ownership of the response strings (freed by free_response) */
      // NOLINTNEXTLINE(clang-analyzer-unix.Malloc)
      sent++;
   }

   bool queued_missed = false;
   if (sent == 0 && target_user > 0 && event->status == SCHED_STATUS_RINGING) {
      missed_notif_insert(target_user, event->id, sched_event_type_to_str(event->event_type),
                          sched_status_to_str(event->status), event->name, preview, event->fire_at,
                          conversation_id);
      queued_missed = true;
   }
   pthread_mutex_unlock(&s_conn_registry_mutex);

   if (sent > 0) {
      OLOG_INFO("Scheduler: Broadcast briefing notification to %d client(s)", sent);
   } else if (queued_missed) {
      OLOG_INFO("Scheduler: No clients for user %d, queued missed briefing", target_user);
   } else {
      OLOG_INFO("Scheduler: no recipients for briefing (target_user=%d, status=%s) — dropped",
                target_user, sched_status_to_str(event->status));
   }

   json_object_put(root);
}

/* satellite_send_response: weak/strong sibling to scheduler_*; no public
 * header (kept file-extern by codebase convention for weak-override
 * symbols). scheduler_send_tts_to_session lives in core/scheduler.h. */
extern void satellite_send_response(session_t *session, const char *text);

int scheduler_route_tts_to_user(int user_id,
                                const char *text,
                                const char *skip_uuid,
                                int skip_user_id) {
   if (!text || !text[0])
      return 0;

   int delivered = 0;
   session_t *best_webui = NULL;
   time_t best_activity = 0;

   pthread_mutex_lock(&s_conn_registry_mutex);
   for (int i = 0; i < MAX_ACTIVE_CONNECTIONS; i++) {
      ws_connection_t *conn = s_active_connections[i];
      if (!conn || !conn->session)
         continue;
      if (!conn->authenticated && !conn->is_satellite)
         continue;
      if (user_id > 0 && conn->auth_user_id != user_id)
         continue;
      /* Skip originating user's sessions (for announce_all dedup) */
      if (skip_user_id > 0 && conn->auth_user_id == skip_user_id)
         continue;

      session_t *s = conn->session;
      if (s->disconnected)
         continue;

      if (conn->is_satellite) {
         /* Satellite: send TTS text for local synthesis (Tier 1 only) */
         if (s->type == SESSION_TYPE_DAP2 && s->tier == DAP2_TIER_1) {
            if (skip_uuid && skip_uuid[0] && strcmp(s->identity.uuid, skip_uuid) == 0)
               continue;
            satellite_send_response(s, text);
            delivered++;
            OLOG_INFO("scheduler: TTS routed to satellite %s for user %d", s->identity.uuid,
                      user_id);
         }
      } else {
         /* WebUI: pick the most recently active session to avoid multi-tab echo */
         if (!best_webui || s->last_activity > best_activity) {
            best_webui = s;
            best_activity = s->last_activity;
         }
      }
   }

   /* Retain best WebUI session before releasing mutex (prevents use-after-free
    * if the session disconnects between mutex release and TTS synthesis) */
   if (best_webui)
      session_retain(best_webui);

   pthread_mutex_unlock(&s_conn_registry_mutex);

   /* Send TTS to the best WebUI session (outside the mutex — TTS synthesis blocks) */
   if (best_webui) {
      scheduler_send_tts_to_session(best_webui, text);
      delivered++;
      OLOG_INFO("scheduler: TTS routed to WebUI session %u for user %d", best_webui->session_id,
                user_id);
      session_release(best_webui);
   }

   return delivered;
}

/* =============================================================================
 * Shared per-user JSON fan-out
 *
 * The many "build a {type,payload} object and push it to a user's browser
 * sessions" broadcasters share one loop body.  This helper owns it: it takes
 * ownership of @root, serializes it into a stable string, drops @root BEFORE the
 * registry walk (so the object tree isn't held alive across it), then fans out
 * strdup copies to matching connections.  user_id > 0 delivers to that user's
 * authenticated sessions; user_id <= 0 fans out to every authenticated session.
 * Returns the number of sessions queued.  Thread-safe (registry mutex + response
 * queue).  NOT for the scheduler notification / silent-observation /
 * context-injection paths — those carry per-function variation (missed-queue,
 * satellite filter, WebUI-session gate) that doesn't belong here.
 *
 * @p browsers_only skips satellite connections.  It exists because the return
 * value is now a DECISION for some callers, not just a log line: the job monitor
 * records a completion as delivered when this returns > 0, and a satellite
 * cannot render a browser toast — so counting one would fire the row and show
 * the user nothing.  Callers that only log the count pass false and keep the
 * historical fan-out.
 *
 * LOCKING CONTRACT: acquires the non-recursive s_conn_registry_mutex, so it MUST
 * NOT be called with that mutex already held — doing so self-deadlocks the whole
 * daemon (this was a live bug via the always-on sweep, fixed by snapshot-then-
 * unlock). All conv_db_* callers reach this only after AUTH_DB_UNLOCK and hold no
 * registry lock.
 * ============================================================================= */
/* Like broadcast_json_to_user_ex, with @p origin's connection given @p origin_json
 * instead (a copy naming its turn); takes ownership of @p root, not of the strings. */
static int broadcast_json_to_user_origin(int user_id,
                                         json_object *root,
                                         bool browsers_only,
                                         const session_t *origin,
                                         const char *origin_json) {
   if (!root)
      return 0;
   const char *json_str = json_object_to_json_string_ext(root, JSON_C_TO_STRING_PLAIN);
   char *json_cached = json_str ? strdup(json_str) : NULL;
   json_object_put(root);
   if (!json_cached)
      return 0;

   int sent = 0;
   pthread_mutex_lock(&s_conn_registry_mutex);
   for (int i = 0; i < MAX_ACTIVE_CONNECTIONS; i++) {
      ws_connection_t *conn = s_active_connections[i];
      if (!conn || !conn->session || !conn->authenticated)
         continue;
      if (user_id > 0 && conn->auth_user_id != user_id)
         continue;
      if (browsers_only && conn->is_satellite)
         continue;
      const bool is_origin = origin_json && conn->session == origin;
      char *json_copy = strdup(is_origin ? origin_json : json_cached);
      if (!json_copy)
         continue;
      ws_response_t resp = { .session = conn->session,
                             .type = WS_RESP_JSON,
                             .generic_json = { .json = json_copy } };
      queue_response(&resp);
      sent++;
   }
   pthread_mutex_unlock(&s_conn_registry_mutex);
   free(json_cached);
   return sent;
}

static int broadcast_json_to_user_ex(int user_id, json_object *root, bool browsers_only) {
   return broadcast_json_to_user_origin(user_id, root, browsers_only, NULL, NULL);
}

/* Public export of the user-scoped fan-out so other webui modules (HA control
 * reconcile, etc.) can push a frame to one user's sessions without hand-rolling
 * the connection walk.  Thin pass-through — ownership semantics are identical
 * (takes ownership of root). */
int webui_broadcast_json_to_user(int user_id, json_object *root, bool browsers_only) {
   /* Fail closed at the public boundary: the internal helper treats user_id <= 0
    * as "all authenticated users" (a capability the in-file all-users caller
    * relies on), but an external caller with an unresolved/0 id must NOT
    * accidentally fan a user-scoped frame to everyone.  Still consume `root` so
    * ownership transfer is unconditional. */
   if (user_id <= 0) {
      if (root)
         json_object_put(root);
      return 0;
   }
   return broadcast_json_to_user_ex(user_id, root, browsers_only);
}

/* Build a {type:"watch_readings", payload:{readings:[...]}} frame from a user's
 * reading snapshot.  Only the moving numbers — the rule structure travels via
 * watch_list.  Mirrors watch_to_json's has_current/current + isfinite guard so a
 * live gauge and the initial list agree on when a value is absent. */
static json_object *build_watch_readings_frame(const sage_reading_t *readings, int n) {
   json_object *root = json_object_new_object();
   json_object_object_add(root, "type", json_object_new_string("watch_readings"));
   json_object *payload = json_object_new_object();
   json_object *arr = json_object_new_array();
   for (int i = 0; i < n; i++) {
      json_object *o = json_object_new_object();
      json_object_object_add(o, "id", json_object_new_int64(readings[i].id));
      json_object_object_add(o, "has_current", json_object_new_boolean(readings[i].has_current));
      if (readings[i].has_current && isfinite(readings[i].value)) {
         json_object_object_add(o, "current", json_object_new_double(readings[i].value));
      }
      json_object_object_add(o, "breaching", json_object_new_boolean(readings[i].breaching));
      json_object_array_add(arr, o);
   }
   json_object_object_add(payload, "readings", arr);
   json_object_object_add(root, "payload", payload);
   return root;
}

/* A connection the watch_readings stream goes to (s_conn_registry_mutex held). */
static bool watch_readings_subscriber_locked(ws_connection_t *conn) {
   return conn && conn->authenticated && !conn->is_satellite && conn_get_session(conn) &&
          conn->watch_readings_subscribed;
}

void webui_watch_readings_tick(void) {
   /* Master switch off => the panel already shows "attention is off" and no watch
    * can fire; skip the stream entirely (also the cheapest early-out). */
   if (!attention_is_enabled()) {
      return;
   }

   /* A ws_connection_t is lws per-session data, freed on the lws thread once its
    * socket closes, and that teardown unregisters it under s_conn_registry_mutex.
    * So a connection is touched only while the lock is held.  Under it, collect the
    * distinct subscribed users (plain ints); sample each user's readings with the
    * lock released (attention_readings_snapshot takes the attention and service
    * locks, which must not nest under the registry lock); then re-take the lock to
    * send that user's frame to whichever of their subscribed connections are still
    * registered.  send_json_response only queues, so it is legal under the lock.
    * When the panel is closed everywhere this is one registry scan and no sample. */
   int users[MAX_ACTIVE_CONNECTIONS];
   int nusers = 0;
   pthread_mutex_lock(&s_conn_registry_mutex);
   for (int i = 0; i < MAX_ACTIVE_CONNECTIONS; i++) {
      ws_connection_t *conn = s_active_connections[i];
      if (!watch_readings_subscriber_locked(conn)) {
         continue;
      }
      int k = 0;
      while (k < nusers && users[k] != conn->auth_user_id) {
         k++;
      }
      if (k == nusers) {
         users[nusers++] = conn->auth_user_id;
      }
   }
   pthread_mutex_unlock(&s_conn_registry_mutex);

   for (int u = 0; u < nusers; u++) {
      sage_reading_t readings[SAGE_MAX_WATCHES_PER_USER];
      int n = 0;
      if (attention_readings_snapshot(users[u], readings, SAGE_MAX_WATCHES_PER_USER, &n) !=
              SUCCESS ||
          n == 0) {
         continue;
      }
      json_object *root = build_watch_readings_frame(readings, n);
      pthread_mutex_lock(&s_conn_registry_mutex);
      for (int i = 0; i < MAX_ACTIVE_CONNECTIONS; i++) {
         ws_connection_t *conn = s_active_connections[i];
         if (watch_readings_subscriber_locked(conn) && conn->auth_user_id == users[u]) {
            send_json_response(conn, root);
         }
      }
      pthread_mutex_unlock(&s_conn_registry_mutex);
      json_object_put(root);
   }
}

/* Collect admin user_ids via auth_db_list_users (callback ctx). */
#define BROADCAST_MAX_ADMIN_IDS 64
typedef struct {
   int ids[BROADCAST_MAX_ADMIN_IDS];
   int count;
} admin_id_set_t;

static int collect_admin_id_cb(const auth_user_summary_t *user, void *ctx) {
   admin_id_set_t *set = (admin_id_set_t *)ctx;
   if (user && user->is_admin && set->count < BROADCAST_MAX_ADMIN_IDS) {
      set->ids[set->count++] = user->id;
   }
   return 0; /* continue enumeration */
}

/* Broadcast a frame to every admin user's browser sessions. Resolves the admin
 * user_id set via auth_db FIRST (a leaf lock — done with NO registry lock held,
 * so we never nest conn_registry -> auth_db or do DB I/O under the registry
 * lock), then does one registry walk. Used for HA realtime deltas: HA device
 * state is admin-only, so filtering to admins is required, not optional. Takes
 * ownership of root. */
/* The admin-id set changes rarely (user CRUD) but broadcast_json_to_admins can
 * fire as often as every coalesce window (~200 ms) under sustained HA activity.
 * Cache it behind a short TTL so we don't hit the global auth_db lock — shared
 * with sessions/conversations/memory — from the realtime event hot path. */
#define ADMIN_CACHE_TTL_SEC 30
static admin_id_set_t s_admin_cache = { .count = 0 };
static time_t s_admin_cache_at = 0;
static pthread_mutex_t s_admin_cache_mutex = PTHREAD_MUTEX_INITIALIZER;

int broadcast_json_to_admins(json_object *root, bool browsers_only) {
   if (!root)
      return 0;

   admin_id_set_t admins;
   time_t now = time(NULL);
   pthread_mutex_lock(&s_admin_cache_mutex);
   if (s_admin_cache_at == 0 || now - s_admin_cache_at > ADMIN_CACHE_TTL_SEC) {
      s_admin_cache.count = 0;
      auth_db_list_users(collect_admin_id_cb, &s_admin_cache);
      s_admin_cache_at = now;
   }
   admins = s_admin_cache; /* copy out under the lock */
   pthread_mutex_unlock(&s_admin_cache_mutex);

   const char *json_str = json_object_to_json_string_ext(root, JSON_C_TO_STRING_PLAIN);
   char *json_cached = json_str ? strdup(json_str) : NULL;
   json_object_put(root); /* drop the tree before the walk */
   if (!json_cached || admins.count == 0) {
      free(json_cached);
      return 0;
   }

   int sent = 0;
   pthread_mutex_lock(&s_conn_registry_mutex);
   for (int i = 0; i < MAX_ACTIVE_CONNECTIONS; i++) {
      ws_connection_t *conn = s_active_connections[i];
      if (!conn || !conn->session || !conn->authenticated)
         continue;
      if (browsers_only && conn->is_satellite)
         continue;
      bool is_admin_conn = false;
      for (int a = 0; a < admins.count; a++) {
         if (conn->auth_user_id == admins.ids[a]) {
            is_admin_conn = true;
            break;
         }
      }
      if (!is_admin_conn)
         continue;

      char *json_copy = strdup(json_cached);
      if (!json_copy)
         continue;

      ws_response_t resp = { .session = conn->session,
                             .type = WS_RESP_JSON,
                             .generic_json = { .json = json_copy } };
      queue_response(&resp);
      /* queue_response() takes ownership of the response strings (freed by free_response) */
      // NOLINTNEXTLINE(clang-analyzer-unix.Malloc)
      sent++;
   }
   pthread_mutex_unlock(&s_conn_registry_mutex);

   free(json_cached);
   return sent;
}

/* =============================================================================
 * Conversation Title Broadcast (called from memory extraction thread)
 * ============================================================================= */

void webui_broadcast_conversation_renamed(int user_id, int64_t conv_id, const char *title) {
   if (user_id <= 0 || !title)
      return;

   json_object *root = json_object_new_object();
   json_object_object_add(root, "type", json_object_new_string("conversation_renamed"));

   json_object *payload = json_object_new_object();
   json_object_object_add(payload, "conversation_id", json_object_new_int64(conv_id));
   json_object_object_add(payload, "title", json_object_new_string(title));
   json_object_object_add(root, "payload", payload);

   int sent = broadcast_json_to_user_ex(user_id, root, false);
   if (sent > 0) {
      OLOG_INFO("WebUI: Broadcast conversation rename (conv=%lld) to %d client(s)",
                (long long)conv_id, sent);
   }
}

/* Strong override of the conv_event (Layer 2) weak seam: push one durable
 * observe-side step to the owner's attached clients (background-jobs Phase 2).
 *
 * Carries the DB-assigned `seq` so a client that receives this live while its
 * attach replay is still in flight can dedup against the replayed batch — the
 * one ordering hazard in the attach contract (§6).
 *
 * Fans out to ALL of the user's connections rather than the one viewing the
 * conversation: a jobs panel watches conversations the user is NOT currently
 * looking at, which is the entire point of a background job.  The client routes
 * by conversation_id, exactly as it already does for conversation-scoped
 * streaming frames. */
/* Defined below; used by the two broadcasters above its definition. */
static bool any_session_matches(int user_id, int64_t conv_id_or_zero);

void webui_broadcast_conversation_event(int user_id,
                                        int64_t conv_id,
                                        int64_t seq,
                                        const char *kind,
                                        const char *payload) {
   if (user_id <= 0 || conv_id <= 0 || kind == NULL) {
      return;
   }
   /* Every job turn is observable, so an unwatched "spawn and walk away" job
    * still emits status/tool_call/tool_result/complete here.  broadcast_json_to_
    * user_ex serializes + strdups the (up-to-16 KB) payload BEFORE it walks for
    * recipients, so with no session of this user connected that is pure waste
    * (tens of KB per event, ~1 MB over a research job).  Pre-flight it — user-
    * scoped (conv 0) to match the user-scoped broadcast, not conv-scoped. */
   if (!any_session_matches(user_id, 0)) {
      return;
   }

   json_object *root = json_object_new_object();
   json_object_object_add(root, "type", json_object_new_string("conversation_event"));

   json_object *p = json_object_new_object();
   json_object_object_add(p, "conversation_id", json_object_new_int64(conv_id));
   json_object_object_add(p, "seq", json_object_new_int64(seq));
   json_object_object_add(p, "kind", json_object_new_string(kind));
   /* payload is pre-redacted + pre-capped JSON (event_payload.c).  Forwarded as
    * an opaque STRING, not re-parsed: the renderer treats it as untrusted text
    * (§8.7), so parsing it here would only invite a consumer to trust it. */
   if (payload) {
      json_object_object_add(p, "payload", json_object_new_string(payload));
   }
   json_object_object_add(root, "payload", p);

   /* NO json_object_put(root) here: broadcast_json_to_user TAKES OWNERSHIP and
    * drops the tree itself before the registry walk (see its contract above).
    * Every sibling broadcaster in this file relies on that; adding a second put
    * is a double free. */
   broadcast_json_to_user_ex(user_id, root, false);
}

/* Strong override of the conv_event (Layer 2) weak seam: deliver a persisted
 * assistant message WITH its body, so a client that only consumes the event
 * stream still receives the answer (§6.3, U-Crit).
 *
 * The existing conversation_messages_appended broadcast below is signal-only and
 * cannot serve this: it says "go refetch", which a line-printer or TUI has no
 * way to do. */
void webui_broadcast_message_appended(int user_id,
                                      int64_t conv_id,
                                      int64_t msg_id,
                                      const char *role,
                                      const char *text,
                                      const char *reasoning,
                                      unsigned stream_id) {
   webui_broadcast_message_appended_origin(user_id, conv_id, msg_id, role, text, reasoning,
                                           stream_id, NULL, NULL, NULL, false);
}

void webui_broadcast_message_appended_origin(int user_id,
                                             int64_t conv_id,
                                             int64_t msg_id,
                                             const char *role,
                                             const char *text,
                                             const char *reasoning,
                                             unsigned stream_id,
                                             const session_t *origin,
                                             const char *client_ref,
                                             const char *email_ref,
                                             bool stopped) {
   if (user_id <= 0 || conv_id <= 0 || text == NULL) {
      return;
   }
   /* Same waste as the event broadcaster above: an unwatched job's answer body
    * would be serialized + strdup'd for nobody.  User-scoped pre-flight. */
   if (!any_session_matches(user_id, 0)) {
      return;
   }

   json_object *root = webui_message_appended_frame(conv_id, msg_id, role, text, reasoning,
                                                    stream_id, origin, email_ref, stopped);
   /* Read once here, for every tab, before the fan-out takes the registry lock. */
   webui_message_appended_add_refs(root, user_id);

   /* browsers_only (SERVER_AUTHORITATIVE §8): message_appended is a transcript frame
    * a satellite renders nothing for — keep it strictly WEBUI, matching the
    * frame-delivery capability matrix.  broadcast_json_to_user TAKES OWNERSHIP.
    * The sender's own connection gets a copy naming its turn (client_ref): if
    * its transcript echo is dropped, this copy still tells it which turn was
    * saved.  Other connections, whose refs are their own, get the plain frame. */
   char *origin_json = webui_message_appended_origin_json(root, origin, client_ref);
   broadcast_json_to_user_origin(user_id, root, /*browsers_only=*/true, origin, origin_json);
   free(origin_json);
}

/* Strong override of the Layer-2 weak seam (conv_event.h): the ONE server-authoritative
 * "persist a final assistant answer" path (SERVER_AUTHORITATIVE_PERSISTENCE §6c, Phase 2).
 * See the header for the contract.  Callers own arming/retry/mark-fired; this owns the
 * splice + row + retention + id-stamp + fan-out.  Adopted by the three foreground persist
 * paths (text, voice, backgrounded/client-gone); reinvoke folds in as its own commit. */
int webui_persist_final_answer(session_t *session,
                               int64_t conv_id,
                               int64_t user_id,
                               const char *body,
                               int64_t *out_msg_id) {
   if (out_msg_id != NULL) {
      *out_msg_id = 0;
   }
   if (session == NULL || conv_id <= 0 || user_id <= 0 || body == NULL || body[0] == '\0') {
      return 1; /* nothing to persist */
   }

   /* Take the final-answer reasoning stash.  No lock: single-writer-in-dispatch, read
    * post-dispatch on the same worker (turn-queue serialized) — same discipline as
    * stream_conversation_id.  (Deliberately different from the visual take just below,
    * which IS under tools_mutex because the render_visual tool callback writes it from a
    * tool-worker thread — do NOT "consistency-fix" the two to match.) */
   char *reasoning = session->final_answer.reasoning_json;
   session->final_answer.reasoning_json = NULL;
   /* The reply's own blocks, saved with its row so a reload replays the turn as
    * the model produced it (same single-writer discipline as the reasoning). */
   struct json_object *reply_blocks = session_take_reply_blocks(session);
   char *stored_blocks = llm_turn_blocks_answer_stored(reply_blocks);
   json_object_put(reply_blocks);
   /* A reply the user stopped is saved, and sent, as one. */
   const bool stopped = session_turn_reply_stopped(session);

   /* Take the accumulated visual under tools_mutex, then RELEASE before the body build /
    * DB write / fan-out — never hold a leaf lock across the persist (lock-ordering). */
   pthread_mutex_lock(&session->tools_mutex);
   char *visual = session->pending_visual;
   session->pending_visual = NULL;
   pthread_mutex_unlock(&session->tools_mutex);

   /* Splice the visual at the END of the body (mid-body interleave is unrecoverable
    * server-side — §6c-G2 accepted tradeoff; the '\n' wrapping matches the browser's
    * visuals.join('\n') so replay's extractVisuals() sees a well-formed tag). */
   const char *persist_body = body;
   char *combined = NULL;
   if (visual != NULL && visual[0] != '\0') {
      combined = memory_history_join_visual(body, visual);
      if (combined != NULL) {
         persist_body = combined;
      }
      /* malloc failure: persist the bare body rather than lose the row. */
   }

   /* Bounded retry around the DB write ONLY (SERVER_AUTHORITATIVE §5/§9): reuses the same
    * spliced body + reasoning every attempt, so a transient failure doesn't lose fidelity.
    * The error FRAME stays in the foreground caller (reinvoke wants silent leave-unfired,
    * not a user error). */
   int64_t msg_id = 0;
   int rc = 1;
   for (int attempt = 0; attempt < 3; attempt++) {
      const conv_message_row_t row = { .role = "assistant",
                                       .content = persist_body,
                                       .reasoning = reasoning,
                                       .llm_blocks = stored_blocks,
                                       .stopped = stopped };
      rc = conv_db_add_row(conv_id, (int)user_id, &row, &msg_id);
      if (rc == AUTH_DB_SUCCESS) {
         break;
      }
      OLOG_WARNING("webui_persist_final_answer: DB write attempt %d failed for conv %lld",
                   attempt + 1, (long long)conv_id);
   }
   if (rc == AUTH_DB_SUCCESS) {
      if (out_msg_id != NULL) {
         *out_msg_id = msg_id;
      }
      /* Stamp the in-memory history entry id (parity with the retired handle_save_message). */
      session_stamp_last_message_id(session, "assistant", msg_id);

      /* Promote the REPLY BODY's image markers to PERMANENT retention.  The retired
       * client-save did this; the foreground workers' existing promotion covers only the
       * user upload, not the reply — so a render_visual/generated-image reply's images
       * would otherwise LRU-evict later (invisible to a reload-now fidelity test). */
      char reply_ids[WEBUI_MAX_VISION_IMAGES_CAP][IMAGE_ID_LEN];
      int reply_id_count = 0;
      if (image_marker_collect_ids(persist_body, reply_ids, WEBUI_MAX_VISION_IMAGES_CAP,
                                   &reply_id_count) == SUCCESS) {
         for (int i = 0; i < reply_id_count; i++) {
            image_store_update_retention(reply_ids[i], (int)user_id, IMAGE_RETAIN_PERMANENT);
         }
      }

      /* One fan-out, stamped with this turn's stream_id and session so the browser that
       * streamed it adopts (browsers_only).  A job session belongs to no browser: its stream
       * is fanned to every viewer of the job, so its row names no session. */
      webui_broadcast_message_appended_origin((int)user_id, conv_id, msg_id, "assistant",
                                              persist_body, reasoning,
                                              atomic_load(&session->current_stream_id),
                                              webui_message_origin(session), NULL, NULL, stopped);
   }

   free(combined);
   free(visual);
   free(stored_blocks);
   free(reasoning);
   return rc;
}

void webui_turn_failed_save(session_t *session,
                            int user_id,
                            int64_t conv_id,
                            int64_t msg_id,
                            const char *reason,
                            const char *reasoning) {
   if (!reason || user_id <= 0 || conv_id <= 0 || msg_id <= 0) {
      return;
   }
   if (conv_db_mark_failed(msg_id, user_id, reason, reasoning) != AUTH_DB_SUCCESS) {
      OLOG_WARNING("WebUI: could not mark question %lld of conv %lld as unanswered",
                   (long long)msg_id, (long long)conv_id);
      return;
   }
   json_object *root = json_object_new_object();
   json_object *p = json_object_new_object();
   json_object_object_add(root, "type", json_object_new_string("turn_failed"));
   json_object_object_add(p, "conversation_id", json_object_new_int64(conv_id));
   json_object_object_add(p, "message_id", json_object_new_int64(msg_id));
   json_object_object_add(p, "reason", json_object_new_string(reason));
   json_object_object_add(root, "payload", p);
   /* As message_appended: the sender's copy names its turn, which a question
    * whose echo was lost is found by; other connections get the plain frame. */
   char *origin_json = webui_message_appended_origin_json(root, session, webui_turn_ref_get());
   broadcast_json_to_user_origin(user_id, root, /*browsers_only=*/true, session, origin_json);
   free(origin_json);
}

void webui_turn_failed_mark(session_t *session, int user_id, int64_t conv_id) {
   if (!session) {
      return;
   }
   const char *reason = session_turn_failure_reason(session->turn_failure);
   /* The thinking of a wordless ending, the tool loop's stash (single writer in
    * dispatch, read after it on this thread, as webui_persist_final_answer does). */
   const char *reasoning = session->turn_failure == SESSION_TURN_FAILURE_NO_REPLY
                               ? session->final_answer.reasoning_json
                               : NULL;
   const int64_t row = session_turn_mark_failed(session);
   webui_turn_failed_save(session, user_id, conv_id, row, reason, reasoning);
}

void webui_broadcast_conversation_messages_appended(int user_id, int64_t conv_id) {
   if (user_id <= 0 || conv_id <= 0)
      return;

   json_object *root = json_object_new_object();
   json_object_object_add(root, "type", json_object_new_string("conversation_messages_appended"));

   json_object *payload = json_object_new_object();
   json_object_object_add(payload, "conversation_id", json_object_new_int64(conv_id));
   json_object_object_add(root, "payload", payload);

   int sent = broadcast_json_to_user_ex(user_id, root, false);
   if (sent > 0) {
      OLOG_INFO("WebUI: Broadcast conversation_messages_appended (conv=%lld) to %d client(s)",
                (long long)conv_id, sent);
   }
}

/* =============================================================================
 * Generalized connection walk (SERVER_AUTHORITATIVE_PERSISTENCE §Phase-4 reuse seam)
 *
 * The registry walks scattered across this file share one loop body: lock
 * s_conn_registry_mutex, iterate s_active_connections, filter by auth + user +
 * (optionally) an excluded origin session, then act.  This helper owns exactly
 * those THREE baked-in filters and delegates everything else — wsi liveness,
 * session type, active conversation, satellite gating — to the visitor, because
 * the call sites genuinely diverge on those secondary predicates.  A future
 * migrator must NOT add a wsi/type check here: broadcast_json_to_user_ex
 * (deliberately un-migrated — different shape: serialize-once → strdup + queue
 * under the lock) checks neither, and baking one in would silently change its
 * reach.
 *
 * The visitor runs UNDER s_conn_registry_mutex; it may queue_response (the
 * registry → response-queue nesting is the established order) but MUST NOT
 * re-acquire the registry mutex or block on TTS synthesis.  Return false from
 * the visitor to stop the walk early (existence checks); true to continue.
 * conn_visitor_fn + this prototype are declared in webui_internal.h so the
 * §Phase-4 multi-target TTS fan (webui_audio.c) can share the one walk.
 * ============================================================================= */
void for_each_user_conn(int user_id,
                        uint32_t exclude_session_id,
                        conn_visitor_fn visit,
                        void *ctx) {
   pthread_mutex_lock(&s_conn_registry_mutex);
   for (int i = 0; i < MAX_ACTIVE_CONNECTIONS; i++) {
      ws_connection_t *conn = s_active_connections[i];
      if (!conn || !conn->session || !conn->authenticated)
         continue;
      if (user_id > 0 && conn->auth_user_id != user_id)
         continue;
      if (exclude_session_id != 0 && conn->session->session_id == exclude_session_id)
         continue;
      if (!visit(conn, ctx))
         break;
   }
   pthread_mutex_unlock(&s_conn_registry_mutex);
}

/* Existence-check visitor for any_session_matches:
 * an authenticated WEBUI session, optionally on a specific active conversation. */
typedef struct {
   int64_t conv_id; /* > 0 = require this active conv; 0 = any */
   bool found;
} webui_match_ctx_t;

static bool visit_webui_match(ws_connection_t *conn, void *vctx) {
   webui_match_ctx_t *ctx = (webui_match_ctx_t *)vctx;
   if (!conn->wsi || conn->session->type != SESSION_TYPE_WEBUI)
      return true; /* keep looking */
   if (ctx->conv_id > 0 && webui_get_active_conversation_id(conn->session) != ctx->conv_id)
      return true;
   ctx->found = true;
   return false; /* stop */
}

/* =============================================================================
 * Pre-flight registry scan (Phase 1j optimization)
 *
 * Several broadcasters today build a JSON payload, then iterate the
 * connection registry under the registry mutex, then drop the payload
 * when no recipients matched.  When the matching pool is empty (common
 * for per-user / per-conversation broadcasts on a quiet daemon), the
 * payload-build cost is wasted.
 *
 * `any_session_matches` does a cheap pre-flight scan under the registry
 * mutex and lets the broadcaster bail before doing any JSON work.
 *
 * Semantics — must match the broadcaster's iteration filter exactly so
 * the optimization is pure efficiency (no behavior change):
 *
 *   user_id == 0 → broadcast-to-all WebUI authenticated sessions
 *                  (silent_observation's system-scoped observation form)
 *   user_id  > 0 → only that user's authenticated WebUI sessions
 *
 *   conv_id_or_zero == 0 → don't filter by conversation (silent_observation
 *                          + future per-user broadcasts)
 *   conv_id_or_zero  > 0 → only sessions whose currently-active conv id
 *                          matches (context_injection per-turn delivery)
 *
 * SESSION_TYPE_WEBUI gate is hardcoded on purpose:
 *   - context_injection's broadcaster body already enforces it
 *   - silent_observation is a WebUI-rail-icon UI primitive (Phase 0
 *     design): satellites don't render the peek popup, and tightening
 *     the broadcaster body to match here removes the latent
 *     accidental-delivery to authenticated Tier-1 satellites
 *
 * NOT used for scheduler_broadcast_notification or
 * scheduler_broadcast_briefing_notification — those insert a
 * missed_notif DB row inside the registry mutex when sent == 0, so a
 * pre-flight skip would silently drop missed-alarm rows.
 *
 * TOCTOU note: between pre-flight and the broadcaster's own iteration,
 * a session could disconnect.  Behavior is identical to today
 * (broadcaster iterates, finds nothing, returns) — pure efficiency,
 * no correctness regression.
 * ============================================================================= */
static bool any_session_matches(int user_id, int64_t conv_id_or_zero) {
   /* user_id == 0 → broadcast-to-all; user_id > 0 → per-user (both handled by
    * for_each_user_conn's baked-in user filter).  WEBUI-type + conv gating live in
    * the visitor. */
   webui_match_ctx_t ctx = { .conv_id = conv_id_or_zero, .found = false };
   for_each_user_conn(user_id, 0, visit_webui_match, &ctx);
   OLOG_DEBUG("any_session_matches: user=%d conv=%lld → %d", user_id, (long long)conv_id_or_zero,
              ctx.found ? 1 : 0);
   return ctx.found;
}

/* Cost-gate pre-flight for the ephemeral tool-step fan (SERVER_AUTHORITATIVE_PERSISTENCE
 * §Phase-3, extended §living-tool-pills): is there ANY recipient?  A recipient is either a
 * non-origin authenticated WEBUI browser (bystander — always a recipient), OR the origin's OWN
 * connection when it advertised `tool_step_origin` (a uniform-pill client that renders its own
 * steps from the frame, e.g. Aurora — often the lone dashboard, so this is the primary case).
 * If none, the fan is pure waste and the caller skips serialization entirely.
 *
 * One walk over the whole user set (exclude_session_id=0) so the origin conn is visited and its
 * flag consulted.  Deliberately user-scoped, NOT conv-scoped: conv-scoping would deref
 * client_data via webui_get_active_conversation_id (the tracked TOCTOU / voice-auto-bind race,
 * TODO (d)), and the client already drops frames for a non-active conversation.  session_id
 * (monotonic), not the pointer, identifies the origin — matches job_manager_claim_reaped. */
typedef struct {
   uint32_t origin_session_id;
   bool found;
} tool_step_recipient_ctx_t;

static bool visit_tool_step_recipient(ws_connection_t *conn, void *vctx) {
   tool_step_recipient_ctx_t *ctx = (tool_step_recipient_ctx_t *)vctx;
   if (!conn->wsi || conn->session->type != SESSION_TYPE_WEBUI)
      return true;
   bool is_origin = (conn->session->session_id == ctx->origin_session_id);
   if (!is_origin || atomic_load(&conn->tool_step_origin)) {
      ctx->found = true;
      return false; /* a bystander always counts; the origin only if it opted in — stop */
   }
   return true;
}

static bool webui_tool_step_has_recipient(int user_id, uint32_t origin_session_id) {
   if (user_id <= 0)
      return false;
   tool_step_recipient_ctx_t ctx = { .origin_session_id = origin_session_id, .found = false };
   for_each_user_conn(user_id, 0, visit_tool_step_recipient, &ctx);
   return ctx.found;
}

/* Strong override of the conv_event (Layer 2) weak seam: fan ONE ephemeral tool step to the
 * user's OTHER browsers viewing this conversation (SERVER_AUTHORITATIVE_PERSISTENCE §Phase-3).
 *
 * Ephemeral: no DB write, no seq (the messages table already persists the step; this is
 * live-view sugar).  The ORIGIN session is excluded from the recipient set BY DEFAULT — stock
 * www renders its own steps from its live stream (`addDebug`), and needs no load-bearing
 * origin-suppression (a client-side "am I streaming" check is deterministically false by the
 * time this arrives: the tool-iteration stream_end clears the streaming flag before the step
 * emits, master-plan §5).  EXCEPTION (§living-tool-pills): a client that advertised
 * `tool_step_origin` has NO stream-derived tool path and renders every pill uniformly from this
 * frame, so its OWN origin connection IS included.  WEBUI-only cell: a satellite renders no
 * debug transcript.  stream_id is best-effort/informational. */
void webui_broadcast_tool_step(int user_id,
                               int64_t conv_id,
                               uint32_t origin_session_id,
                               unsigned stream_id,
                               const char *kind,
                               const char *payload) {
   if (user_id <= 0 || conv_id <= 0 || kind == NULL)
      return;
   /* Cost-gate: serialize + walk ONLY when a recipient exists (a non-origin browser, OR the
    * origin itself if it advertised tool_step_origin). */
   if (!webui_tool_step_has_recipient(user_id, origin_session_id))
      return;

   json_object *root = json_object_new_object();
   json_object_object_add(root, "type", json_object_new_string("tool_step"));
   json_object *p = json_object_new_object();
   json_object_object_add(p, "conversation_id", json_object_new_int64(conv_id));
   json_object_object_add(p, "stream_id", json_object_new_int64((int64_t)stream_id));
   json_object_object_add(p, "kind", json_object_new_string(kind));
   /* payload is pre-redacted + pre-capped opaque JSON (event_payload.c).  Forwarded as a
    * STRING, not re-parsed — the renderer treats it as untrusted text (§8.7). */
   if (payload)
      json_object_object_add(p, "payload", json_object_new_string(payload));
   json_object_object_add(root, "payload", p);

   const char *json_str = json_object_to_json_string_ext(root, JSON_C_TO_STRING_PLAIN);
   char *json_cached = json_str ? strdup(json_str) : NULL;
   json_object_put(root);
   if (!json_cached)
      return;

   /* Send walk: every authenticated WEBUI browser for this user EXCEPT the origin.  Uses the
    * WS-send funnel (queue_response), never direct lws_write (CI-enforced). */
   pthread_mutex_lock(&s_conn_registry_mutex);
   for (int i = 0; i < MAX_ACTIVE_CONNECTIONS; i++) {
      ws_connection_t *conn = s_active_connections[i];
      if (!conn || !conn->session || !conn->authenticated)
         continue;
      if (conn->session->type != SESSION_TYPE_WEBUI)
         continue;
      if (conn->auth_user_id != user_id)
         continue;
      if (conn->session->session_id == origin_session_id && !atomic_load(&conn->tool_step_origin))
         continue; /* origin excluded UNLESS it advertised tool_step_origin (uniform-pill client) */
      char *json_copy = strdup(json_cached);
      if (!json_copy)
         continue;
      ws_response_t resp = { .session = conn->session,
                             .type = WS_RESP_JSON,
                             .generic_json = { .json = json_copy } };
      queue_response(&resp);
   }
   pthread_mutex_unlock(&s_conn_registry_mutex);
   free(json_cached);
}

/* =============================================================================
 * Memory Extraction Notice Broadcast
 * ============================================================================= */

/**
 * @brief Broadcast a silent-observation event to active WebUI sessions.
 *
 * Wired up as the listener for llm_silent_observe() — see webui_server_init().
 * Called synchronously from the silent-observe call thread; copies into the
 * per-connection response queue so the WebSocket service thread does the actual
 * send on its own loop.
 *
 * Routing rules:
 *   - user_id > 0 → only that user's authenticated sessions
 *   - user_id == 0 → all authenticated sessions (system-scoped observation)
 *
 * @param category      Allowlisted category, or "filtered" for filter rejections.
 * @param note          Sanitized note text or filter-match placeholder.
 * @param user_id       Owning user (0 = system-wide).
 * @param filter_match  True when this event represents a filter rejection.
 */
void webui_broadcast_silent_observation(const char *category,
                                        const char *note,
                                        int user_id,
                                        bool filter_match) {
   if (!category || !note)
      return;

   /* Pre-flight registry scan — bail before the json_object_new_*
    * cluster when no WebUI session would match.  silent_observation
    * is a WebUI-only UI primitive (rail icon + peek popup), so the
    * pre-flight gate matches the broadcaster body's filter below
    * (with SESSION_TYPE_WEBUI added in the same change). */
   if (!any_session_matches(user_id, /*conv_id_or_zero*/ 0))
      return;

   json_object *root = json_object_new_object();
   json_object_object_add(root, "type", json_object_new_string("silent_observation"));

   json_object *payload = json_object_new_object();
   json_object_object_add(payload, "ts", json_object_new_int64((int64_t)time(NULL)));
   json_object_object_add(payload, "category", json_object_new_string(category));
   json_object_object_add(payload, "note", json_object_new_string(note));
   json_object_object_add(payload, "filter_match", json_object_new_boolean(filter_match));
   json_object_object_add(root, "payload", payload);

   /* Serialize ONCE into a heap buffer, drop the json_object, then strdup
    * per connection from the cached canonical form.  The previous shape ran
    * the json_object's internal serializer N times on identical data and
    * held `root` alive for the duration of registry iteration. */
   const char *json_view = json_object_to_json_string_ext(root, JSON_C_TO_STRING_PLAIN);
   char *json_canonical = json_view ? strdup(json_view) : NULL;
   json_object_put(root);
   if (!json_canonical)
      return;

   int sent = 0;
   pthread_mutex_lock(&s_conn_registry_mutex);
   for (int i = 0; i < MAX_ACTIVE_CONNECTIONS; i++) {
      ws_connection_t *conn = s_active_connections[i];
      if (!conn || !conn->session || !conn->authenticated || !conn->wsi)
         continue;
      /* WebUI-only: silent_observation is consumed by the rail-icon
       * peek popup; satellites don't render it.  Aligns with the
       * pre-flight gate above. */
      if (conn->session->type != SESSION_TYPE_WEBUI)
         continue;
      if (user_id > 0 && conn->auth_user_id != user_id)
         continue;

      char *json_copy = strdup(json_canonical);
      if (!json_copy)
         continue;

      ws_response_t resp = { .session = conn->session,
                             .type = WS_RESP_JSON,
                             .generic_json = { .json = json_copy } };
      queue_response(&resp);
      /* queue_response() takes ownership of json_copy (freed by free_response) */
      // NOLINTNEXTLINE(clang-analyzer-unix.Malloc)
      sent++;
   }
   pthread_mutex_unlock(&s_conn_registry_mutex);

   free(json_canonical);

   if (sent > 0) {
      OLOG_INFO(
          "WebUI: Broadcast silent_observation (category=%s, filter_match=%d) to %d client(s)",
          category, filter_match ? 1 : 0, sent);
   }
}

/* =============================================================================
 * Phase 1g-i: context_injection broadcast.  See webui_server.h doxygen for
 * the full contract; the wire format is the design-doc rev 3 §"UI surface"
 * shape.
 * ============================================================================= */

/* Per-source enum → wire-format string.  Mirrors the design-doc lowercase
 * variants ("internal" / "external" / "user-content").  Keeps the C-side
 * representation (typed enum) stable while the JSON boundary stays string-
 * keyed for forward-compat. */
static const char *focus_source_type_str(focus_source_type_t t) {
   switch (t) {
      case FOCUS_SOURCE_INTERNAL:
         return "internal";
      case FOCUS_SOURCE_EXTERNAL:
         return "external";
      case FOCUS_SOURCE_USER_CONTENT:
         return "user-content";
   }
   /* Defensive — unreachable under typed enum, but keeps the compiler
    * happy and gives non-noisy output if a future enum value sneaks in
    * without a switch update. */
   return "unknown";
}

/* Defensive size-cap on candidate text.  Adapters truncate to this cap
 * already (focus_candidate_helpers.h), but a misbehaving adapter could
 * still emit oversize text — JSON-encoding a 1MB string into a server-
 * to-client message is a DoS surface, so cap belt-and-suspenders.
 *
 * Returns either `text` (when within cap) OR a freshly allocated
 * truncated copy that the caller must free.  `*out_owned` is set true
 * iff the caller takes ownership. */
static const char *capped_text_view(const char *text, char **owned, bool *out_owned) {
   *owned = NULL;
   *out_owned = false;
   if (text == NULL)
      return "";
   const size_t n = strlen(text);
   if (n <= FOCUS_TEXT_MAX_BYTES)
      return text;
   /* UTF-8-safe cut: a raw truncation at FOCUS_TEXT_MAX_BYTES can split a
    * multi-byte character, making this payload's text frame invalid UTF-8
    * (the browser then drops the WebSocket). Back the cut up to a char boundary. */
   const size_t cap = focus_utf8_safe_cap(text, FOCUS_TEXT_MAX_BYTES);
   *owned = malloc(cap + 1);
   if (*owned == NULL) {
      /* OOM — drop text content rather than fail the broadcast.  Log
       * the failure (security audit LOW): under sustained memory
       * pressure with an adapter emitting oversize text every turn,
       * this path silently degrades the UX otherwise. */
      OLOG_WARNING("WebUI: context_injection capped_text_view OOM (text len=%zu); "
                   "emitting empty string",
                   n);
      return "";
   }
   memcpy(*owned, text, cap);
   (*owned)[cap] = '\0';
   *out_owned = true;
   return *owned;
}

bool webui_broadcast_context_injection(int user_id,
                                       int64_t conv_id,
                                       int64_t turn_id,
                                       const focus_compose_result_t *result,
                                       const char *const *states,
                                       int memory_tokens,
                                       const struct session *turn_session,
                                       struct json_object *context_items) {
   if (result == NULL || user_id <= 0 || conv_id <= 0) {
      OLOG_DEBUG("WebUI: context_injection broadcast skipped (user=%d conv=%lld result=%p)",
                 user_id, (long long)conv_id, (const void *)result);
      return false;
   }

   /* Pre-flight registry scan — bail before per-candidate JSON object
    * construction (the inner loop at result->candidate_count creates an
    * item object with score_breakdown sub-object per candidate) when no
    * matching session is open.  Three-gate routing (SESSION_TYPE_WEBUI +
    * user + conv) is preserved by the helper. */
   if (!any_session_matches(user_id, conv_id))
      return false;

   /* Build the JSON payload ONCE; strdup the canonical string into each
    * recipient's response queue.  Mirrors the silent-observation
    * pattern at line 6428 — same rationale (avoid running the json_object
    * serializer N times on identical data). */
   json_object *root = json_object_new_object();
   json_object_object_add(root, "type", json_object_new_string("context_injection"));
   json_object_object_add(root, "user_id", json_object_new_int(user_id));
   json_object_object_add(root, "conversation_id", json_object_new_int64(conv_id));
   json_object_object_add(root, "turn_id", json_object_new_int64(turn_id));
   /* Estimated tokens of the items this turn sent the model. */
   json_object_object_add(root, "memory_tokens", json_object_new_int(memory_tokens));

   json_object *items = json_object_new_array();
   for (int i = 0; i < result->candidate_count; i++) {
      const focus_candidate_t *c = &result->candidates[i];
      const focus_score_breakdown_t *b = (result->score_breakdowns != NULL)
                                             ? &result->score_breakdowns[i]
                                             : NULL;

      json_object *item = json_object_new_object();
      json_object_object_add(item, "source_id",
                             json_object_new_string(c->source_id ? c->source_id : ""));
      /* Per-row unique key ("fact:8502") — the SAME vocabulary the citation stash
       * and the context_citations frame speak, so the browser can map a cited id
       * back to its row.  Empty for non-citeable rows (calendar/document/etc.),
       * which never carry an item_id and are never gold-highlighted. */
      json_object_object_add(item, "item_id", json_object_new_string(c->item_id ? c->item_id : ""));
      /* The entity a fact or relation is about, in the item_id vocabulary. */
      if (c->entity_id > 0) {
         char entity[FOCUS_ITEM_ID_BUFLEN];
         snprintf(entity, sizeof(entity), "entity:%lld", (long long)c->entity_id);
         json_object_object_add(item, "entity_id", json_object_new_string(entity));
      }
      json_object_object_add(item, "source_type",
                             json_object_new_string(focus_source_type_str(c->source_type)));
      /* Sent this turn, or already shown to the model by an earlier one. */
      json_object_object_add(item, "state",
                             json_object_new_string(states && states[i] ? states[i] : "new"));

      char *owned_text = NULL;
      bool owned = false;
      const char *text_view = capped_text_view(c->text, &owned_text, &owned);
      json_object_object_add(item, "text", json_object_new_string(text_view));
      if (owned)
         free(owned_text);

      /* When the item was learned, saved or happens (the date the model sees
       * after its source); omitted when it has none. */
      if (c->item_timestamp > 0) {
         json_object_object_add(item, "item_timestamp",
                                json_object_new_int64((int64_t)c->item_timestamp));
      }
      json_object_object_add(item, "score",
                             json_object_new_double(b != NULL ? b->final_score : 0.0));

      json_object *bd = json_object_new_object();
      json_object_object_add(bd, "semantic",
                             json_object_new_double(b != NULL ? b->semantic_contribution : 0.0));
      json_object_object_add(bd, "recency",
                             json_object_new_double(b != NULL ? b->recency_contribution : 0.0));
      json_object_object_add(bd, "importance",
                             json_object_new_double(b != NULL ? b->importance_contribution : 0.0));
      json_object_object_add(bd, "source",
                             json_object_new_double(b != NULL ? b->source_contribution : 0.0));
      json_object_object_add(item, "score_breakdown", bd);
      json_object_object_add(item, "applied_source_weight",
                             json_object_new_double(b != NULL ? b->applied_source_weight : 0.0));

      /* Provenance integrity binding (design rev 3 line 279): omit
       * entirely when conv_id == 0 rather than emitting a zero-stub.
       * The struct field is `conv_id` (memory_types.h); the wire-
       * format key is `conversation_id` to match the design-doc JSON
       * example.  Clients reading provenance treat absence as
       * "not available." */
      if (c->provenance.conv_id != 0) {
         json_object *prov = json_object_new_object();
         json_object_object_add(prov, "conversation_id",
                                json_object_new_int64(c->provenance.conv_id));
         json_object_object_add(prov, "msg_id_start",
                                json_object_new_int64(c->provenance.msg_id_start));
         json_object_object_add(prov, "msg_id_end",
                                json_object_new_int64(c->provenance.msg_id_end));
         json_object_object_add(item, "provenance", prov);
      }

      json_object_array_add(items, item);
   }
   json_object_object_add(root, "items", items);

   /* filter_rejections[] — capped at MAX_FOCUS_SOURCES by struct shape;
    * each entry is {source_id, count}.  Counts are >=1 by rejection_bump
    * construction; the >0 guard is defensive against any future change. */
   json_object *rejections = json_object_new_array();
   for (int i = 0; i < result->rejection_count; i++) {
      const focus_filter_rejection_t *r = &result->rejections[i];
      if (r->count <= 0 || r->source_id == NULL)
         continue;
      json_object *rej = json_object_new_object();
      json_object_object_add(rej, "source_id", json_object_new_string(r->source_id));
      json_object_object_add(rej, "count", json_object_new_int(r->count));
      json_object_array_add(rejections, rej);
   }
   json_object_object_add(root, "filter_rejections", rejections);

   const char *json_view = json_object_to_json_string_ext(root, JSON_C_TO_STRING_PLAIN);
   char *json_canonical = json_view ? strdup(json_view) : NULL;
   /* Every memory item the model's context now holds: the turn session's own
    * context, so only its client's copy carries it (another tab's session
    * holds its own history). */
   char *json_own = NULL;
   if (json_canonical && turn_session && context_items) {
      json_object_object_add(root, "context_items", json_object_get(context_items));
      json_view = json_object_to_json_string_ext(root, JSON_C_TO_STRING_PLAIN);
      json_own = json_view ? strdup(json_view) : NULL;
   }
   json_object_put(root);
   if (json_canonical == NULL)
      return false;

   int sent = 0;
   bool own_sent = false;
   pthread_mutex_lock(&s_conn_registry_mutex);
   for (int i = 0; i < MAX_ACTIVE_CONNECTIONS; i++) {
      ws_connection_t *conn = s_active_connections[i];
      if (!conn || !conn->session || !conn->authenticated || !conn->wsi)
         continue;
      /* SESSION_TYPE_WEBUI gate is mandatory.  dawn_build_prompt runs
       * for LOCAL / DAP / DAP2 / WEBUI; only WEBUI sessions have a
       * `client_data` cast-able to ws_connection_t* and a browser tab
       * to deliver the event to.  Other types reach this point with
       * a positive conv_id but never have a matching session in
       * s_active_connections (registered only on WS auth), so the
       * type check is technically redundant given the registry
       * shape — keep it explicit per architectural invariant. */
      if (conn->session->type != SESSION_TYPE_WEBUI)
         continue;
      if (conn->auth_user_id != user_id)
         continue;
      if (webui_get_active_conversation_id(conn->session) != conv_id)
         continue;

      const bool own = json_own && conn->session == turn_session;
      char *json_copy = strdup(own ? json_own : json_canonical);
      if (json_copy == NULL)
         continue;
      ws_response_t resp = { .session = conn->session,
                             .type = WS_RESP_JSON,
                             .generic_json = { .json = json_copy } };
      queue_response(&resp);
      /* queue_response() takes ownership of the response strings (freed by free_response) */
      // NOLINTNEXTLINE(clang-analyzer-unix.Malloc)
      sent++;
      own_sent = own_sent || own;
   }
   pthread_mutex_unlock(&s_conn_registry_mutex);

   free(json_canonical);
   free(json_own);

   if (sent > 0) {
      OLOG_DEBUG("WebUI: Broadcast context_injection (user=%d conv=%lld turn=%lld items=%d) to %d "
                 "client(s)",
                 user_id, (long long)conv_id, (long long)turn_id, result->candidate_count, sent);
   }
   return own_sent;
}

/* Phase 1 (memory citation): after a turn's <cited> tag is parsed and validated,
 * push the cited item_ids to the browser so the Context panel can gold-highlight
 * the rows the model actually used.  Keyed to the context_injection frame by
 * (conversation_id, turn_id) — turn_id is last_user_msg_id on both paths — and by
 * per-row item_id.  Strong override of the weak no-op in memory_citation.c, so the
 * Layer-2 capture stays WebUI-agnostic.  `cited_ids_csv` is the validated cited
 * subset ("fact:8502,summary:2496"); item_ids are opaque ASCII keys. */
void webui_broadcast_context_citations(int user_id,
                                       int64_t conv_id,
                                       int64_t turn_id,
                                       const char *cited_ids_csv) {
   if (user_id <= 0 || conv_id <= 0 || cited_ids_csv == NULL || cited_ids_csv[0] == '\0')
      return;

   json_object *root = json_object_new_object();
   json_object_object_add(root, "type", json_object_new_string("context_citations"));
   json_object_object_add(root, "conversation_id", json_object_new_int64(conv_id));
   json_object_object_add(root, "turn_id", json_object_new_int64(turn_id));

   json_object *ids = json_object_new_array();
   int n = 0;
   const char *p = cited_ids_csv;
   while (*p) {
      const char *comma = strchr(p, ',');
      size_t len = comma ? (size_t)(comma - p) : strlen(p);
      if (len > 0) {
         char id[64];
         if (len >= sizeof(id))
            len = sizeof(id) - 1;
         memcpy(id, p, len);
         id[len] = '\0';
         json_object_array_add(ids, json_object_new_string(id));
         n++;
      }
      if (!comma)
         break;
      p = comma + 1;
   }
   json_object_object_add(root, "cited_item_ids", ids);

   const char *json_canonical_ro = json_object_to_json_string_ext(root, JSON_C_TO_STRING_PLAIN);
   char *json_canonical = json_canonical_ro ? strdup(json_canonical_ro) : NULL;
   json_object_put(root);
   if (json_canonical == NULL)
      return;

   int sent = 0;
   pthread_mutex_lock(&s_conn_registry_mutex);
   for (int i = 0; i < MAX_ACTIVE_CONNECTIONS; i++) {
      ws_connection_t *conn = s_active_connections[i];
      if (!conn || !conn->session || !conn->authenticated || !conn->wsi)
         continue;
      if (conn->session->type != SESSION_TYPE_WEBUI)
         continue;
      if (conn->auth_user_id != user_id)
         continue;
      if (webui_get_active_conversation_id(conn->session) != conv_id)
         continue;

      char *json_copy = strdup(json_canonical);
      if (json_copy == NULL)
         continue;
      ws_response_t resp = { .session = conn->session,
                             .type = WS_RESP_JSON,
                             .generic_json = { .json = json_copy } };
      queue_response(&resp);
      /* queue_response() takes ownership of the response strings (freed by free_response) */
      // NOLINTNEXTLINE(clang-analyzer-unix.Malloc)
      sent++;
   }
   pthread_mutex_unlock(&s_conn_registry_mutex);

   free(json_canonical);

   if (sent > 0) {
      OLOG_DEBUG("WebUI: Broadcast context_citations (user=%d conv=%lld turn=%lld cited=%d) to %d "
                 "client(s)",
                 user_id, (long long)conv_id, (long long)turn_id, n, sent);
   }
}

void webui_broadcast_memory_notice(int user_id, const char *level, const char *message) {
   if (user_id <= 0 || !level || !message)
      return;

   json_object *root = json_object_new_object();
   json_object_object_add(root, "type", json_object_new_string("memory_extraction_notice"));

   json_object *payload = json_object_new_object();
   json_object_object_add(payload, "level", json_object_new_string(level));
   json_object_object_add(payload, "message", json_object_new_string(message));
   json_object_object_add(root, "payload", payload);

   int sent = broadcast_json_to_user_ex(user_id, root, false);
   if (sent > 0) {
      OLOG_INFO("WebUI: Broadcast memory notice (%s) to %d client(s)", level, sent);
   }
}

/* SAGE proactive-attention banner — strong override of the weak stub in
 * attention_core.c.  Its own channel (not scheduler_notification) so it shows an
 * ATTENTION badge and never triggers the scheduler client chime. */
void webui_broadcast_attention_alert(int user_id, const char *summary, const char *level) {
   if (user_id <= 0 || !summary || !level)
      return;

   /* Scrub free-text before it enters a WS text frame (RFC 6455 §5.6): a stray
    * invalid byte would fail the frame and wedge the client.  Stack buffer (no
    * alloc, no OOM-fallback-sends-unsanitized gap). */
   char summary_safe[SAGE_SUMMARY_LEN];
   snprintf(summary_safe, sizeof(summary_safe), "%s", summary);
   sanitize_utf8_for_json(summary_safe);

   json_object *root = json_object_new_object();
   json_object_object_add(root, "type", json_object_new_string("attention_alert"));
   json_object *payload = json_object_new_object();
   json_object_object_add(payload, "summary", json_object_new_string(summary_safe));
   json_object_object_add(payload, "level", json_object_new_string(level));
   json_object_object_add(root, "payload", payload);

   int sent = broadcast_json_to_user_ex(user_id, root, false);
   if (sent > 0) {
      OLOG_INFO("WebUI: attention alert (%s) to %d client(s)", level, sent);
   }
}

/* Strong override of the weak job-notification symbol in job_manager.c: a
 * silent job-completion toast to the owner's browser sessions (no voice). */
int webui_broadcast_job_notification(int user_id,
                                     const char *text,
                                     int64_t conv_id,
                                     int running_count) {
   if (user_id <= 0 || !text) {
      return 0;
   }
   char text_safe[512];
   snprintf(text_safe, sizeof(text_safe), "%s", text);
   sanitize_utf8_for_json(text_safe);

   json_object *root = json_object_new_object();
   json_object_object_add(root, "type", json_object_new_string("job_notification"));
   json_object *payload = json_object_new_object();
   json_object_object_add(payload, "text", json_object_new_string(text_safe));
   json_object_object_add(payload, "conv_id", json_object_new_int64(conv_id));
   json_object_object_add(payload, "running", json_object_new_int(running_count));
   json_object_object_add(root, "payload", payload);

   /* Browsers only, and the count is load-bearing: the monitor records the
    * completion as delivered when this returns > 0, so counting a satellite —
    * which has no toast surface — would fire the row and show the user nothing. */
   int sent = broadcast_json_to_user_ex(user_id, root, /*browsers_only=*/true);
   if (sent > 0) {
      OLOG_INFO("WebUI: job notification to %d browser client(s)", sent);
   }
   return sent;
}

/* The job lifecycle frames (job_update / jobs_snapshot / list_jobs_response)
 * live in webui_jobs.c — see the lifetime-split rationale at the top of it. */

/* Strong override of the job_reinvoke weak seam: find a live, idle, connected
 * WebUI session the owner is currently viewing on @p conv_id, and atomically
 * claim a turn on it so a reinvoke result can stream in (warm cache, native
 * token stream).  Claim-under-registry-lock so a concurrent user turn either
 * hasn't started (turn_in_flight==0 gate) or supersedes us afterward via
 * request_generation.  Returns the retained+claimed session, or NULL. */
session_t *webui_find_reinvoke_viewer(int64_t conv_id, int user_id) {
   if (conv_id <= 0 || user_id <= 0) {
      return NULL;
   }
   /* Prefer a TTS-enabled viewer (SERVER_AUTHORITATIVE §6d): the reinvoke is streamed
    * text-only to ONE viewer, so pick the one that actually wants audio — the TTS user
    * hears the re-engagement, a text viewer gets it via the fanned-out message_appended.
    * Two-pass in one scan: `pick` is the first eligible viewer (fallback); upgrade to
    * the first TTS-on viewer and stop.  Retain exactly ONCE, still under the registry
    * lock (so the chosen session can't be freed before the retain), so there is no
    * release-under-lock. */
   session_t *pick = NULL;
   bool pick_tts = false;
   pthread_mutex_lock(&s_conn_registry_mutex);
   for (int i = 0; i < MAX_ACTIVE_CONNECTIONS; i++) {
      ws_connection_t *conn = s_active_connections[i];
      if (!conn || !conn->session || !conn->authenticated) {
         continue;
      }
      if (conn->auth_user_id != user_id || conn->session->type != SESSION_TYPE_WEBUI) {
         continue;
      }
      if (webui_get_active_conversation_id(conn->session) != conv_id) {
         continue;
      }
      session_t *s = conn->session;
      /* A connected viewer of the parent conv.  Do NOT skip a mid-turn session:
       * the turn queue serializes the reinvoke behind the active turn (that is the
       * whole point — no second gate).  Retain ONLY; the turn claim
       * (begin_turn_flags + request_generation + turn_in_flight + stream binding)
       * happens at DEQUEUE in the reinvoke turn closure, being_destroyed-safe. */
      /* Skip a disconnected OR tearing-down session: no live viewer to stream
       * into → the caller takes the detached path.  (being_destroyed is redundant
       * with disconnected today — teardown sets disconnected first — but checking
       * it explicitly makes the teardown-safety self-evident and independent of
       * session_destroy's phase ordering.) */
      if (atomic_load(&s->disconnected) || atomic_load(&s->being_destroyed)) {
         continue;
      }
      bool tts_on = atomic_load(&conn->tts_enabled);
      if (pick == NULL) {
         pick = s;
         pick_tts = tts_on;
         if (tts_on) {
            break; /* best possible: first eligible AND wants audio */
         }
      } else if (tts_on && !pick_tts) {
         pick = s; /* upgrade the non-TTS fallback to a TTS viewer */
         pick_tts = true;
         break;
      }
   }
   if (pick != NULL) {
      session_retain(pick);
   }
   pthread_mutex_unlock(&s_conn_registry_mutex);
   return pick;
}


/* Strong override: wire TTS onto a live reinvoke turn when the viewer has it on.
 * live is a SESSION_TYPE_WEBUI viewer (webui_find_reinvoke_viewer guarantees the
 * type), so client_data is its ws_connection_t.  Pointing sentence_cb at
 * webui_sentence_audio_callback gives the re-engagement the same streamed-audio +
 * state:speaking behavior as a normal turn. */
bool webui_reinvoke_tts_begin(session_t *live,
                              text_input_dispatch_opts_t *opts,
                              bool *use_opus_out) {
   if (use_opus_out != NULL) {
      *use_opus_out = false;
   }
   if (!live || !opts) {
      return false;
   }
   ws_connection_t *conn = (ws_connection_t *)live->client_data;
   if (!conn || !atomic_load(&conn->tts_enabled)) {
      return false;
   }
   opts->sentence_cb = webui_sentence_audio_callback;
   opts->sentence_userdata = live;
   /* Capture the codec now, while conn is known live, so _finish (post-dispatch)
    * needs no client_data deref — the lws thread may free conn during a long
    * re-engagement, and this mirrors the normal turn's early-capture. */
   if (use_opus_out != NULL) {
      *use_opus_out = atomic_load(&conn->use_opus);
   }
   return true;
}

/* Strong override: close the reinvoke's TTS audio stream + settle to idle.  Only
 * called when _tts_begin returned true (TTS was on).  When the turn actually
 * spoke, the sentence callback already emitted state:speaking and this brackets
 * it with audio_end + state:idle (a normal turn's envelope, so echo-mute
 * disengages and clients settle); on an empty/cancelled turn no speaking preceded
 * and these two frames simply close an empty audio buffer + settle to idle, both
 * harmless/idempotent.  Uses the codec captured at begin — no client_data deref. */
void webui_reinvoke_tts_finish(session_t *live, bool use_opus) {
   if (!live) {
      return;
   }
   webui_send_audio_end(live, use_opus);
   webui_send_state(live, "idle");
}

/* Strong override: a re-engagement that spoke nothing still ends in idle. */
void webui_reinvoke_settle(session_t *live) {
   if (live) {
      webui_send_state(live, "idle");
   }
}

void webui_broadcast_memory_proposals_changed(int user_id) {
   if (user_id <= 0)
      return;

   /* Re-fetch the count via the memory-db helper so the broadcast is
    * race-free against concurrent inserts/resolves.  Pending = resolved_at
    * IS NULL. */
   int pending = 0;
   memory_db_proposal_count_pending(user_id, &pending);

   json_object *root = json_object_new_object();
   json_object_object_add(root, "type", json_object_new_string("memory_proposals_changed"));
   json_object *payload = json_object_new_object();
   json_object_object_add(payload, "count", json_object_new_int(pending));
   json_object_object_add(root, "payload", payload);

   int sent = broadcast_json_to_user_ex(user_id, root, false);
   if (sent > 0) {
      OLOG_INFO("WebUI: Broadcast memory_proposals_changed (count=%d) to %d client(s)", pending,
                sent);
   }
}

/* memory_batch's change: what happened to the batch, by wire name. */
static const char *batch_change_name(memory_consolidation_change_t change) {
   switch (change) {
      case MEMORY_CONSOLIDATION_RECORDED:
         return "recorded";
      case MEMORY_CONSOLIDATION_UNDONE:
         return "undone";
      case MEMORY_CONSOLIDATION_KEPT:
         return "kept";
      case MEMORY_CONSOLIDATION_FORGOTTEN:
         return "forgotten";
      case MEMORY_CONSOLIDATION_DELETED:
         return "deleted";
   }
   return "recorded";
}

/* Strong override of the weak no-op in memory_db_consolidation.c: a batch recorded,
 * undone, changed by a Keep, a forget or a delete, or removed by one goes to every
 * tab of its user (memory_batch: the batch object, or its id marked removed, with
 * what happened as change).  From the extraction thread, the undo worker or a
 * forget. */
void memory_consolidation_batch_notify(int user_id,
                                       int64_t conversation_id,
                                       int64_t batch_id,
                                       memory_consolidation_change_t change) {
   (void)conversation_id; /* the batch object carries it */
   if (user_id <= 0) {
      return; /* never every user's tabs */
   }
   json_object *batch = webui_memory_batch_notice(user_id, batch_id);
   if (!batch) {
      return;
   }
   /* A batch no longer there is "removed", whatever the caller's cause: one
    * touched list can hold batches removed and batches changed. */
   json_object_object_add(batch, "change",
                          json_object_new_string(json_object_object_get_ex(batch, "removed", NULL)
                                                     ? "removed"
                                                     : batch_change_name(change)));
   json_object *root = json_object_new_object();
   json_object_object_add(root, "type", json_object_new_string("memory_batch"));
   json_object_object_add(root, "payload", batch);
   int sent = broadcast_json_to_user_ex(user_id, root, true);
   OLOG_INFO("WebUI: Broadcast memory_batch (user=%d batch=%lld) to %d client(s)", user_id,
             (long long)batch_id, sent);
}

/*
 * Strong symbol that overrides the weak stub in scheduler.c.
 * Empty payload — clients refetch the queue on receipt.
 */
void scheduler_broadcast_events_changed(int user_id) {
   json_object *root = json_object_new_object();
   json_object_object_add(root, "type", json_object_new_string("scheduler_events_changed"));
   json_object_object_add(root, "payload", json_object_new_object());

   /* user_id <= 0 ("system event", e.g. the startup missed-recovery sweep) fans
    * out to every authenticated session — handled by the helper's convention. */
   int sent = broadcast_json_to_user_ex(user_id, root, false);
   if (sent > 0) {
      OLOG_INFO("WebUI: Broadcast scheduler_events_changed (user=%d) to %d client(s)", user_id,
                sent);
   }
}

/*
 * Strong symbol that overrides the weak stub in calendar_service.c.
 * Empty payload — clients refetch their upcoming-events window on receipt.
 * Browsers only: a satellite renders no calendar panel. Called from the calendar
 * sync thread (change-gated), so it must use the thread-safe response queue.
 */
void calendar_broadcast_events_changed(int user_id) {
   /* A calendar account always belongs to a real authenticated user; unlike the
    * scheduler (which fans user_id<=0 "system events" to everyone), a calendar
    * change has no all-users meaning, so refuse the degenerate broadcast-to-all. */
   if (user_id <= 0)
      return;

   json_object *root = json_object_new_object();
   json_object_object_add(root, "type", json_object_new_string("calendar_events_changed"));
   json_object_object_add(root, "payload", json_object_new_object());

   int sent = broadcast_json_to_user_ex(user_id, root, /*browsers_only=*/true);
   if (sent > 0) {
      OLOG_INFO("WebUI: Broadcast calendar_events_changed (user=%d) to %d client(s)", user_id,
                sent);
   }
}

/* Strong override of calendar_service.c's weak no-op: a sync the user (or a
 * new account) asked for ended. */
void calendar_broadcast_sync_done(int user_id, int64_t account_id, bool ok) {
   if (user_id <= 0)
      return;
   json_object *root = json_object_new_object();
   json_object_object_add(root, "type", json_object_new_string("calendar_sync_done"));
   json_object *payload = json_object_new_object();
   json_object_object_add(payload, "id", json_object_new_int64(account_id));
   json_object_object_add(payload, "success", json_object_new_boolean(ok));
   json_object_object_add(root, "payload", payload);
   const int sent = broadcast_json_to_user_ex(user_id, root, /*browsers_only=*/true);
   OLOG_INFO("WebUI: Broadcast calendar_sync_done (user=%d account=%lld ok=%d) to %d client(s)",
             user_id, (long long)account_id, ok, sent);
}

/* Strong override of the messaging engine's weak no-op: tell the user's
 * browsers their channel list changed so the settings panel re-reads it. */
void webui_broadcast_messaging_channels_changed(int user_id,
                                                int64_t channel_id,
                                                const char *change,
                                                const char *link_code) {
   if (user_id <= 0) {
      return;
   }
   json_object *root = json_object_new_object();
   json_object_object_add(root, "type", json_object_new_string("messaging_channels_changed"));
   json_object *payload = json_object_new_object();
   json_object_object_add(payload, "channel_id", json_object_new_int64(channel_id));
   json_object_object_add(payload, "change", json_object_new_string(change ? change : ""));
   if (link_code && link_code[0]) {
      json_object_object_add(payload, "link_code", json_object_new_string(link_code));
   }
   json_object_object_add(root, "payload", payload);
   /* broadcast_json_to_user_ex takes ownership of root. */
   (void)broadcast_json_to_user_ex(user_id, root, /*browsers_only=*/true);
}

/*
 * Strong symbol that overrides the weak stub in auth_db_conv.c.
 * Emits a per-user `conversation_list_changed` frame so every browser this user has
 * open updates its sidebar when a conversation is created or bumped from any
 * interface. Payload carries {conversation_id, reason} so an in-place client can do
 * a targeted update; DAWN's own client re-fetches page 0 (debounced) behind a pill.
 * Browsers only: a satellite/DAP client renders no conversation sidebar. Fired from
 * the conv-DB write paths, which may run on any thread, so it uses the thread-safe
 * response queue inside broadcast_json_to_user_ex.
 */
void conversation_list_changed_notify(int user_id, int64_t conv_id, conv_list_change_t reason) {
   /* A conversation always belongs to a real authenticated user; unlike the
    * scheduler (which fans user_id<=0 "system events" to everyone), a list change
    * has no all-users meaning, so refuse the degenerate broadcast-to-all. */
   if (user_id <= 0)
      return;

   const char *reason_str = (reason == CONV_LIST_CHANGE_CREATED) ? "created" : "bumped";

   json_object *root = json_object_new_object();
   json_object_object_add(root, "type", json_object_new_string("conversation_list_changed"));
   json_object *payload = json_object_new_object();
   json_object_object_add(payload, "conversation_id", json_object_new_int64(conv_id));
   json_object_object_add(payload, "reason", json_object_new_string(reason_str));
   json_object_object_add(root, "payload", payload);

   int sent = broadcast_json_to_user_ex(user_id, root, /*browsers_only=*/true);
   if (sent > 0) {
      OLOG_INFO("WebUI: Broadcast conversation_list_changed (user=%d conv=%lld %s) to %d client(s)",
                user_id, (long long)conv_id, reason_str, sent);
   }
}

/*
 * Nudge every admin browser to re-pull config after a successful set_config save.
 * DAWN config is daemon-global and admin-only (single dawn.toml), so this fans to
 * ALL admin browsers rather than scoping to a user like the calendar/scheduler
 * broadcasts.  Empty payload — the "something changed, re-fetch" contract that
 * calendar_events_changed uses; clients respond by re-sending get_config.  The
 * editing tab already refreshes from its set_config_response, so its extra refetch
 * here is redundant-but-harmless (idempotent), not worth excluding.  Browsers only:
 * a satellite renders no settings panel. */
void webui_broadcast_config_changed(void) {
   json_object *root = json_object_new_object();
   json_object_object_add(root, "type", json_object_new_string("config_changed"));
   json_object_object_add(root, "payload", json_object_new_object());

   int sent = broadcast_json_to_admins(root, /*browsers_only=*/true);
   if (sent > 0) {
      OLOG_INFO("WebUI: Broadcast config_changed to %d admin client(s)", sent);
   }
}

/* Strong override of the weak session_focus_items_client_notice: the memory
 * items the session's history shows changed outside a turn (a withdrawal, or a
 * turn that retrieved nothing), told to that session's own browser. */
bool session_focus_items_client_notice(session_t *session,
                                       int64_t conv_id,
                                       struct json_object *context_items) {
   if (!session || session->type != SESSION_TYPE_WEBUI || conv_id <= 0 || !context_items) {
      return false;
   }
   json_object *root = json_object_new_object();
   if (!root) {
      return false;
   }
   json_object_object_add(root, "type", json_object_new_string("context_items_changed"));
   json_object_object_add(root, "conversation_id", json_object_new_int64(conv_id));
   json_object_object_add(root, "context_items", json_object_get(context_items));
   const char *text = json_object_to_json_string_ext(root, JSON_C_TO_STRING_PLAIN);
   char *copy = text ? strdup(text) : NULL;
   json_object_put(root);
   if (!copy) {
      return false;
   }
   /* Queued only while a connection serves the session (the queue drops a
    * frame for a session with none): one that isn't told now is told the
    * next change, or by its load_conversation after a reconnect. */
   bool live = false;
   pthread_mutex_lock(&s_conn_registry_mutex);
   for (int i = 0; i < MAX_ACTIVE_CONNECTIONS && !live; i++) {
      const ws_connection_t *conn = s_active_connections[i];
      live = conn && conn->session == session && conn->authenticated && conn->wsi;
   }
   if (live) {
      ws_response_t resp = { .session = session,
                             .type = WS_RESP_JSON,
                             .generic_json = { .json = copy } };
      queue_response(&resp);
      copy = NULL; /* the queue frees it */
   }
   // NOLINTNEXTLINE(clang-analyzer-unix.Malloc): queue_response() took the copy
   pthread_mutex_unlock(&s_conn_registry_mutex);
   free(copy);
   return live;
}

/* Strong override of the weak session_compaction_client_notice: the session's
 * browser shows its "context compacted" marker. */
void session_compaction_client_notice(session_t *session,
                                      int64_t conv_id,
                                      int tokens_before,
                                      int tokens_after,
                                      int count,
                                      const char *summary,
                                      int level) {
   webui_send_compaction_complete(session, conv_id, tokens_before, tokens_after, count, summary,
                                  level);
}

#ifdef DAWN_ENABLE_CODE_PROJECTS
#include "tools/code_project_service.h"

/* Strong override of the weak code_project_broadcast_status_changed stub in
 * code_project_service.c. Pushes a lightweight ping to every authenticated
 * browser so each re-fetches its own (access-scoped) project list; the opaque
 * project id carries nothing sensitive. Called from the import worker thread and
 * from import/delete, so it must use the thread-safe response queue. */
void code_project_broadcast_status_changed(int64_t project_id) {
   json_object *root = json_object_new_object();
   json_object_object_add(root, "type", json_object_new_string("code_project_status_changed"));
   json_object *payload = json_object_new_object();
   json_object_object_add(payload, "project_id", json_object_new_int64(project_id));
   json_object_object_add(root, "payload", payload);

   /* Ping every authenticated browser (user_id <= 0 = fan out to all). */
   broadcast_json_to_user_ex(0, root, false);
}

/* Strong override of the weak code_project_broadcast_import_failed stub. A
 * pending import was rejected before any row was created (repo not found /
 * unreachable, or a duplicate that raced the pre-check), so there is nothing to
 * appear in the list — instead toast only the requesting user. Called from the
 * import worker thread; uses the thread-safe response queue. */
void code_project_broadcast_import_failed(int64_t user_id, const char *name, const char *reason) {
   if (user_id <= 0) {
      return;
   }
   json_object *root = json_object_new_object();
   json_object_object_add(root, "type", json_object_new_string("code_project_import_failed"));
   json_object *payload = json_object_new_object();
   json_object_object_add(payload, "name", json_object_new_string(name != NULL ? name : ""));
   json_object_object_add(payload, "reason", json_object_new_string(reason != NULL ? reason : ""));
   json_object_object_add(root, "payload", payload);

   /* Toast only the requesting user. */
   broadcast_json_to_user_ex((int)user_id, root, false);
}
#endif /* DAWN_ENABLE_CODE_PROJECTS */

/* Overrides the cache monitor's weak hook: reasoning dropped by the binding
 * controls is a DAWN bug, so the admins hear of it (once per conversation,
 * from the main loop's flush, no locks held).  Browsers only: a toast.  Not
 * which conversation: it may be another user's, or private; the log's
 * "LLM binding" line names it for the report. */
void llm_cache_alert_notify(int64_t conversation_id, int drops, const char *model) {
   char message[256];
   snprintf(message, sizeof(message),
            "Earlier reasoning was dropped in a conversation: %d thinking block(s) on %s. This "
            "is a DAWN bug; please report it with today's log.",
            drops, model && model[0] ? model : "the model");
   json_object *payload = json_object_new_object();
   json_object_object_add(payload, "kind", json_object_new_string("reasoning_dropped"));
   json_object_object_add(payload, "drops", json_object_new_int(drops));
   json_object_object_add(payload, "model", json_object_new_string(model ? model : ""));
   json_object_object_add(payload, "message", json_object_new_string(message));
   json_object *root = json_object_new_object();
   json_object_object_add(root, "type", json_object_new_string("cache_alert"));
   json_object_object_add(root, "payload", payload);
   const int sent = broadcast_json_to_admins(root, /*browsers_only=*/true);
   OLOG_INFO("WebUI: cache_alert (reasoning dropped, conv %lld) sent to %d admin client(s)",
             (long long)conversation_id, sent);
}
