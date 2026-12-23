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
 * the project author(s). Contributions include any modifications,
 * enhancements, or additions to the project. These contributions become
 * part of the project and are adopted by the project author(s).
 *
 * WebUI Satellite Handler - DAP2 Tier 1 satellite support via WebSocket
 */

#include "webui/webui_satellite.h"

#include <json-c/json.h>
#include <pthread.h>
#include <sodium.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <time.h>

#include "auth/auth_db.h"
#include "config/dawn_config.h"
#include "core/ota.h"
#include "core/ota_db.h"
#include "core/rate_limiter.h"
#include "core/session_manager.h"
#include "core/session_prefix.h"
#include "core/session_turn_failed.h"
#include "core/turn_queue.h"
#include "core/utterance_dedup.h"
#include "llm/llm_command_parser.h"
#include "llm/llm_selection.h"
#include "logging.h"
#include "tools/volume_tool.h"
#include "utils/string_utils.h"
#include "webui/satellite_remap.h"
#include "webui/webui_internal.h"

/* Maximum concurrent satellite worker threads (LLM calls).
 * request_generation prevents stale results, but each thread still holds
 * ~8MB stack until it checks the generation counter after the LLM call. */
#define MAX_SATELLITE_WORKERS 8
atomic_int g_active_satellite_workers = 0;

/* =============================================================================
 * Rate Limiting for Satellite Registration
 *
 * Rides on the canonical core/rate_limiter primitive (same path as
 * webui_http.c's csrf/login/service-token limiters): linear-scan slots
 * with LRU eviction (no hash buckets, so no hash-collision bypass), IPv6
 * /64 normalization, and fail-closed on truncation.
 *
 * Migrated from a per-file FNV-bucket reimplementation 2026-05-19.
 * ============================================================================= */

#define REG_RATE_LIMIT_SLOTS 64
#define REG_RATE_LIMIT_MAX 5
#define REG_RATE_LIMIT_WINDOW_SEC 60

static rate_limit_entry_t s_reg_rate_entries[REG_RATE_LIMIT_SLOTS];
static rate_limiter_t s_reg_rate_limiter = RATE_LIMITER_STATIC_INIT(s_reg_rate_entries,
                                                                    REG_RATE_LIMIT_SLOTS,
                                                                    REG_RATE_LIMIT_MAX,
                                                                    REG_RATE_LIMIT_WINDOW_SEC);

/**
 * Check if registration is rate-limited for given IP address.
 * Returns true if request should be denied, false if allowed.
 */
static bool is_rate_limited(const char *client_ip) {
   if (!client_ip)
      return false;

   /* /64 normalization for IPv6 prevents per-address bypass within a
    * single network; IPv4 passes through unchanged. */
   char normalized_ip[RATE_LIMIT_IP_SIZE];
   rate_limiter_normalize_ip(client_ip, normalized_ip, sizeof(normalized_ip));

   if (rate_limiter_check(&s_reg_rate_limiter, normalized_ip)) {
      OLOG_WARNING("Rate limit exceeded for IP %s (normalized: %s)", client_ip, normalized_ip);
      return true;
   }
   return false;
}

/* =============================================================================
 * Satellite Response Queue Functions
 *
 * Satellites receive the same message types as WebUI clients, so we reuse
 * the existing response queue infrastructure.
 * ============================================================================= */

void satellite_send_response(session_t *session, const char *text) {
   if (!session || session->type != SESSION_TYPE_DAP2 || !text) {
      return;
   }

   ws_response_t resp = { .session = session,
                          .type = WS_RESP_TRANSCRIPT,
                          .transcript = {
                              .role = strdup("satellite_response"),
                              .text = strdup(text),
                          } };

   /* queue_response() takes ownership of the response strings (freed by free_response) */
   // NOLINTNEXTLINE(clang-analyzer-unix.Malloc)
   if (!resp.transcript.role || !resp.transcript.text) {
      free(resp.transcript.role);
      free(resp.transcript.text);
      OLOG_ERROR("Satellite: Failed to allocate response");
      return;
   }

   queue_response(&resp);
}

void satellite_send_stream_start(session_t *session) {
   if (!session || session->type != SESSION_TYPE_DAP2) {
      return;
   }

   uint32_t sid = atomic_fetch_add(&session->current_stream_id, 1) + 1;
   atomic_store(&session->llm_streaming_active, true);

   ws_response_t resp = { .session = session,
                          .type = WS_RESP_STREAM_START,
                          .stream = {
                              .stream_id = sid,
                              .text = "",
                          } };

   queue_response(&resp);
   OLOG_INFO("Satellite: Stream start id=%u for session %u (satellite %s)", sid,
             session->session_id, session->identity.name);
}

void satellite_send_stream_end(session_t *session, const char *reason) {
   if (!session || session->type != SESSION_TYPE_DAP2) {
      return;
   }

   atomic_store(&session->llm_streaming_active, false);

   ws_response_t resp = { .session = session,
                          .type = WS_RESP_STREAM_END,
                          .stream = {
                              .stream_id = session->current_stream_id,
                          } };

   const char *r = reason ? reason : "complete";
   safe_strscpy(resp.stream.text, r);

   queue_response(&resp);
   OLOG_INFO("Satellite: Stream end id=%u reason=%s for session %u", session->current_stream_id, r,
             session->session_id);
}

void satellite_send_error(session_t *session, const char *code, const char *message) {
   if (!session || session->type != SESSION_TYPE_DAP2) {
      return;
   }

   ws_response_t resp = { .session = session,
                          .type = WS_RESP_ERROR,
                          .error = {
                              .code = strdup(code ? code : "UNKNOWN"),
                              .message = strdup(message ? message : "Unknown error"),
                          } };

   /* queue_response() takes ownership of the response strings (freed by free_response) */
   // NOLINTNEXTLINE(clang-analyzer-unix.Malloc)
   if (!resp.error.code || !resp.error.message) {
      free(resp.error.code);
      free(resp.error.message);
      OLOG_ERROR("Satellite: Failed to allocate error response");
      return;
   }

   queue_response(&resp);
}

void satellite_send_state(session_t *session, const char *state) {
   if (!session || session->type != SESSION_TYPE_DAP2 || !state) {
      return;
   }

   ws_response_t resp = { .session = session,
                          .type = WS_RESP_STATE,
                          .state = {
                              .state = strdup(state),
                              .detail = NULL,
                              .tools_json = NULL,
                          } };

   if (!resp.state.state) {
      OLOG_ERROR("Satellite: Failed to allocate state response");
      return;
   }

   /* queue_response() takes ownership of the response strings (freed by free_response) */
   // NOLINTNEXTLINE(clang-analyzer-unix.Malloc)
   queue_response(&resp);
}

/* =============================================================================
 * Satellite Worker Thread
 *
 * Processes text queries from satellites through LLM.
 * Uses the same streaming infrastructure as WebUI (webui_send_stream_*).
 * ============================================================================= */

typedef struct {
   session_t *session;
   char *text;
   unsigned int request_gen;
} satellite_work_t;

static void *satellite_worker_thread(void *arg) {
   satellite_work_t *work = (satellite_work_t *)arg;
   session_t *session = work->session;
   char *text = work->text;
   unsigned int expected_gen = work->request_gen;
   char *response = NULL;

   /* The Tier-1/Tier-2 client keys its response_complete flag ONLY on a
    * stream_end (or a satellite_response transcript) — never on state=idle or
    * error (see dawn_satellite ws_client.c).  So every exit that OWNS this turn's
    * outcome must emit exactly one terminal stream_end, or the satellite spins in
    * VOICE_STATE_WAITING until its 50s response timeout.  A superseded exit is the
    * one exception: its successor worker owns the terminal, so it stays silent
    * (and if that successor fails to spawn, handle_satellite_query's
    * satellite_reject_query still releases the client — so the hand-off is safe).
    * This flag records "the client contract is satisfied" for both cases and lets
    * the cleanup safety net release any future path that forgets. */
   bool terminal_sent = false;
   bool turn_begun = false;

   /* Worker count already incremented in handle_satellite_query before it was queued */

   /* Check if session is still valid or if this request was superseded.  Either
    * way this worker owes no terminal frame: a disconnected session has no client
    * to release, and a superseding query's successor worker will send it. */
   if (!session || REQUEST_SUPERSEDED(session, expected_gen)) {
      OLOG_INFO("Satellite: Session disconnected or request superseded, aborting");
      terminal_sent = true;
      goto cleanup;
   }

   /* Cross-device dedup: if the local mic or another satellite already produced
    * a command event within the window, this one is a duplicate of the same
    * spoken utterance — drop it and return to idle. */
   if (utterance_dedup_check(session->session_id)) {
      OLOG_INFO("Satellite: Dedup suppressed duplicate utterance from %s (len=%zu)",
                session->identity.name, strlen(text));
      /* The satellite sits in VOICE_STATE_WAITING until a stream_end fires its
       * response_complete flag; a bare "idle" state only bumps its activity
       * timer, so it would spin until the 50s response timeout.  Send stream_end
       * (empty response = nothing spoken) to release it immediately. */
      satellite_send_stream_end(session, "complete");
      terminal_sent = true;
      satellite_send_state(session, "idle");
      goto cleanup;
   }

   OLOG_INFO("Satellite: Processing query from %s (len=%zu)", session->identity.name, strlen(text));

   /* Send "thinking" state with detail */
   webui_send_state_with_detail(session, "thinking", "Processing your request...");

   /* A turn, like every surface's: the history it runs on has one writer, and
    * the turn queue runs one at a time.  A satellite session has no
    * conversation of its own; the turn runs on its live history. */
   session_turn_begin(session, 0, (int)session->metrics.user_id);
   turn_begun = true;

   /* An LLM that can't run refuses the query before it's added: the reason is
    * the reply (spoken by the satellite, or by the server for one without TTS). */
   bool needs_server_tts = !session_capabilities(session).local_tts;
   char refusal[LLM_SELECTION_REASON_MAX];
   if (session_turn_selection_problem(session, refusal, sizeof(refusal)) != 0) {
      OLOG_WARNING("Satellite: query from %s refused: %s", session->identity.name, refusal);
      if (needs_server_tts) {
         webui_sentence_audio_callback(refusal, session);
      }
      satellite_send_response(session, refusal);
      terminal_sent = true;
      satellite_send_state(session, "idle");
      goto cleanup;
   }

   /* Add user message to history */
   session_add_turn_message(session, "user", text);

   /* Phase 1e: per-turn focus injection.  Synchronous; runs on this
    * satellite_worker_thread (started by the turn queue from
    * handle_satellite_query — NEVER on the lws service thread). */
   session_dispatch_user_turn(session, text);

   /* Call LLM with TTS callback for Tier 2 satellites (server-side TTS).
    * Tier 1 satellites have local TTS and only need the text response, but
    * Tier 2 devices need the daemon to synthesize speech and send PCM audio. */
   response = session_llm_call_with_tts_no_add(session, text,
                                               needs_server_tts ? webui_sentence_audio_callback
                                                                : NULL,
                                               needs_server_tts ? session : NULL);

   /* No reply (failed, empty, stopped or superseded): the tool changes no
    * model answered go back.  A superseding query waits in the turn queue
    * until this turn ends, so they're this turn's. */
   if (!response || !response[0]) {
      (void)session_prefix_take_back_changes(session);
   }

   /* Check if request was superseded during LLM call.  A superseding query has
    * already spawned a successor worker that will emit the terminal frame, so
    * this worker stays SILENT — sending stream_end here would release the client
    * before the successor's real reply.  Mark the contract satisfied so the
    * cleanup safety net does not fire. */
   if (REQUEST_SUPERSEDED(session, expected_gen)) {
      OLOG_INFO("Satellite: Request superseded during LLM call");
      terminal_sent = true;
      goto cleanup;
   }

   /* A failed or wordless turn: the model is told at the next question (no
    * row: a satellite's exchange is saved with its voice conversation).  Does
    * nothing when finalize found no failure. */
   (void)session_turn_mark_failed(session);

   if (!response) {
      satellite_send_error(session, "LLM_ERROR", "Failed to get response from AI");
      satellite_send_stream_end(session, "error");
      terminal_sent = true;
      satellite_send_state(session, "idle");
      goto cleanup;
   }

   if (REQUEST_SUPERSEDED(session, expected_gen)) {
      terminal_sent = true; /* successor owns the terminal frame (see above) */
      goto cleanup;
   }

   /* Response is already canonical clean text (finalized centrally in
    * llm_call_finalize) — no per-seam strip needed. */

   /* Terminate the turn.  Unconditional (not gated on llm_streaming_active): a
    * non-streaming reply produces no stream to close, but the client still needs
    * a stream_end to release its response_complete flag. */
   satellite_send_stream_end(session, "complete");
   terminal_sent = true;

   /* Return to idle state */
   satellite_send_state(session, "idle");

   /* Mark interaction complete for conversation idle timeout tracking */
   session_update_interaction_complete(session);

cleanup:
   if (turn_begun) {
      session_turn_end(session);
   }
   /* Safety net: any exit that did not already send a terminal frame (e.g. the
    * early superseded/disconnected check above) must still release the client. */
   if (session && !terminal_sent) {
      satellite_send_stream_end(session, "error");
   }
   if (session)
      session_release(session);
   free(response);
   free(text);
   free(work);
   atomic_fetch_sub(&g_active_satellite_workers, 1);
   return NULL;
}

/* =============================================================================
 * Turn-queue integration: one satellite query runs at a time per session, like
 * every other surface's turns, so two never share the session's history.  A new
 * query still supersedes an older one (request_generation): the running one is
 * cancelled, and one still queued exits without answering when it starts.
 * ============================================================================= */

/* Drop a queued query a newer one supersedes: silently, since the newer
 * query owns the client's terminal frame. */
static void satellite_turn_discard(void *arg) {
   satellite_work_t *work = (satellite_work_t *)arg;
   if (!work) {
      return;
   }
   if (work->session) {
      session_release(work->session);
   }
   free(work->text);
   free(work);
   atomic_fetch_sub(&g_active_satellite_workers, 1);
}

/* free_work closure: drop a query WITHOUT running it (purge), releasing the
 * client, which waits for a terminal frame. */
static void satellite_turn_free(void *arg) {
   satellite_work_t *work = (satellite_work_t *)arg;
   if (!work) {
      return;
   }
   if (work->session) {
      satellite_send_stream_end(work->session, "error");
      session_release(work->session);
   }
   free(work->text);
   free(work);
   atomic_fetch_sub(&g_active_satellite_workers, 1);
}

static void *satellite_turn_entry(void *arg) {
   satellite_work_t *work = (satellite_work_t *)arg;
   const uint32_t sid = work->session ? work->session->session_id : 0;
   if (work->session && atomic_load(&work->session->being_destroyed)) {
      /* Torn down after this query was dequeued: teardown's cancel stands. */
      satellite_turn_free(work);
      turn_queue_turn_done(sid);
      return NULL;
   }
   if (work->session) {
      /* A cancel aimed at the query before this one (it superseded it) must
       * not stop this one. */
      atomic_store(&work->session->cancel_requested, false);
      if (atomic_load(&work->session->being_destroyed)) {
         /* Teardown began between the check above and the clear: its cancel
          * stands. */
         atomic_store(&work->session->cancel_requested, true);
         satellite_turn_free(work);
         turn_queue_turn_done(sid);
         return NULL;
      }
   }
   satellite_worker_thread(work); /* frees work, releases the session */
   turn_queue_turn_done(sid);     /* start the next queued query, if any */
   return NULL;
}

/* spawn closure: start the worker for a dequeued query. */
static void satellite_turn_spawn(void *arg) {
   pthread_t thread;
   pthread_attr_t attr;
   pthread_attr_init(&attr);
   pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
   /* 512KB stack: the worker does the HTTP LLM call, tool execution (memory
    * search has ~30KB stack arrays) and string processing. */
   pthread_attr_setstacksize(&attr, 512 * 1024);
   int ret = pthread_create(&thread, &attr, satellite_turn_entry, arg);
   pthread_attr_destroy(&attr);
   if (ret != 0) {
      satellite_work_t *work = (satellite_work_t *)arg;
      const uint32_t sid = work->session ? work->session->session_id : 0;
      OLOG_ERROR("Satellite: failed to start a query worker (%d); dropping the query", ret);
      satellite_turn_free(work);
      turn_queue_turn_done(sid);
   }
}

/* =============================================================================
 * Message Handlers
 * ============================================================================= */

void handle_satellite_register(ws_connection_t *conn, struct json_object *payload) {
   if (!conn || !payload) {
      OLOG_WARNING("Satellite: Invalid register request");
      return;
   }

   /* Rate limiting check - prevent DoS via registration spam */
   if (is_rate_limited(conn->client_ip)) {
      send_error_impl(conn->wsi, "RATE_LIMITED",
                      "Too many registration attempts. Try again in 60 seconds.");
      return;
   }

   /* Extract registration fields */
   struct json_object *uuid_obj, *name_obj, *location_obj, *tier_obj, *caps_obj;

   if (!json_object_object_get_ex(payload, "uuid", &uuid_obj)) {
      send_error_impl(conn->wsi, "INVALID_MESSAGE", "Missing 'uuid' in satellite_register");
      return;
   }

   const char *uuid = json_object_get_string(uuid_obj);
   if (!uuid || strlen(uuid) != 36) {
      send_error_impl(conn->wsi, "INVALID_MESSAGE", "Invalid UUID format");
      return;
   }

   /* Validate UUID format: 8-4-4-4-12 hex pattern (xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx) */
   {
      static const int dash_pos[] = { 8, 13, 18, 23 };
      bool valid = true;
      for (int i = 0; i < 36 && valid; i++) {
         if (i == dash_pos[0] || i == dash_pos[1] || i == dash_pos[2] || i == dash_pos[3]) {
            valid = (uuid[i] == '-');
         } else {
            char c = uuid[i];
            valid = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
         }
      }
      if (!valid) {
         send_error_impl(conn->wsi, "INVALID_MESSAGE", "UUID must be hex with dashes (8-4-4-4-12)");
         return;
      }
   }

   /* The reserved Local Device id is the daemon's own mic and speaker: a remote
    * client registering as it would take over its owner and room. */
   if (satellite_is_local_pseudo(uuid)) {
      OLOG_WARNING("Satellite: refused registration as the reserved Local Device id from %s",
                   conn->client_ip);
      send_error_impl(conn->wsi, "INVALID_MESSAGE",
                      "That UUID is reserved for the local device; use the satellite's own UUID");
      return;
   }

   /* Validate registration key if daemon has one configured */
   {
      const secrets_config_t *secrets = config_get_secrets();
      if (secrets && secrets->satellite_registration_key[0]) {
         struct json_object *key_obj;
         const char *provided_key = NULL;
         if (json_object_object_get_ex(payload, "registration_key", &key_obj)) {
            provided_key = json_object_get_string(key_obj);
         }

         if (!provided_key || provided_key[0] == '\0') {
            OLOG_WARNING("Satellite: Registration rejected — no key provided (uuid=%s)", uuid);
            send_error_impl(conn->wsi, "registration_key_required",
                            "Server requires a registration key. "
                            "Set registration_key in satellite config.");
            return;
         }

         size_t key_len = strlen(secrets->satellite_registration_key);
         if (strlen(provided_key) != key_len ||
             sodium_memcmp(provided_key, secrets->satellite_registration_key, key_len) != 0) {
            OLOG_WARNING("Satellite: Registration rejected — invalid key (uuid=%s)", uuid);
            send_error_impl(conn->wsi, "invalid_registration_key",
                            "Registration key does not match. "
                            "Check satellite_registration_key in secrets.toml.");
            return;
         }
      }
   }

   /* Optional fields with defaults (null-check for non-string JSON types) */
   const char *name = "Satellite";
   if (json_object_object_get_ex(payload, "name", &name_obj)) {
      const char *n = json_object_get_string(name_obj);
      if (n)
         name = n;
   }

   const char *location = "";
   if (json_object_object_get_ex(payload, "location", &location_obj)) {
      const char *l = json_object_get_string(location_obj);
      if (l)
         location = l;
   }

   int tier = 1; /* Default to Tier 1 */
   if (json_object_object_get_ex(payload, "tier", &tier_obj)) {
      tier = json_object_get_int(tier_obj);
   }

   if (tier != 1 && tier != 2) {
      send_error_impl(conn->wsi, "INVALID_MESSAGE", "Invalid tier (must be 1 or 2)");
      return;
   }

   /* Parse capabilities (defaults match Tier 1: local ASR + TTS; firmware that
    * doesn't say whether it plays music predates the flag, and played it) */
   dap2_capabilities_t caps = { .local_asr = true,
                                .local_tts = true,
                                .wake_word = true,
                                .music = true };
   if (json_object_object_get_ex(payload, "capabilities", &caps_obj)) {
      struct json_object *asr_obj, *tts_obj, *ww_obj;
      if (json_object_object_get_ex(caps_obj, "local_asr", &asr_obj)) {
         caps.local_asr = json_object_get_boolean(asr_obj);
      }
      if (json_object_object_get_ex(caps_obj, "local_tts", &tts_obj)) {
         caps.local_tts = json_object_get_boolean(tts_obj);
      }
      if (json_object_object_get_ex(caps_obj, "wake_word", &ww_obj)) {
         caps.wake_word = json_object_get_boolean(ww_obj);
      }
      struct json_object *ota_obj;
      if (json_object_object_get_ex(caps_obj, "ota", &ota_obj)) {
         caps.ota = json_object_get_boolean(ota_obj);
      }
      struct json_object *music_obj;
      if (json_object_object_get_ex(caps_obj, "music", &music_obj)) {
         caps.music = json_object_get_boolean(music_obj);
      }
   }

   /* Firmware version (optional — legacy firmware omits it).  Recorded in
    * ota_device_state for fleet visibility and the OTA register-time finalize
    * check (Phase 2).  See docs/OTA_DESIGN.md §1. */
   /* Satellite-supplied firmware version; width-clamped at the DB chokepoint
    * (ota_db_report_version) before it's persisted. */
   const char *firmware_version = "";
   struct json_object *fw_obj;
   if (json_object_object_get_ex(payload, "firmware_version", &fw_obj)) {
      const char *fw = json_object_get_string(fw_obj);
      if (fw)
         firmware_version = fw;
   }

   /* Validate tier matches declared capabilities to prevent resource abuse.
    * Tier 2 relies on server-side ASR+TTS, so must NOT claim local capabilities. */
   if (tier == 2 && (caps.local_asr || caps.local_tts)) {
      OLOG_WARNING("Satellite: Tier 2 registration rejected — claims local_asr=%d local_tts=%d",
                   caps.local_asr, caps.local_tts);
      send_error_impl(conn->wsi, "INVALID_MESSAGE",
                      "Tier 2 satellites must not declare local_asr or local_tts");
      return;
   }

   /* Check for reconnect_secret (provided during reconnection attempts) */
   const char *reconnect_secret = "";
   struct json_object *secret_obj;
   if (json_object_object_get_ex(payload, "reconnect_secret", &secret_obj)) {
      const char *s = json_object_get_string(secret_obj);
      if (s)
         reconnect_secret = s;
   }

   /* Build identity */
   dap2_identity_t identity;
   memset(&identity, 0, sizeof(identity));
   safe_strscpy(identity.uuid, uuid);
   safe_strscpy(identity.name, name);
   safe_strscpy(identity.location, location);

   /* Sanitize name/location to [a-zA-Z0-9 _.\-].  These fields surface in
    * the WebUI scheduler panel and other client-rendered surfaces; anything
    * outside this allowlist (notably HTML metachars `<>&"'/`) would be an XSS
    * vector if a satellite were compromised.  Allowlist also matches the
    * operational intent — these are short device labels like "kitchen". */
   for (char *p = identity.name; *p; p++) {
      unsigned char c = (unsigned char)*p;
      bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                c == ' ' || c == '_' || c == '.' || c == '-';
      if (!ok)
         *p = '_';
   }
   for (char *p = identity.location; *p; p++) {
      unsigned char c = (unsigned char)*p;
      bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                c == ' ' || c == '_' || c == '.' || c == '-';
      if (!ok)
         *p = '_';
   }

   /* Include reconnect_secret if client provided one (for session reclamation) */
   if (reconnect_secret && reconnect_secret[0]) {
      safe_strscpy(identity.reconnect_secret, reconnect_secret);
   }

   /* Create or reconnect session */
   dap2_tier_t dap2_tier = (tier == 1) ? DAP2_TIER_1 : DAP2_TIER_2;
   session_t *session = session_create_dap2(-1, /* No raw socket, using WebSocket */
                                            dap2_tier, &identity, &caps);

   if (!session) {
      send_error_impl(conn->wsi, "SESSION_ERROR", "Failed to create satellite session");
      return;
   }

   /* Attach session to WebSocket connection */
   conn->session = session;
   session->client_data = conn;

   /* Tier 2 satellites rely on server-side TTS — enable audio output.
    * Tier 1 does local TTS so leave tts_enabled at its default (false). */
   if (tier == 2) {
      conn->tts_enabled = true;
   }

   /* Look up persistent satellite mapping and apply user assignment */
   if (auth_db_is_ready()) {
      satellite_mapping_t mapping;
      int db_rc = satellite_db_get(uuid, &mapping);

      if (db_rc == AUTH_DB_SUCCESS) {
         /* Existing mapping found */
         if (!mapping.enabled) {
            OLOG_WARNING("Satellite: Disabled satellite rejected (uuid=%s)", uuid);
            send_error_impl(conn->wsi, "SATELLITE_DISABLED",
                            "This satellite has been disabled by an administrator.");
            session_destroy(session->session_id);
            conn->session = NULL;
            return;
         }

         conn->auth_user_id = mapping.user_id;
         if (satellite_owner_changes(session, mapping.user_id)) {
            /* Queued behind any running query, which finishes as the user it
             * began as; it saves that user's conversation, then applies this
             * mapping (below, otherwise). */
            satellite_queue_remap(session, mapping.user_id);
         } else {
            satellite_apply_mapping(session, mapping.user_id);
         }
         if (mapping.user_id > 0) {
            OLOG_INFO("Satellite: Applied user mapping user_id=%d for %s (%s)", mapping.user_id,
                      identity.name, uuid);
         }

         /* Sync name/location if changed on satellite side (already sanitized above) */
         if (strcmp(mapping.name, identity.name) != 0 ||
             strcmp(mapping.location, identity.location) != 0) {
            satellite_mapping_t updated = mapping;
            safe_strscpy(updated.name, identity.name);
            safe_strscpy(updated.location, identity.location);
            updated.last_seen = time(NULL);
            satellite_db_upsert(&updated);
         } else {
            satellite_db_update_last_seen(uuid);
         }
      } else if (db_rc == AUTH_DB_NOT_FOUND) {
         /* First-time registration — create mapping with user_id=0 */
         satellite_mapping_t new_mapping;
         memset(&new_mapping, 0, sizeof(new_mapping));
         safe_strscpy(new_mapping.uuid, uuid);
         safe_strscpy(new_mapping.name, identity.name);
         safe_strscpy(new_mapping.location, identity.location);
         new_mapping.tier = tier;
         new_mapping.enabled = true;
         new_mapping.created_at = time(NULL);
         new_mapping.last_seen = new_mapping.created_at;

         satellite_db_upsert(&new_mapping);

         OLOG_INFO("Satellite: Auto-registered new satellite %s (%s)", identity.name, uuid);
      }

      /* Record the reported firmware version (lazily creates the OTA state row).
       * Separate write from the mapping upsert above — ota_device_state has no FK
       * to satellite_mappings and the version is advisory, so a torn write across
       * a crash is self-healing on the next registration. */
      ota_db_report_version(uuid, firmware_version);

      /* Server-owned OTA commit: if this device just came back reporting the
       * version we pushed, mark the update successful (a device must prove the
       * new image runs by reconnecting on it — it never self-declares success). */
      ota_finalize_on_register(uuid, firmware_version);
   }

   /* Get reconnect secret for client to save */
   char *session_secret = session_get_reconnect_secret(session);

   OLOG_INFO("Satellite: Registered '%s' (%s) tier=%d location='%s' fw=%s session=%u user=%d",
             identity.name, identity.uuid, tier, identity.location,
             firmware_version[0] ? firmware_version : "?", session->session_id, conn->auth_user_id);

   /* Send registration acknowledgment with reconnect secret
    * SECURITY: Client MUST save this secret and provide it on reconnection.
    * Without the correct secret, reconnection attempts create new sessions. */
   struct json_object *response = json_object_new_object();
   json_object_object_add(response, "type", json_object_new_string("satellite_register_ack"));

   struct json_object *resp_payload = json_object_new_object();
   json_object_object_add(resp_payload, "success", json_object_new_boolean(1));
   json_object_object_add(resp_payload, "session_id", json_object_new_int(session->session_id));

   /* Include reconnect_secret for secure session reclamation */
   if (session_secret) {
      json_object_object_add(resp_payload, "reconnect_secret",
                             json_object_new_string(session_secret));
      free(session_secret);
   }

   /* Generate session token for music WebSocket auth (same pattern as WebUI init).
    * Satellites need this to authenticate to the music streaming port (main_port + 1). */
   char music_token[WEBUI_SESSION_TOKEN_LEN];
   if (generate_session_token(music_token) == 0) {
      register_token(music_token, session->session_id);
      safe_strscpy(conn->session_token, music_token);
      json_object_object_add(resp_payload, "session_token", json_object_new_string(music_token));
   }

   json_object_object_add(resp_payload, "message",
                          json_object_new_string("Satellite registered successfully"));

   json_object_object_add(response, "payload", resp_payload);
   send_json_response(conn, response);
   json_object_put(response);
}

/* Reject a satellite query AND release the waiting client.  The client keys its
 * response_complete flag only on stream_end/transcript, never on an error frame,
 * so a bare error here hangs it until the 50s response timeout.  Worse: if this
 * query already bumped request_generation, the superseded predecessor worker
 * stays silent (it expects THIS successor to send the terminal) — but a failed
 * spawn means no successor runs.  Every post-registration failure therefore emits
 * a terminal stream_end so the querying client is always released and the
 * "successor owns the terminal" contract in satellite_worker_thread holds.
 * Use only after the DAP2 registration guard (conn->session is a valid DAP2
 * session); the NOT_REGISTERED rejection stays a plain error (no satellite to
 * release). */
static void satellite_reject_query(ws_connection_t *conn, const char *code, const char *message) {
   send_error_impl(conn->wsi, code, message);
   satellite_send_stream_end(conn->session, "error");
}

void handle_satellite_query(ws_connection_t *conn, struct json_object *payload) {
   if (!conn || !payload) {
      OLOG_WARNING("Satellite: Invalid query request");
      return;
   }

   /* Verify session exists and is DAP2 */
   session_t *session = conn->session;
   if (!session || session->type != SESSION_TYPE_DAP2) {
      send_error_impl(conn->wsi, "NOT_REGISTERED",
                      "Satellite must register before sending queries");
      return;
   }

   /* Extract query text */
   struct json_object *text_obj;
   if (!json_object_object_get_ex(payload, "text", &text_obj)) {
      satellite_reject_query(conn, "INVALID_MESSAGE", "Missing 'text' in satellite_query");
      return;
   }

   const char *text = json_object_get_string(text_obj);
   if (!text || strlen(text) == 0) {
      satellite_reject_query(conn, "INVALID_MESSAGE", "Empty query text");
      return;
   }

   /* Cap query length to prevent resource exhaustion (memory + LLM API cost) */
   if (strlen(text) > 8192) {
      satellite_reject_query(conn, "INVALID_MESSAGE", "Query text too long (max 8192 chars)");
      return;
   }

   /* Increment request generation (supersedes any pending request) */
   atomic_fetch_add(&session->request_generation, 1);

   /* Create work item */
   satellite_work_t *work = calloc(1, sizeof(satellite_work_t));
   if (!work) {
      satellite_reject_query(conn, "INTERNAL_ERROR", "Memory allocation failed");
      return;
   }

   session_retain(session);
   work->session = session;
   work->text = strdup(text);
   work->request_gen = session->request_generation;

   if (!work->text) {
      session_release(session);
      free(work);
      satellite_reject_query(conn, "INTERNAL_ERROR", "Memory allocation failed");
      return;
   }

   /* Only the newest query answers: drop any older one still queued before
    * claiming a slot, so one satellite holds at most two (running + queued). */
   (void)turn_queue_discard_queued(session->session_id, satellite_turn_free,
                                   satellite_turn_discard);

   /* Atomically claim a worker slot (prevents TOCTOU race on the limit check) */
   int prev = atomic_fetch_add(&g_active_satellite_workers, 1);
   if (prev >= MAX_SATELLITE_WORKERS) {
      atomic_fetch_sub(&g_active_satellite_workers, 1);
      OLOG_WARNING("Satellite: Worker limit reached (%d), rejecting query from %s",
                   MAX_SATELLITE_WORKERS, session->identity.name);
      satellite_reject_query(conn, "BUSY", "Server busy processing other requests");
      session_release(session);
      free(work->text);
      free(work);
      return;
   }

   /* This query supersedes any still running: stop it rather than let it finish
    * an answer no one will hear.  Queued behind it, this one starts when it
    * ends (the queue serializes the session's turns). */
   session_cancel_turn(session);
   const int qrc = turn_queue_enqueue(session->session_id, TURN_SOURCE_USER, work,
                                      satellite_turn_spawn, satellite_turn_free);
   if (qrc != TURN_QUEUE_OK) {
      atomic_fetch_sub(&g_active_satellite_workers, 1);
      OLOG_WARNING("Satellite: could not queue a query from %s (%d)", session->identity.name, qrc);
      session_release(session);
      free(work->text);
      free(work);
      satellite_reject_query(conn, qrc == TURN_QUEUE_FULL ? "BUSY" : "INTERNAL_ERROR",
                             qrc == TURN_QUEUE_FULL ? "Too many queries queued; try again"
                                                    : "Failed to start processing");
      return;
   }

   OLOG_INFO("Satellite: Query queued for %s: %.50s%s", session->identity.name, text,
             strlen(text) > 50 ? "..." : "");
}

/*
 * Shared app-level pong emitter for every WebSocket client type (browser and
 * DAP2 satellite).  Builds a uniform pong frame — {type, payload:{seq?,
 * server_time_ms}} — echoing the request's `seq` when present so the client can
 * correlate and discard stale replies, and stamping server_time_ms (epoch ms)
 * for RTT / clock-skew display.
 *
 * The liveness GATE is deliberately NOT here: it differs by client type
 * (conn->is_satellite for a device-registered satellite vs. conn_require_auth()
 * for a user-authenticated browser) and belongs at the dispatch site.  Callers
 * must only reach this after their own gate has passed.
 *
 * Side-effect-free beyond touching the session: no DB, no LLM, no broadcast —
 * safe to run on the lws service thread at the client's ~10s heartbeat cadence.
 *
 * @param conn        Connection to reply on
 * @param pong_type   Response "type" string ("pong" for browsers, "satellite_pong")
 * @param req_payload The inbound message's "payload" object, or NULL
 */
void webui_send_pong(ws_connection_t *conn,
                     const char *pong_type,
                     struct json_object *req_payload,
                     time_t expires_at) {
   if (!conn || !pong_type) {
      return;
   }

   struct json_object *response = json_object_new_object();
   json_object_object_add(response, "type", json_object_new_string(pong_type));

   struct json_object *out = json_object_new_object();
   struct json_object *seq;
   if (req_payload && json_object_object_get_ex(req_payload, "seq", &seq)) {
      /* Echo seq verbatim.  json_object_get bumps the refcount so the inbound
       * message tree remains owned by the dispatch caller. */
      json_object_object_add(out, "seq", json_object_get(seq));
   }
   struct timespec now;
   clock_gettime(CLOCK_REALTIME, &now);
   json_object_object_add(out, "server_time_ms",
                          json_object_new_int64((int64_t)now.tv_sec * 1000 +
                                                now.tv_nsec / 1000000));
   if (expires_at > 0) {
      json_object_object_add(out, "expires_at", json_object_new_int64((int64_t)expires_at));
   }
   json_object_object_add(response, "payload", out);

   /* Deliver the pong DIRECTLY to this connection's socket — NOT via
    * send_json_response(), which routes through session->client_data.  A pong must
    * reach the exact connection that pinged: if this connection is not the current
    * client_data owner (a superseded/detached tab), routing via client_data would
    * send its pong to the OWNER's socket, so it would see silence and its watchdog
    * would false-fire — the reconnect-storm D1.  Safe: this runs on the lws service
    * thread (ping dispatch). */
   const char *pong_json = json_object_to_json_string(response);
   if (pong_json && conn->wsi) {
      send_json_message(conn->wsi, pong_json);
   }
   json_object_put(response);

   /* Touch the session so a live-but-idle client keeps its last_activity fresh
    * (see session_cleanup_expired()): an open dashboard pinging every ~10s never
    * idle-expires, while a vanished one stops pinging, goes stale, and is reaped
    * on the normal idle path. */
   if (conn->session) {
      session_touch(conn->session);
   }
}

void handle_satellite_ping(ws_connection_t *conn) {
   /* Gate already applied at dispatch (conn->is_satellite).  Satellites send no
    * seq today; the uniform pong shape stays forward-compatible if they add one. */
   webui_send_pong(conn, "satellite_pong", NULL, 0);
}

/* =============================================================================
 * Volume Tool Integration (called from volume_tool.c via session routing)
 * ============================================================================= */

void handle_satellite_volume_state(ws_connection_t *conn, struct json_object *payload) {
   if (!conn || !conn->is_satellite) {
      OLOG_WARNING("Satellite: volume_state rejected (not a satellite connection)");
      return;
   }

   struct json_object *level_obj;
   if (!json_object_object_get_ex(payload, "level", &level_obj)) {
      OLOG_WARNING("Satellite: volume_state missing 'level'");
      return;
   }

   int level = json_object_get_int(level_obj);
   if (level < 0)
      level = 0;
   if (level > 100)
      level = 100;

   conn->volume = (float)level / 100.0f;
   OLOG_INFO("Satellite: Volume state updated to %d%% for %s", level,
             conn->session ? conn->session->identity.name : "(unknown)");
}

char *satellite_volume_execute_tool(ws_connection_t *conn,
                                    const char *action,
                                    const char *value,
                                    int *should_respond) {
   *should_respond = 1;

   if (strcmp(action, "get") == 0) {
      char *result = malloc(64);
      if (result)
         snprintf(result, 64, "Volume is at %.0f%%", conn->volume * 100.0f);
      return result;
   }

   /* Action: set */
   if (!value || !*value) {
      return strdup("Error: 'level' parameter is required for 'set' action.");
   }

   float vol = parse_volume_level(value);
   if (vol < 0.0f) {
      char *result = malloc(128);
      if (result)
         snprintf(result, 128, "Invalid volume level '%s'. Use a number 0-100.", value);
      return result;
   }

   conn->volume = vol;
   int level_int = (int)(vol * 100.0f + 0.5f);

   /* Send volume_set command to satellite via response queue */
   struct json_object *msg = json_object_new_object();
   json_object_object_add(msg, "type", json_object_new_string("volume_set"));
   struct json_object *payload = json_object_new_object();
   json_object_object_add(payload, "level", json_object_new_int(level_int));
   json_object_object_add(msg, "payload", payload);

   const char *json_str = json_object_to_json_string(msg);
   char *json_copy = strdup(json_str);
   json_object_put(msg);

   /* Read once: the connection's close may clear it meanwhile */
   session_t *session = conn_get_session(conn);
   if (json_copy && session) {
      ws_response_t resp = { .session = session,
                             .type = WS_RESP_MUSIC_STATE,
                             .music_json = { .json = json_copy } };
      queue_response(&resp);
   } else {
      free(json_copy);
   }

   /* queue_response() takes ownership of the response strings (freed by free_response) */
   // NOLINTNEXTLINE(clang-analyzer-unix.Malloc)
   OLOG_INFO("Satellite: Volume set to %d%% for %s", level_int,
             session ? session->identity.name : "(unknown)");

   char *result = malloc(64);
   if (result)
      snprintf(result, 64, "Volume set to %d%%", level_int);
   return result;
}
