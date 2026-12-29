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
 * Session manager — LLM call orchestration.
 *
 * Owns the three public LLM entry points used by every caller that needs to
 * run a turn through the LLM (session_llm_call,
 * session_llm_call_with_tts, session_llm_call_with_tts_no_add),
 * the three static helpers that share their setup/teardown contract
 * (llm_call_prepare / llm_call_cleanup / llm_call_finalize), and the two
 * sentence-buffer streaming callbacks (combined_sentence_callback /
 * combined_chunk_callback).
 *
 * Split out of session_manager.c so that file can stay under the size
 * limits in CLAUDE.md.  Uses only the public session_t API plus the LLM,
 * WebUI, and sentence-buffer interfaces — no file-static state from
 * session_manager.c is referenced here.
 */

#include <json-c/json.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "core/llm_response_finalize.h"
#include "core/session_manager.h"
#include "core/session_prefix.h"
#include "core/session_stop.h"
#include "llm/llm_context.h"
#include "llm/llm_interface.h"
#include "llm/llm_tool_loop.h"
#include "llm/llm_turn_blocks.h"
#include "logging.h"
#include "tools/time_utils.h"
#include "utils/sentence_buffer.h"
#include "utils/string_utils.h"
#ifdef ENABLE_WEBUI
#include "webui/webui_server.h"
#endif

/* =============================================================================
 * Streaming chunk callback
 *
 * Sends text to WebUI for real-time display (webui_send_stream_delta() strips
 * the <cited> tag and starts the stream).  Tracks timing metrics
 * for TTFT and token-rate visualization.  Used by session_llm_call() and
 * session_llm_call_with_tts_no_add() — the paths that don't run
 * through the sentence-buffer (TTS) layer.
 * ============================================================================= */

static void session_text_chunk_callback(const char *chunk, void *userdata) {
   session_t *session = (session_t *)userdata;

   /* Early exit if client disconnected */
   if (!session || session->disconnected) {
      return;
   }

   /* Chunks are accumulated by the streaming layer (llm_streaming.c)
    * and also sent to WebSocket/satellite for real-time display */
#ifdef ENABLE_WEBUI
   /* SESSION_TYPE_JOB is included so a background job STREAMS to browsers viewing
    * its conversation: the send functions fan out by conversation_id (a job's own
    * session has no fd).  Browser metrics below stay WEBUI-only. */
   if ((session->type == SESSION_TYPE_WEBUI || session->type == SESSION_TYPE_DAP2 ||
        session->type == SESSION_TYPE_JOB) &&
       chunk && chunk[0] != '\0') {
      uint64_t now_ms = get_time_ms();

      /* Track timing for first token (TTFT) — based on LLM output, not filtering */
      if (session->first_token_ms == 0) {
         session->first_token_ms = now_ms;
      }

      /* Track token count and timing for rate calculation */
      session->stream_token_count++;
      session->last_token_ms = now_ms;

      /* Calculate metrics (WebSocket only — satellites don't need browser metrics) */
      if (session->type == SESSION_TYPE_WEBUI) {
         int ttft_ms = 0;
         float token_rate = 0.0f;

         if (session->stream_start_ms > 0) {
            ttft_ms = (int)(session->first_token_ms - session->stream_start_ms);

            /* Calculate tokens per second based on elapsed time since first token */
            uint64_t streaming_duration_ms = now_ms - session->first_token_ms;
            if (streaming_duration_ms > 0 && session->stream_token_count > 1) {
               token_rate = (float)(session->stream_token_count - 1) * 1000.0f /
                            (float)streaming_duration_ms;
            }
         }

         /* Send metrics update periodically (every 5 tokens to avoid flooding) */
         if (session->stream_token_count % 5 == 0 || session->stream_token_count == 1) {
            webui_send_metrics_update(session, "thinking", ttft_ms, token_rate, -1);
         }
      }

      /* Send to WebUI/satellite — tag strip and stream_start handled internally */
      webui_send_stream_delta(session, chunk);
   }
#endif
}

/* =============================================================================
 * LLM Integration
 * ============================================================================= */

/**
 * @brief Context for LLM call preparation (reduces duplication)
 */
typedef struct {
   session_t *session; /* owner of history (its reference is dropped under its lock) */
   struct json_object *history;
   const char *llm_input;
   llm_resolved_config_t resolved_config;
   char model_buf[LLM_MODEL_NAME_MAX]; /* Buffer for model name (outlives stack) */
   char endpoint_buf[CONFIG_PATH_MAX]; /* Buffer for endpoint (outlives stack) */
} llm_call_ctx_t;

/* A private copy of the reply's blocks for the writer that saves it
 * (session_take_reply_blocks): the history's copy is shared from here on. */
static void keep_reply_blocks(session_t *session, struct json_object *blocks) {
   json_object_put(session->final_answer.reply_blocks);
   session->final_answer.reply_blocks = NULL;
   if (blocks && json_object_deep_copy(blocks, &session->final_answer.reply_blocks, NULL) != 0) {
      session->final_answer.reply_blocks = NULL;
   }
}

/* The turn's reply into its history, with its blocks (the model's reasoning,
 * and the answer as DAWN keeps it): the message a reload of its saved row
 * rebuilds.  @p stopped: a reply the user stopped, as far as it streamed. */
static void add_reply_to_history(session_t *session, const char *text, bool stopped) {
   struct json_object *blocks = NULL;
   if (session->final_answer.blocks) {
      blocks = stopped ? llm_turn_blocks_stopped_reply(session->final_answer.blocks, text)
                       : llm_turn_blocks_with_final_text(session->final_answer.blocks, text);
      json_object_put(session->final_answer.blocks);
      session->final_answer.blocks = NULL;
   }
   keep_reply_blocks(session, blocks);
   session_add_turn_assistant(session, text, blocks, stopped);
   json_object_put(blocks);
}

/* The reply as far as it streamed when the user pressed Stop (the tool loop
 * kept it: final_answer.stopped_text), made safe as a finished reply is, for
 * the turn's caller to save; NULL when there is none to keep: no Stop of the
 * user's (@p user_stop) cut it, or nothing is left of it.  The loop kept the
 * text only for a turn whose caller saves it.  Decided before the stream ends,
 * so the end promises the save only when one follows. */
static char *take_stopped_partial(session_t *session, bool user_stop) {
   char *raw = session->final_answer.stopped_text;
   session->final_answer.stopped_text = NULL;
   if (!raw || !user_stop) {
      free(raw);
      return NULL;
   }
   response_final_t fin;
   const int rc = llm_response_finalize(session, raw, &fin);
   free(raw);
   if (rc != SUCCESS) {
      OLOG_ERROR("Session %u: out of memory finalizing a stopped reply; dropped",
                 session->session_id);
      return NULL;
   }
   if (!*fin.text) {
      free(fin.text);
      return NULL;
   }
   return fin.text;
}

/**
 * @brief Prepare for LLM call - common setup for all LLM call variants
 *
 * @param skip_add_message If true, don't add user message to history (caller already did)
 * @return 0 on success, non-zero on failure (session disconnected, config error, etc.)
 */
static int llm_call_prepare(session_t *session,
                            const char *user_text,
                            llm_call_ctx_t *ctx,
                            bool skip_add_message) {
   memset(ctx, 0, sizeof(*ctx));

   /* Turn-start reset of the cancel-at-buzzer stash (SERVER_AUTHORITATIVE §9/G4).
    * Only a turn whose caller armed will_persist_turn stashes a reply (the WebUI
    * text worker, the WebUI voice worker incl. Tier-2 satellites, and the live
    * reinvoke), and each of them takes it whenever its dispatch returns NULL, so
    * a stash left here was never saved although its reply is in the history.
    * Freed so it can never persist onto the wrong row.  The current turn's stash,
    * if any, is written later in llm_call_finalize (one call per dispatch). */
   if (session->cancelled_final_response != NULL) {
      if (session->cancelled_final_response[0] != '\0') {
         OLOG_WARNING("Session %u: a stopped reply kept in the history was never saved; "
                      "dropping it",
                      session->session_id);
      }
      free(session->cancelled_final_response);
      session->cancelled_final_response = NULL;
   }

   /* Turn-start reset of the final-answer reasoning stash (SERVER_AUTHORITATIVE §6c-G1):
    * the tool loop writes it DURING this dispatch and the post-dispatch persist takes it,
    * so a leftover from a prior turn (a persist that never consumed it) must not attach to
    * this row.  Safe here precisely because the write is in-dispatch (after prepare) — a
    * prepare-clear cannot clobber the current turn's stash. */
   session_final_answer_clear(session);

   /* What an earlier call of this thread left in the turn result (a side
    * call's) is not this turn's. */
   llm_turn_result_reset();

   /* Turn-start reset of the per-turn cache-token trackers so an interrupted or
    * usage-less turn (Stop / wake-word barge-in / a provider that omits the usage
    * chunk) reports 0 cache tokens on its idle metrics frame rather than carrying
    * over the prior turn's figures.  A normal turn overwrites these when its usage
    * chunk is parsed, before the idle frame fires in llm_call_finalize. */
   llm_context_reset_turn_cache(session->session_id);

   /* The LLM this turn runs on, resolved before the question is added: a config
    * that can't run (no provider, or no key for the selected one) adds nothing.
    * Surfaces check first (session_turn_selection_problem); this is the backstop. */
   llm_set_last_error(LLM_ERR_NONE);
   session_llm_config_t session_config = { 0 }; /* Zero-init for safety */
   session_get_llm_config(session, &session_config);
   if (llm_resolve_config(&session_config, &ctx->resolved_config) != 0) {
      OLOG_ERROR("Session %u: the selected LLM can't run (type=%d, provider=%d)",
                 session->session_id, session_config.type, session_config.cloud_provider);
      llm_set_last_error(LLM_ERR_NOT_SELECTED);
      return 3;
   }

   // Add user message to history (unless caller already did)
   if (!skip_add_message) {
      session_add_turn_message(session, "user", user_text);
   }

   // Update activity timestamp
   session_touch(session);

   // Get conversation history
   /* The running turn's own history (see session_turn_begin), not whatever the
    * user has since opened. */
   ctx->session = session;
   ctx->history = session_get_turn_history(session);
   if (!ctx->history) {
      OLOG_ERROR("Session %u: Failed to get conversation history", session->session_id);
      return 1;
   }

   ctx->llm_input = user_text;

   // Check for cancellation before LLM call
   if (session->cancel_requested) {
      OLOG_INFO("Session %u cancelled before LLM call", session->session_id);
      return 2;
   }

   /* Copy model/endpoint to ctx buffers (resolved pointers may point to stack) */
   if (ctx->resolved_config.model && ctx->resolved_config.model[0] != '\0') {
      safe_strscpy(ctx->model_buf, ctx->resolved_config.model);
      ctx->resolved_config.model = ctx->model_buf;
   }
   if (ctx->resolved_config.endpoint && ctx->resolved_config.endpoint[0] != '\0') {
      safe_strscpy(ctx->endpoint_buf, ctx->resolved_config.endpoint);
      ctx->resolved_config.endpoint = ctx->endpoint_buf;
   }

   // Set command context for tool callbacks
   session_set_command_context(session);

   // Reset streaming state for WebSocket, satellite, and job sessions
   // (jobs stream too — see the callback above).
   if (session->type == SESSION_TYPE_WEBUI || session->type == SESSION_TYPE_DAP2 ||
       session->type == SESSION_TYPE_JOB) {
      session->stream_had_content = false;
   }

   return 0;
}

/**
 * @brief Clean up LLM call context resources
 */
static void llm_call_cleanup(llm_call_ctx_t *ctx) {
   session_set_command_context(NULL);
   if (ctx->history) {
      session_put_history(ctx->session, ctx->history);
      ctx->history = NULL;
   }
}

/**
 * @brief Finalize LLM call - handle WebSocket streaming end and add to history
 *
 * @return Response string on success, NULL on failure (takes ownership of response)
 */
static char *llm_call_finalize(session_t *session, char *response, llm_call_ctx_t *ctx) {
   /* Tools defined in a message rejected on this turn (its later requests
    * folded them): the conversation records it, with a declared boundary, so
    * its later turns fold them too, after a restart.  Same thread as the call
    * (see below). */
   if (llm_take_inline_tools_rejected()) {
      session_prefix_inline_tools_rejected(session);
   }
   /* Capture the provider's error code before any cleanup path can mutate it.
    * Used both to set a distinguishable WebUI stream-end reason and to refine
    * the failure log so transient retries-exhausted aren't conflated with
    * hard errors (auth, parse, bad request).
    *
    * INVARIANT: this function must execute on the same thread that drove the
    * LLM call.  llm_last_error() reads thread-local storage; a future
    * refactor to dispatch finalize onto a different thread would silently
    * read LLM_ERR_NONE here.  All current callers (session_llm_call,
    * session_llm_call_no_add) satisfy this. */
   int post_call_error = llm_last_error();
   /* What a Stop the user pressed leaves of the reply: the caller saves it
    * (cancelled_final_response), and it joins the history below. */
   const bool user_stop = !response && atomic_load(&session->cancel_requested) &&
                          session_turn_stopped_by_user(session);
   session->cancelled_final_response = take_stopped_partial(session, user_stop);
#ifdef ENABLE_WEBUI
   // End WebSocket streaming.  JOB is included so a viewed job's stream is
   // properly closed (webui_send_stream_end finalizes the replay ring + fans out
   // stream_end); the idle-metrics and non-streaming transcript fallback below are
   // WEBUI-only in effect (they emit non-stream frames the job fan-out drops).
   if (session->type == SESSION_TYPE_WEBUI || session->type == SESSION_TYPE_JOB) {
      // Send idle state update (rate is calculated accurately by streaming layer from usage stats)
      // Only send if we had streaming activity
      if (session->stream_token_count > 0 && session->first_token_ms > 0) {
         int ttft_ms = (int)(session->first_token_ms - session->stream_start_ms);
         // Send idle state with TTFT but rate=0 (accurate rate already sent by streaming layer)
         webui_send_metrics_update(session, "idle", ttft_ms, 0.0f, -1);
      }

      if (session->llm_streaming_active) {
         const char *reason;
         if (response) {
            reason = "complete";
         } else if (user_stop) {
            reason = "stopped"; /* promises a save only with a reply kept */
         } else if (llm_error_is_transient(post_call_error)) {
            reason = "transient_error";
         } else {
            reason = "error";
         }
         webui_send_stream_end(session, reason);
      }
      // Fallback for non-streaming LLMs
      if (response && !session->stream_had_content) {
         if (*response) {
            OLOG_INFO("Session %u: LLM didn't stream, sending full transcript",
                      session->session_id);
            /* Server-authoritative (SERVER_AUTHORITATIVE §7/§13 G3): a non-streaming
             * turn delivers via transcript, not stream_end, so it carries no
             * will_persist.  When the persist-owning caller armed will_persist_turn
             * (Phase 1: the reinvoke worker persists server-side unconditionally),
             * stamp server_saved so the browser stands down — otherwise it client-
             * saves a row the server also writes (duplicate).  server_saved here is a
             * pre-write PROMISE, same intent as will_persist; the client's existing
             * !server_saved save-gate already honors it (no client change). */
            webui_send_transcript_ex(session, "assistant", response,
                                     atomic_load(&session->will_persist_turn), 0);
         } else if (!session->turn_save_note) { /* a save turn ends without a word */
            /* Empty completion AND nothing streamed — the model produced no text and no
             * user-visible tool output (observed with some preview models returning an empty
             * completion after a tool call). The all-tools-silent case takes a different path,
             * so reaching here means the user genuinely got nothing. Surface a brief notice
             * instead of dead air. Display-only: the empty response is not added to history
             * below, so this never re-enters LLM context or a reload. */
            OLOG_WARNING("Session %u: empty completion with no streamed output — surfacing "
                         "fallback notice",
                         session->session_id);
            webui_send_empty_reply_notice(session,
                                          "Hmm, I didn't generate a response that time — mind "
                                          "trying again or rephrasing?");
         }
      }
   }
#endif

   /* The reply is out (the last sentence flushed, the stream ended): the
    * compaction the turn's end called for, on this thread in the turn's state
    * (the command context is still the session). */
   llm_turn_compaction_run(ctx->history, &ctx->resolved_config);

   // Clean up context
   llm_call_cleanup(ctx);

   // Check for cancellation after LLM call
   if (session->cancel_requested) {
      OLOG_INFO("Session %u cancelled during LLM call", session->session_id);
      /* Cancel-at-buzzer (SERVER_AUTHORITATIVE §9/G4): if this turn made a Model A
       * persist PROMISE (will_persist_turn) AND the reply actually completed, the
       * streamed viewer already stood down from client-saving — a plain free would
       * lose a finished reply.  Finalize + stash it so the persist-owning caller
       * can persist it post-dispatch, and add it to the history as a finished
       * turn's reply is: the caller saves it, so the next request carries it as
       * a reload would.  Only under the promise (the WebUI text and voice
       * workers, Tier-2 satellite voice, the live reinvoke): a caller that doesn't
       * arm it (the local mic, Tier-1 satellites, jobs, messaging, the detached
       * reinvoke, research) keeps today's abort semantics, byte-for-byte. */
      if (response && *response) {
         /* The whole reply arrived: whatever cut it after, it isn't a stopped
          * turn (the user saw the read-back of what it staged). */
         session_turn_stop_forget(session);
      }
      if (response && *response && atomic_load(&session->will_persist_turn)) {
         response_final_t fin;
         if (llm_response_finalize(session, response, &fin) == SUCCESS) {
            free(response);
            if (*fin.text) {
               add_reply_to_history(session, fin.text, false);
            }
            session->cancelled_final_response = fin.text; /* caller takes + frees */
         } else {
            /* It couldn't be made safe (out of memory): dropped, never kept
             * as it came (a reply is neutralized before it is kept). */
            OLOG_ERROR("Session %u: out of memory finalizing a stopped turn's reply; "
                       "dropped",
                       session->session_id);
            free(response);
         }
      } else {
         free(response);
         if (session->cancelled_final_response) {
            add_reply_to_history(session, session->cancelled_final_response, true);
         }
      }
      return NULL;
   }

   if (!response) {
      /* The turn failed: its caller marks the question (session_turn_failed.h).
       * Not a silent tool's turn, nor a save turn (no one waits on its reply),
       * nor one the global interrupt stopped (a wake word, a shutdown), as the
       * provider fallback reads it. */
      const bool transient = llm_error_is_transient(post_call_error);
      const bool interrupted = llm_is_interrupt_requested() && !session_is_background(session);
      if (interrupted) {
         /* An interrupt stopped the turn: not a failure, so no generic error from
          * its worker either (it would stay up with no mark to replace it). */
         atomic_store(&session->turn_error_emitted, true);
      }
      if (!llm_tool_loop_did_skip_followup() && !session->turn_save_note && !interrupted) {
         session->turn_failure = transient ? SESSION_TURN_FAILURE_UNAVAILABLE
                                           : SESSION_TURN_FAILURE_ERROR;
      }
      if (transient) {
         OLOG_ERROR("Session %u: LLM call failed (transient network error, retries exhausted)",
                    session->session_id);
      } else {
         OLOG_ERROR("Session %u: LLM call failed", session->session_id);
      }
      return NULL;
   }

   // Finalize to canonical clean text (strip residual tags + trailing whitespace)
   // BEFORE the response enters history (which feeds the next turn) and is returned
   // to the caller for persistence/delivery.  This is the single choke point for
   // every session-based surface — WebUI text/audio, satellite, messaging, jobs,
   // reinvoke all reach here via one of the session_llm_call* variants, so their
   // history + persisted rows are clean without per-seam stripping.
   // (Phase 1 will thread `session` here for citation resolution.)
   const bool had_text = *response != '\0';
   if (*response) {
      response_final_t fin;
      if (llm_response_finalize(session, response, &fin) != SUCCESS) {
         /* It couldn't be made safe (out of memory): the turn fails rather than
          * keep the reply as it came, unneutralized, in the history and the
          * saved row. */
         OLOG_ERROR("Session %u: out of memory finalizing the reply; the turn fails",
                    session->session_id);
         free(response);
         session->turn_failure = SESSION_TURN_FAILURE_ERROR;
#ifdef ENABLE_WEBUI
         webui_send_error(session, "PROCESSING_ERROR", "The reply couldn't be prepared.");
#endif
         return NULL;
      }
      free(response);
      response = fin.text;  // take ownership of the clean buffer
   }

   // Add assistant response to history (only if non-empty to avoid Claude API errors)
   if (*response) {
      add_reply_to_history(session, response, false);
   } else if (!session->turn_save_note) { /* a save turn's expected end */
      OLOG_WARNING("Session %u: LLM returned empty response, not adding to history",
                   session->session_id);
      /* The model's own wordless ending, not silent tools: a turn that got no
       * reply (same thread-local invariant as post_call_error above). */
      if (llm_tool_loop_ended_wordless()) {
         session->turn_failure = SESSION_TURN_FAILURE_NO_REPLY;
      }
      /* Text that was all tags (a local model's lone end-of-turn marker): the
       * tool loop saw words, but none are left for the user. */
      if (had_text && !llm_tool_loop_did_skip_followup()) {
         session->turn_failure = SESSION_TURN_FAILURE_NO_REPLY;
      }
   }

   OLOG_INFO("Session %u: LLM response received (%.50s%s)", session->session_id, response,
             strlen(response) > 50 ? "..." : "");

   return response;
}

char *session_llm_call(session_t *session, const char *user_text) {
   if (!session || !user_text) {
      return NULL;
   }

   if (session->cancel_requested) {
      OLOG_INFO("Session %u cancelled, aborting LLM call", session->session_id);
      return NULL;
   }

   llm_call_ctx_t ctx = { 0 };
   if (llm_call_prepare(session, user_text, &ctx, false) != 0) {
      llm_call_cleanup(&ctx);
      return NULL;
   }

   OLOG_INFO("Session %u: Calling LLM with %d messages in history", session->session_id,
             json_object_array_length(ctx.history));

   /* Initialize streaming metrics before LLM call */
   session->stream_start_ms = get_time_ms();
   session->first_token_ms = 0;
   session->last_token_ms = 0;
   session->stream_token_count = 0;

   /* Set per-session cancel flag for multi-user WebUI support */
   llm_set_cancel_flag(&session->cancel_requested);

   char *response = llm_chat_completion_streaming_with_config(ctx.history, ctx.llm_input,
                                                              session_text_chunk_callback, session,
                                                              &ctx.resolved_config);

   /* Clear per-session cancel flag */
   llm_set_cancel_flag(NULL);

   return llm_call_finalize(session, response, &ctx);
}

/**
 * @brief Combined streaming context for text display + sentence audio
 *
 * Used by session_llm_call_with_tts() to simultaneously:
 * 1. Stream text chunks to WebUI for real-time display
 * 2. Buffer chunks into sentences for TTS audio generation
 */
typedef struct {
   session_t *session;                     // Session for text streaming
   sentence_buffer_t *sentence_buffer;     // Sentence detection for TTS
   session_sentence_callback sentence_cb;  // User's sentence callback
   void *sentence_userdata;                // User's callback context
} combined_stream_ctx_t;

/**
 * @brief Internal sentence callback - forwards to user's callback
 */
static void combined_sentence_callback(const char *sentence, void *userdata) {
   combined_stream_ctx_t *ctx = (combined_stream_ctx_t *)userdata;
   if (ctx->sentence_cb) {
      ctx->sentence_cb(sentence, ctx->sentence_userdata);
   }
}

/**
 * @brief Combined chunk callback - streams the text AND feeds the sentence buffer
 *
 * The chunk goes to the WebUI for real-time display and to the sentence buffer
 * for TTS audio.
 */
static void combined_chunk_callback(const char *chunk, void *userdata) {
   combined_stream_ctx_t *ctx = (combined_stream_ctx_t *)userdata;
   session_t *session = ctx->session;

   // Early exit if client disconnected (avoid unnecessary TTS/WebSocket work)
   if (!session || session->disconnected || !chunk || !chunk[0]) {
      return;
   }

   uint64_t now_ms = get_time_ms();

   /* Track timing for first token (TTFT) - based on LLM output, not filtering */
   if (session->first_token_ms == 0) {
      session->first_token_ms = now_ms;
   }

   /* Track token count and timing for rate calculation */
   session->stream_token_count++;
   session->last_token_ms = now_ms;

#ifdef ENABLE_WEBUI
   /* Browser metrics and the text (WebSocket only) */
   if (session->type == SESSION_TYPE_WEBUI) {
      int ttft_ms = 0;
      float token_rate = 0.0f;

      if (session->stream_start_ms > 0) {
         ttft_ms = (int)(session->first_token_ms - session->stream_start_ms);

         /* Calculate tokens per second based on elapsed time since first token */
         uint64_t streaming_duration_ms = now_ms - session->first_token_ms;
         if (streaming_duration_ms > 0 && session->stream_token_count > 1) {
            token_rate = (float)(session->stream_token_count - 1) * 1000.0f /
                         (float)streaming_duration_ms;
         }
      }

      /* Send metrics update periodically (every 5 tokens to avoid flooding) */
      if (session->stream_token_count % 5 == 0 || session->stream_token_count == 1) {
         webui_send_metrics_update(session, "thinking", ttft_ms, token_rate, -1);
      }

      webui_send_stream_delta(session, chunk);
   }
#endif

   if (ctx->sentence_buffer) {
      sentence_buffer_feed(ctx->sentence_buffer, chunk);
   }
}

char *session_llm_call_with_tts(session_t *session,
                                const char *user_text,
                                session_sentence_callback sentence_cb,
                                void *userdata) {
   if (!session || !user_text) {
      return NULL;
   }

   if (session->cancel_requested) {
      OLOG_INFO("Session %u cancelled, aborting LLM call", session->session_id);
      return NULL;
   }

   llm_call_ctx_t ctx = { 0 };
   if (llm_call_prepare(session, user_text, &ctx, false) != 0) {
      llm_call_cleanup(&ctx);
      return NULL;
   }

   OLOG_INFO("Session %u: Calling LLM (TTS streaming) with %d messages in history",
             session->session_id, json_object_array_length(ctx.history));

   /* Initialize streaming metrics before LLM call */
   session->stream_start_ms = get_time_ms();
   session->first_token_ms = 0;
   session->last_token_ms = 0;
   session->stream_token_count = 0;

   // Create combined streaming context for text + sentence audio
   combined_stream_ctx_t stream_ctx = { .session = session,
                                        .sentence_cb = sentence_cb,
                                        .sentence_userdata = userdata,
                                        .sentence_buffer = NULL };

   // Create sentence buffer for TTS
   stream_ctx.sentence_buffer = sentence_buffer_create(combined_sentence_callback, &stream_ctx);
   if (!stream_ctx.sentence_buffer) {
      OLOG_ERROR("Session %u: Failed to create sentence buffer", session->session_id);
      llm_call_cleanup(&ctx);
      return NULL;
   }

   /* Set per-session cancel flag for multi-user WebUI support */
   llm_set_cancel_flag(&session->cancel_requested);

   // Call LLM with combined callback (text streaming + sentence buffering)
   char *response = llm_chat_completion_streaming_with_config(ctx.history, ctx.llm_input,
                                                              combined_chunk_callback, &stream_ctx,
                                                              &ctx.resolved_config);

   /* Clear per-session cancel flag */
   llm_set_cancel_flag(NULL);

   // Flush remaining sentence and free buffer
   sentence_buffer_flush(stream_ctx.sentence_buffer);
   sentence_buffer_free(stream_ctx.sentence_buffer);

   return llm_call_finalize(session, response, &ctx);
}

char *session_llm_call_with_tts_no_add(session_t *session,
                                       const char *user_text,
                                       session_sentence_callback sentence_cb,
                                       void *userdata) {
   if (!session || !user_text) {
      return NULL;
   }

   if (session->cancel_requested) {
      OLOG_INFO("Session %u cancelled, aborting LLM call", session->session_id);
      return NULL;
   }

   llm_call_ctx_t ctx = { 0 };
   if (llm_call_prepare(session, user_text, &ctx, true) != 0) {
      llm_call_cleanup(&ctx);
      return NULL;
   }

   OLOG_INFO("Session %u: Calling LLM (%s) with %d messages in history", session->session_id,
             sentence_cb ? "TTS" : "no-add", json_object_array_length(ctx.history));

   /* Initialize streaming metrics before LLM call */
   session->stream_start_ms = get_time_ms();
   session->first_token_ms = 0;
   session->last_token_ms = 0;
   session->stream_token_count = 0;

   /* Set per-session cancel flag for multi-user WebUI support.  A background job
    * transfer opts out of the global interrupt flag (honor_global=false) so a
    * foreground wake word can't abort it — mirrors the tool loop's is_background
    * policy at the transfer level. */
   llm_set_cancel_flag_ex(&session->cancel_requested, !session_is_background(session));

   char *response;

   if (sentence_cb) {
      /* TTS enabled: use sentence buffering for per-sentence audio */
      combined_stream_ctx_t stream_ctx = { .session = session,
                                           .sentence_cb = sentence_cb,
                                           .sentence_userdata = userdata,
                                           .sentence_buffer = NULL };

      stream_ctx.sentence_buffer = sentence_buffer_create(combined_sentence_callback, &stream_ctx);
      if (!stream_ctx.sentence_buffer) {
         OLOG_ERROR("Session %u: Failed to create sentence buffer", session->session_id);
         llm_set_cancel_flag(NULL);
         llm_call_cleanup(&ctx);
         return NULL;
      }

      response = llm_chat_completion_streaming_with_config(ctx.history, ctx.llm_input,
                                                           combined_chunk_callback, &stream_ctx,
                                                           &ctx.resolved_config);

      sentence_buffer_flush(stream_ctx.sentence_buffer);
      sentence_buffer_free(stream_ctx.sentence_buffer);
   } else {
      /* No TTS: use simple text streaming callback */
      response = llm_chat_completion_streaming_with_config(ctx.history, ctx.llm_input,
                                                           session_text_chunk_callback, session,
                                                           &ctx.resolved_config);
   }

   /* Clear per-session cancel flag */
   llm_set_cancel_flag(NULL);

   return llm_call_finalize(session, response, &ctx);
}

int session_get_context_usage(session_t *session, int *current_out, int *max_out) {
   if (!session || !current_out || !max_out) {
      return FAILURE;
   }
   return llm_context_get_turn_usage(session->session_id, current_out, max_out) == 0 ? SUCCESS
                                                                                     : FAILURE;
}
