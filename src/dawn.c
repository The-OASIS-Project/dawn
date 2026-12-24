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
 */

/* Enable GNU extensions for pthread_timedjoin_np() */
#define _GNU_SOURCE

/* Std C */
#include <assert.h>
#include <errno.h>
#include <getopt.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <sodium.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* JSON */
#include <json-c/json.h>

/* CURL */
#include <curl/curl.h>

/* Mosquitto */
#include <mosquitto.h>

/* Speech to Text */
#include "asr/asr_interface.h"
#include "prompts.h"
#include "utils/asr_transcript.h"
#include "utils/string_utils.h"

/* Local */
#include "asr/vad_silero.h"
#include "audio/audio_backend.h"
#include "audio/audio_capture_thread.h"
#include "audio/audio_decoder.h"
#include "audio/music_db.h"
#include "audio/music_queue.h"
#include "audio/music_scanner.h"
#include "audio/music_speaker.h"
#include "audio/plex_db.h"
#include "core/attention/attention.h"
#include "core/command_executor.h"
#include "core/command_router.h"
#include "core/component_status.h"
#include "core/conv_post.h"
#include "core/conv_stream.h"
#include "core/conv_turn_lease.h"
#include "core/dawn_events.h"
#include "core/embedding_engine.h"
#include "core/endpointer.h"
#include "core/prompt_builder.h"
#include "core/scheduler.h"
#include "core/tz.h"
#ifdef ENABLE_WEBUI
#include "core/job_manager.h" /* jobs run only with the WebUI (their delivery) */
#include "core/job_reinvoke.h"
#endif
#include "core/llm_response_finalize.h"
#include "core/ocp_helpers.h"
#include "core/ota.h"
#include "core/ota_rollout.h"
#include "core/path_utils.h"
#include "core/session_manager.h"
#include "core/session_reaper.h"
#include "core/session_turn_failed.h"
#include "core/text_filter.h"
#include "core/utterance_dedup.h"
#include "core/wake_word.h"
#include "core/worker_pool.h"
#include "dawn.h"
#include "input_queue.h"
#include "llm/llm_cache_monitor.h"
#include "llm/llm_command_parser.h"
#include "llm/llm_context.h"
#include "llm/llm_interface.h"
#include "llm/llm_rate_limit.h"
#include "llm/llm_selection.h"
#include "llm/llm_tool_loop.h"
#include "llm/llm_tools.h"
#include "logging.h"
#include "logging_bridge.h"
#include "mosquitto_comms.h"
#include "state_machine.h"
#include "text_to_command_nuevo.h"
#include "tools/document_embed_cache.h"
#ifdef DAWN_ENABLE_MUSIC_TOOL
#include "tools/music_tool.h"
#endif
#ifdef DAWN_ENABLE_PHONE_TOOL
#include "tools/phone_service.h"
#endif
#include "tools/search_summarizer.h"
#include "tools/tfidf_summarizer.h"
#include "tools/tool_registry.h"
#include "tools/tools_init.h"
#ifdef DAWN_ENABLE_MCP_BRIDGE_TOOL
#include "tools/mcp_bridge.h"
#endif
#ifdef DAWN_ENABLE_CODE_PROJECTS
#include "tools/code_project_service.h"
#endif
#include "tts/text_to_speech.h"
#include "tts/tts_preprocessing.h"
#include "ui/metrics.h"
#ifdef ENABLE_TUI
#include "ui/tui.h"
#endif
#ifdef ENABLE_WEBUI
#include "webui/webui_music_server.h"
#include "webui/webui_ota.h" /* webui_ota_push — registered as the rollout delivery fn */
#include "webui/webui_server.h"
#endif
#if defined(DAWN_ENABLE_EMAIL_TOOL) && defined(ENABLE_WEBUI)
#include "webui/webui_email_exec.h"
#endif
#include "auth/auth_db.h"
#include "memory/memory_db_admin.h"
#include "memory/memory_db_provenance.h"
#include "memory/memory_embed_backfill.h"
#include "memory/memory_embed_recompute.h"
#include "memory/memory_embeddings.h"
#include "memory/memory_focus_adapters.h"
#include "memory/memory_summarize_missing.h"
#include "tools/external_focus_adapters.h"
#ifdef ENABLE_AUTH
#include "auth/admin_socket.h"
#include "auth/auth_crypto.h"
#include "auth/auth_maintenance.h"
#include "document_original_store.h"
#include "image_store.h"
#include "memory/memory_extraction.h"
#include "memory/memory_recovery.h"
#endif
#ifdef ENABLE_AEC
#include "audio/aec_processor.h"
#endif
#include "git_sha.h"
#include "version.h"

/* Configuration */
#include "config/config_env.h"
#include "config/config_parser.h"
#include "config/config_validate.h"
#include "config/dawn_config.h"

// Whisper chunking manager
#include "asr/chunking_manager.h"

// Define the default sample rate for audio capture.
#define DEFAULT_RATE 16000

// Define the default number of audio channels (1 for mono).
#define DEFAULT_CHANNELS 1

// Define the default duration of audio capture in seconds.
#define DEFAULT_CAPTURE_SECONDS 0.05f  // 50ms for responsive VAD (optimized for latency)

// Define the default command timeout in terms of iterations of DEFAULT_CAPTURE_SECONDS.
#define DEFAULT_COMMAND_TIMEOUT 24  // 24 * 0.05s = 1.2 seconds of silence before timeout

// VAD configuration - compile-time constants that don't need runtime config
#define VAD_SAMPLE_SIZE 512       // Silero VAD requires 512 samples (32ms at 16kHz)
#define VAD_TTS_DEBOUNCE_COUNT 3  // Consecutive detections required during TTS playback

/* Adapter: common lib VAD callback signature -> daemon metrics function */
static void vad_metrics_callback(float probability, void *user_data) {
   (void)user_data;
   metrics_update_vad_probability(probability);
}

// VAD thresholds and timing now come from g_config.vad.* and g_config.audio.bargein.*
// See config/dawn_config.h for the config struct definitions

// Music ducking configuration (reduces music volume during speech detection)
#define MUSIC_DUCK_RESTORE_DELAY 2.0f  // Seconds of silence before restoring volume

// Default number of frames per audio period (used for buffer size calculations)
#define DEFAULT_FRAMES 64

static char pcm_capture_device[MAX_WORD_LENGTH + 1] = "";
static char pcm_playback_device[MAX_WORD_LENGTH + 1] = "";

/**
 * @struct audioControl
 * @brief Legacy structure for audio buffer size calculations.
 *
 * Previously held ALSA/PulseAudio handles, now only used for buffer size tracking
 * since actual audio capture is done by audio_capture_thread using the audio_backend API.
 *
 * @var audioControl::full_buff_size
 * Size of the buffer to be filled in each read operation.
 */
typedef struct {
   uint32_t full_buff_size;
} audioControl;

// Audio capture thread context (dedicated thread for continuous audio capture)
static audio_capture_context_t *audio_capture_ctx = NULL;

// Silero VAD context for voice activity detection
static silero_vad_context_t *vad_ctx = NULL;

// End-of-speech decision for the local WAKEWORD_LISTEN path. Owned by the single
// main-loop thread. On the local mic it runs shadow-only (adaptive=false), so it reproduces the
// legacy `silence_duration >= end_of_speech_duration` timing exactly while
// shadow-recording the tentative->resume gaps (adaptive-dwell instrumentation).
static endpointer_t s_ww_endpointer;

// Wake word prefixes that get combined with ai_name at runtime
static const char *wakeWordPrefixes[] = { "hello ",    "okay ",         "alright ",
                                          "hey ",      "hi ",           "good evening ",
                                          "good day ", "good morning ", "yeah ",
                                          "k " };
#define NUM_WAKE_WORDS (sizeof(wakeWordPrefixes) / sizeof(wakeWordPrefixes[0]))
#define WAKE_WORD_BUF_SIZE 64

// Static buffers for wake words (built at runtime from config)
static char wakeWordBuffers[NUM_WAKE_WORDS][WAKE_WORD_BUF_SIZE];
static char *wakeWords[NUM_WAKE_WORDS];

// Initialize wake words from config ai_name
static void init_wake_words(void) {
   for (size_t i = 0; i < NUM_WAKE_WORDS; i++) {
      snprintf(wakeWordBuffers[i], WAKE_WORD_BUF_SIZE, "%s%s", wakeWordPrefixes[i],
               g_config.general.ai_name);
      wakeWords[i] = wakeWordBuffers[i];
   }
   OLOG_INFO("Wake words configured for '%s' (e.g., '%s', '%s')", g_config.general.ai_name,
             wakeWords[0], wakeWords[1]);
}

// Array of words/phrases used to signal the end of an interaction with the AI.
static char *goodbyeWords[] = { "good bye", "goodbye", "good night", "bye", "quit", "exit" };

// Spoken when a cancel phrase stops a reply, so the user knows it was heard.
static const char *cancelResponses[] = { "Stopped, Sir.", "Standing by, Sir.", "Okay, Sir." };

// Array of words/phrases that the AI should explicitly ignore during interaction.
// This includes common filler words or phrases signaling to disregard the prior input.
static char *ignoreWords[] = { "", "the", "cancel", "never mind", "nevermind", "ignore" };


// Standard greeting messages based on the time of day.
const char *morning_greeting = "Good morning.";
const char *day_greeting = "Good day.";
const char *evening_greeting = "Good evening.";

/* State machine enum defined in state_machine.h (dawn_state_t) */

// Define the shared variables for tts state
pthread_cond_t tts_cond = PTHREAD_COND_INITIALIZER;
pthread_mutex_t tts_mutex = PTHREAD_MUTEX_INITIALIZER;
// Note: tts_playback_state is defined in text_to_speech.cpp (mutex-protected, not atomic)

// Define the shared variables for LLM thread state
pthread_mutex_t llm_mutex = PTHREAD_MUTEX_INITIALIZER;
pthread_t llm_thread;
/* 1 while the LLM thread runs, else 0.  Atomic: the TTS thread reads it
 * (is_llm_processing). */
_Atomic int llm_processing = 0;
struct timeval pipeline_start_time;  // Track when pipeline processing starts

/* Vision is handled by native tool calling - viewing tool captures and streaming code
 * passes vision data to recursive LLM calls automatically (session-isolated). */

/**
 * @var volatile sig_atomic_t quit
 * @brief Global flag indicating the application should quit.
 *
 * This flag is set to 1 when a SIGINT signal is received, signaling the
 * main loop to terminate and allow for a graceful exit. The use of
 * `volatile sig_atomic_t` ensures that the variable is updated atomically
 * and prevents the compiler from applying unwanted optimizations, considering
 * it may be altered asynchronously by signal handling.
 */
/* _Atomic (not just volatile): written by the signal handler, read by worker
 * threads (e.g. TTS via get_quit()).  Atomic keeps it async-signal-safe AND
 * race-free; volatile alone guaranteed neither. */
_Atomic sig_atomic_t quit = 0;

/**
 * @brief Flag to request application restart via self-exec
 *
 * When set to 1, the main loop will exit and re-execute the application
 * using execve() to apply configuration changes that require a restart.
 * The PID remains the same, but all state is reset.
 */
volatile sig_atomic_t g_restart_requested = 0;

/* Saved command-line arguments for restart via execve()
 * Using static allocation to avoid heap fragmentation on embedded systems.
 * Limits: 32 arguments max, 256 chars per argument (8KB total in BSS). */
#define MAX_SAVED_ARGC 32
#define MAX_SAVED_ARG_LEN 256

static int s_saved_argc = 0;
static char *s_saved_argv[MAX_SAVED_ARGC + 1];  // Pointer array (NULL terminated)
static char s_saved_argv_storage[MAX_SAVED_ARGC][MAX_SAVED_ARG_LEN];  // String storage

/**
 * @brief Save command-line arguments for restart via execve()
 *
 * This function must be called early in main() to preserve the original
 * argv array. The arguments are copied into static storage to ensure they
 * remain valid for the lifetime of the process.
 *
 * @param argc Argument count from main()
 * @param argv Argument vector from main()
 */
static void dawn_save_argv(int argc, char *argv[]) {
   if (argc > MAX_SAVED_ARGC) {
      OLOG_WARNING("Too many arguments (%d > %d), truncating for restart", argc, MAX_SAVED_ARGC);
      argc = MAX_SAVED_ARGC;
   }

   s_saved_argc = argc;

   // Copy each argument into static storage
   for (int i = 0; i < argc; i++) {
      size_t len = strlen(argv[i]);
      if (len >= MAX_SAVED_ARG_LEN) {
         OLOG_WARNING("Argument %d too long (%zu >= %d), truncating", i, len, MAX_SAVED_ARG_LEN);
         len = MAX_SAVED_ARG_LEN - 1;
      }
      memcpy(s_saved_argv_storage[i], argv[i], len);
      s_saved_argv_storage[i][len] = '\0';
      s_saved_argv[i] = s_saved_argv_storage[i];
   }
   s_saved_argv[argc] = NULL;  // NULL terminate for execve()

   OLOG_INFO("Saved %d command-line arguments for potential restart", argc);
}

/**
 * @brief Request application restart via self-exec
 *
 * This function sets the restart flag which causes the main loop to exit
 * and re-execute the application using execve(). This is used to apply
 * configuration changes that require a full restart.
 *
 * Thread-safe: Uses sig_atomic_t for the flag.
 */
void dawn_request_restart(void) {
   OLOG_INFO("Restart requested - will restart after cleanup");
   g_restart_requested = 1;
   quit = 1;  // Trigger main loop exit
}

/* MQTT */
static struct mosquitto *mosq;

#ifdef ENABLE_TUI
// TUI configuration
static int enable_tui = 0;
static tui_theme_t tui_theme = TUI_THEME_GREEN;  // Default: Apple ][ green
#endif

// Global variable for command processing mode
command_processing_mode_t command_processing_mode = CMD_MODE_DIRECT_ONLY;


// Barge-in control: when true, speech detection is disabled during TTS playback
static int g_bargein_disabled = 1;       // Start disabled until after boot calibration
static int g_bargein_user_disabled = 0;  // Set by --no-bargein CLI option

// Shared buffers for LLM thread communication (protected by llm_mutex)
static char *llm_request_text = NULL;          // Input: command text for LLM
static char *llm_response_text = NULL;         // Output: LLM response
static _Atomic int llm_response_silent = 0;    // Flag: tool handled output, no text expected
static _Atomic int llm_response_error = 0;     // The call's llm_last_error(), for a failed turn
static _Atomic int llm_response_wordless = 0;  // The model ended without a word (an empty answer)

/* The local session's turn (session_turn_begin when its user message is
 * added): its token, and whether one is open.  Main-thread state. */
static uint64_t s_local_turn_token = 0;
static bool s_local_turn_open = false;
/* An LLM worker was spawned and not yet joined (main-thread state).  Completion
 * is "spawned and no longer processing", not a 1 -> 0 edge of llm_processing,
 * which a worker faster than one main-loop pass would never show. */
static bool s_llm_thread_joinable = false;

/* Whether the local pipeline is busy: a worker running, or finished and not yet
 * handled, or a turn still open. */
static bool local_llm_busy(void) {
   return llm_processing || s_llm_thread_joinable || s_local_turn_open;
}

/* A spoken request that interrupted a reply still winding down (main-thread
 * state): the newest such request, answered once the pipeline is free.  Only
 * the newest, since each wake word supersedes what came before it. */
static char *s_pending_voice_command = NULL;
/* The command PROCESS_COMMAND is handling came from the hold: it already
 * passed the cross-device dedup check when it was spoken. */
static bool s_voice_command_from_hold = false;

/* The next command came from an MQTT device's data relay, not the user: set
 * when the input queue hands one over, taken when PROCESS_COMMAND starts on
 * it (main-thread state).  Its text can come from anywhere (a search), so its
 * turn only reads and changes session state (tool_call_policy.c). */
static bool s_next_command_unattended = false;
static bool s_command_unattended = false;

/* The running reply was stopped by a cancel phrase (main-thread state): its
 * question is kept in the history with a stopped note, rather than rolled back
 * as for an interrupt that brings a new request. */
static bool s_reply_stopped_by_user = false;

/* What a cancel phrase in the next command means, decided when the command
 * arrives (main-thread state): by PROCESS_COMMAND her speech has been
 * discarded and an interrupted turn may be gone or still finishing.
 * "Okay Friday, stop" in one breath over her speaking, thinking or a held
 * request means her; the command after a bare wake word (which stopped her by
 * itself) means the music; a typed one while she speaks or works means her. */
typedef enum {
   CANCEL_TARGET_AUTO,  /**< Decided when the cancel is handled */
   CANCEL_TARGET_REPLY, /**< Her reply */
   CANCEL_TARGET_MUSIC, /**< The speaker's music */
} cancel_target_t;
static cancel_target_t s_cancel_target = CANCEL_TARGET_AUTO;


/* A cancel phrase: stop the reply (its speech, and its generation if still
 * running) and confirm out loud, since silence can't be told apart from not
 * having been heard.  With no reply of hers going, it means the music: the
 * speaker pauses, keeping its place.  A fixed line on the local speaker: no
 * LLM turn, nothing added to the conversation. */
static void acknowledge_cancel(void) {
   pthread_mutex_lock(&tts_mutex);
   const bool speaking = tts_playback_state == TTS_PLAYBACK_PAUSE;
   pthread_mutex_unlock(&tts_mutex);
   const cancel_target_t target = s_cancel_target;
   s_cancel_target = CANCEL_TARGET_AUTO;
   const bool replying = target == CANCEL_TARGET_REPLY ||
                         (target == CANCEL_TARGET_AUTO &&
                          (local_llm_busy() || s_pending_voice_command || speaking));
   if (!replying && music_speaker_is_playing()) {
      if (s_pending_voice_command) { /* stop means stop: a held request too */
         free(s_pending_voice_command);
         s_pending_voice_command = NULL;
      }
      if (music_speaker_pause()) {
         const size_t n = sizeof(cancelResponses) / sizeof(cancelResponses[0]);
         OLOG_INFO("Cancel phrase: music paused, confirming");
         text_to_speech(cancelResponses[randombytes_uniform((uint32_t)n)]);
      } else {
         OLOG_WARNING("Cancel phrase: couldn't pause the music");
         text_to_speech("I couldn't pause the music, Sir.");
      }
      return;
   }
   if (llm_processing) {
      s_reply_stopped_by_user = true; /* keep its question (see the completion) */
      llm_request_interrupt();
   }
   if (s_pending_voice_command) { /* stop means stop: a held request too */
      free(s_pending_voice_command);
      s_pending_voice_command = NULL;
   }
   pthread_mutex_lock(&tts_mutex);
   if (tts_playback_state == TTS_PLAYBACK_PAUSE) {
      tts_playback_state = TTS_PLAYBACK_DISCARD;
      pthread_cond_signal(&tts_cond);
   }
   pthread_mutex_unlock(&tts_mutex);
   const size_t n = sizeof(cancelResponses) / sizeof(cancelResponses[0]);
   OLOG_INFO("Cancel phrase: reply stopped, confirming");
   text_to_speech(cancelResponses[randombytes_uniform((uint32_t)n)]);
}

/* Keep @p command (ownership taken) to answer once the pipeline is free,
 * replacing any older one.  (A cancel phrase never gets here: PROCESS_COMMAND
 * confirms it first.) */
static void hold_voice_command(char *command) {
   if (!command || !command[0]) {
      free(command);
      return;
   }
   if (s_pending_voice_command) {
      OLOG_INFO("Newer request replaces the one waiting for the interrupted reply to end");
      free(s_pending_voice_command);
   }
   s_pending_voice_command = command;
   OLOG_INFO("Request held until the interrupted reply ends");
}

/* Hand the held request to PROCESS_COMMAND once the pipeline is free. */
static bool take_voice_command(char **command_text_out,
                               dawn_state_t *rec_state,
                               dawn_state_t *silence_next_state) {
   if (!s_pending_voice_command || local_llm_busy()) {
      return false;
   }
   *command_text_out = s_pending_voice_command;
   s_pending_voice_command = NULL;
   s_voice_command_from_hold = true;
   *silence_next_state = DAWN_STATE_WAKEWORD_LISTEN;
   *rec_state = DAWN_STATE_PROCESS_COMMAND;
   return true;
}

/* Apply a change of the local device's owner (session_request_local_owner), only
 * between turns: the previous owner's voice conversation is saved first (or, with
 * nothing saved, a new context starts), so one history never holds two users'
 * speech, as a satellite remap does. */
static void apply_local_owner_change(session_t *local) {
   int owner = 0;
   if (local_llm_busy() || s_local_turn_open || !session_take_local_owner(&owner)) {
      return;
   }
   const int before = session_effective_user_id(local);
   const int after = owner > 0 ? owner : session_default_voice_user_id();
   if (after != before) {
      int64_t saved = 0;
      /* Couldn't be saved: drop it rather than hand it to the next owner. */
      if (session_save_voice_conversation(local, &saved) != 0 && session_has_messages(local)) {
         session_clear_history(local);
      }
      OLOG_INFO("Local device now belongs to user %d%s", after,
                saved > 0 ? " (previous user's conversation saved)" : "");
   }
   session_set_metrics_user(local, owner);
}

/* End the local turn (main thread): once its worker is joined, or when no
 * worker is spawned for it (a direct command handled it, the spawn failed). */
static void end_local_turn(void) {
   if (!s_local_turn_open) {
      return;
   }
   session_set_turn_token(s_local_turn_token); /* the turn's own thread ends it */
   session_turn_end(session_get_local());
   s_local_turn_open = false;
   s_local_turn_token = 0;
}

/*
 * Run a voice shortcut's command and speak its reply.  Returns false when the
 * shortcut should give way to the LLM: a pattern can catch a sentence it doesn't
 * understand ("play a track from Plex"), so in direct_first a hard failure the
 * tool marked (nothing done, see TOOL_RESULT_ERROR_MARK) goes to the LLM, which
 * can.  Any other failure, one in direct_only (no LLM to ask), or one for a
 * @p secret command (the LLM never gets the passphrase, so it couldn't do
 * better than the tool's own answer) is handled; a reply from the tool itself
 * is spoken.  When @p began_turn (this utterance opened the turn), a handled
 * command's outcome is also recorded as the turn's reply.
 */
static bool run_direct_command(const char *treg_command, bool secret, bool began_turn) {
   struct json_object *cmd_json = json_tokener_parse(treg_command);
   if (!cmd_json) {
      OLOG_ERROR("TREG command unreadable");
      return secret || command_processing_mode != CMD_MODE_DIRECT_FIRST; /* nothing ran */
   }
   cmd_exec_result_t exec_result;
   int rc = command_execute_json(cmd_json, mosq, &exec_result);
   json_object_put(cmd_json);

   const char *text = exec_result.result ? exec_result.result : "";
   bool fall_back = exec_result.tool_error && !secret &&
                    command_processing_mode == CMD_MODE_DIRECT_FIRST;
   if (fall_back) {
      OLOG_INFO("TREG command failed (%s); passing the request to the LLM", text);
      metrics_log_activity("TREG fell back to the LLM");
   } else if (rc != 0 || !exec_result.success) {
      OLOG_ERROR("TREG command execution failed: %s", text[0] ? text : "unknown error");
   } else {
      metrics_log_activity("TREG executed: %s", text[0] ? text : "OK");
      if (exec_result.should_respond && exec_result.result) {
         text_to_speech(exec_result.result);
      }
   }
   /* Record that the shortcut ran as the turn's reply: an unanswered command in
    * the history is one the model will carry out again on the next turn.  Only
    * DAWN's own status, never the tool's text, which can carry outside text (a
    * track's tags) the history would present as the assistant's words. */
   if (!fall_back && began_turn) {
      bool ok = rc == 0 && exec_result.success && !exec_result.tool_error;
      session_add_turn_message(session_get_local(), "assistant",
                               ok ? VOICE_SHORTCUT_DONE : VOICE_SHORTCUT_FAILED);
   }
   cmd_exec_result_free(&exec_result);
   return !fall_back;
}
// Note: Vision is handled by native tool calling - viewing tool captures image
// and streaming code passes it to recursive LLM calls automatically

/**
 * @brief Callback for streaming LLM responses with TTS
 *
 * This callback is called for each complete sentence from the streaming LLM.
 * It cleans the sentence and sends it directly to TTS for immediate playback.
 */
/* An expression tag whose sentence had nothing to speak (a tag on its own
 * line): it opens the next sentence that does.  Only the LLM worker touches it. */
static char s_pending_expression[EMOTE_NAME_MAX];

static void dawn_tts_sentence_callback(const char *sentence, void *userdata) {
   if (!sentence || strlen(sentence) == 0) {
      return;
   }
   /* The reply was interrupted: a sentence finished before the request stops
    * isn't spoken (it would follow the cancel confirmation or the next reply). */
   if (llm_is_interrupt_requested()) {
      return;
   }

   // Make a copy for cleaning
   char *cleaned = strdup(sentence);
   if (!cleaned) {
      return;
   }

   // The expression tag first (its name opens this sentence on the robot;
   // removing it can join the text around it, which the later strips must see).
   // Then <end_of_turn> and the <cited> memory-citation tag — shared whole-string
   // strips, the same ones the response finalizer and WebUI-audio TTS use.  The
   // cited strip drops a tag the sentence ends inside, so a reply cut off mid-tag
   // can't leak a partial into TTS.  A tag counts only at the end of the text, here
   // the sentence: an example tag that ends a sentence mid-reply is left out of
   // speech only (the saved reply keeps it).
   char expression[EMOTE_NAME_MAX];
   if (text_filter_emote_strip(cleaned, expression, sizeof(expression))) {
      snprintf(s_pending_expression, sizeof(s_pending_expression), "%s", expression);
   }
   llm_response_end_of_turn_strip(session_get_local(), cleaned);
   text_filter_cited_strip(cleaned);

   // Remove special characters that cause problems
   remove_chars(cleaned, "*");
   remove_emojis(cleaned);

   // Trim whitespace
   size_t len = strlen(cleaned);
   while (len > 0 && (cleaned[len - 1] == ' ' || cleaned[len - 1] == '\t' ||
                      cleaned[len - 1] == '\n' || cleaned[len - 1] == '\r')) {
      cleaned[--len] = '\0';
   }

   // Only send to TTS if there's actual content
   if (len > 0) {
      text_to_speech_expr(cleaned, s_pending_expression[0] ? s_pending_expression : NULL);
      s_pending_expression[0] = '\0';

      // Add natural pause between sentences (300ms)
      usleep(300000);
   }

   free(cleaned);
}

sig_atomic_t get_quit(void) {
   return quit;
}

int is_llm_processing(void) {
   return llm_processing;
}

#if 0
// Define the function to draw the waveform using SDL
void drawWaveform(const int16_t *audioBuffer, size_t numSamples) {
    // Clear the screen
    SDL_SetRenderDrawColor(ren, 0, 0, 0, 255);
    SDL_RenderClear(ren);

    // Define waveform colors (e.g., green lines)
    SDL_SetRenderDrawColor(ren, 0, 255, 0, 255);

    // Determine the dimensions and position of the waveform within the window
    int waveformPosX = 0; // Adjust as needed
    int waveformPosY = 50; // Adjust as needed
    int waveformWidth = 0; // Adjust as needed
    int waveformHeight = 0; // Adjust as needed
    SDL_GetWindowSize(win, &waveformWidth, &waveformHeight);
    waveformPosY = waveformPosY + (waveformHeight - waveformPosY*2) / 2;

    // Calculate the step size to sample audio data and draw the waveform
    int stepSize = numSamples / waveformWidth;
    if (stepSize <= 0) {
        stepSize = 1;
    }

    // Scale factor for the waveform's height
    float scaleFactor = (float)waveformHeight / INT16_MAX;

    // Draw the waveform based on the audio buffer data
    int prevX = waveformPosX;
    int prevY = waveformPosY + (int)(audioBuffer[0] * scaleFactor);
    for (size_t i = 1; i < numSamples; i += stepSize) {
        int x = waveformPosX + waveformWidth * i / numSamples;
        int y = waveformPosY + (int)(audioBuffer[i] * scaleFactor);

        SDL_RenderDrawLine(ren, prevX, prevY, x, y);

        prevX = x;
        prevY = y;
    }

    // Update the screen
    SDL_RenderPresent(ren);
}
#endif

/**
 * @fn void signal_handler(int signal)
 * @brief Signal handler for SIGINT.
 *
 * This function is designed to handle the SIGINT signal (typically generated
 * by pressing Ctrl+C). When the signal is received, it sets the global
 * `quit` flag to 1, indicating to the application that it should exit.
 *
 * @param signal The signal number received, expected to be SIGINT.
 */
void signal_handler(int signal) {
   if (signal == SIGINT) {
#ifdef ENABLE_WEBUI
      /* BEFORE the interrupt, and that order is the whole point.  The interrupt
       * below aborts every running background job's tool loop within
       * milliseconds, and each worker then decides how to record itself.  Since
       * job_manager_shutdown() does not run until the main loop next notices
       * `quit`, a worker that asked "is the daemon going down?" got `false` and
       * filed an interrupted job as "failed: no response from model" — which
       * reads terminal to the user and is not what happened. */
      /* only an atomic store (job_manager.c), safe in a signal handler */
      // NOLINTNEXTLINE(bugprone-signal-handler,cert-sig30-c,cert-msc54-cpp)
      job_manager_note_shutdown_requested();
#endif
      // Request LLM interrupt (safe to call from signal handler - uses sig_atomic_t)
      /* only an atomic store to a sig_atomic_t, safe in a signal handler */
      // NOLINTNEXTLINE(bugprone-signal-handler,cert-sig30-c,cert-msc54-cpp)
      llm_request_interrupt();
      quit = 1;
   }
}

const char *getPcmPlaybackDevice(void) {
   return (const char *)pcm_playback_device;
}

const char *getPcmCaptureDevice(void) {
   return (const char *)pcm_capture_device;
}

/**
 * @brief Find a named playback device by name or alias
 *
 * Searches g_config.audio.named_devices for a playback device matching
 * the given name or any of its aliases.
 *
 * @param name Device name or alias to search for
 * @return Device identifier string, or NULL if not found
 */
const char *findAudioPlaybackDevice(const char *name) {
   if (!name)
      return NULL;

   for (int i = 0; i < g_config.audio.named_device_count; i++) {
      const audio_named_device_t *d = &g_config.audio.named_devices[i];
      if (d->type != AUDIO_DEV_TYPE_PLAYBACK)
         continue;

      /* Check primary name */
      if (strcasecmp(d->name, name) == 0) {
         return d->device;
      }

      /* Check aliases */
      for (int j = 0; j < d->alias_count; j++) {
         if (strcasecmp(d->aliases[j], name) == 0) {
            return d->device;
         }
      }
   }

   return NULL;
}

/*
 * Note: Uses static buffer for return value - NOT thread-safe.
 * This is acceptable in the current single-threaded command processing model.
 * If multi-threaded command handling is added, refactor to caller-provided buffer.
 */
char *setPcmPlaybackDevice(const char *actionName, char *value, int *should_respond) {
   char speech[MAX_COMMAND_LENGTH];
   static char return_buffer[MAX_COMMAND_LENGTH];

   *should_respond = 1; /* We always respond for device changes */

   /* Handle NULL value (e.g., from "get" action without a value) */
   if (value == NULL) {
      OLOG_WARNING("setPcmPlaybackDevice called with NULL value (action: %s)",
                   actionName ? actionName : "NULL");
      snprintf(return_buffer, MAX_COMMAND_LENGTH, "Current audio playback device: %s",
               pcm_playback_device);
      return return_buffer;
   }

   /* Search named devices by name and aliases */
   for (int i = 0; i < g_config.audio.named_device_count; i++) {
      const audio_named_device_t *d = &g_config.audio.named_devices[i];
      if (d->type != AUDIO_DEV_TYPE_PLAYBACK)
         continue;

      /* Check primary name */
      bool match = (strcasecmp(d->name, value) == 0);

      /* Check aliases if primary name didn't match */
      if (!match) {
         for (int j = 0; j < d->alias_count && !match; j++) {
            if (strcasecmp(d->aliases[j], value) == 0) {
               match = true;
            }
         }
      }

      if (match) {
         OLOG_INFO("Setting audio playback device to \"%s\"", d->device);
         safe_strscpy(pcm_playback_device, d->device);
         music_speaker_set_device(pcm_playback_device);

         if (command_processing_mode == CMD_MODE_DIRECT_ONLY) {
            snprintf(speech, MAX_COMMAND_LENGTH, "Switching playback device to %s.", d->name);
            text_to_speech(speech);
            return NULL;
         } else {
            snprintf(return_buffer, MAX_COMMAND_LENGTH, "Audio playback device switched to %s",
                     d->name);
            return return_buffer;
         }
      }
   }

   /* Device not found */
   OLOG_ERROR("Requested audio playback device not found: %s", value);
   OLOG_ERROR("  Hint: List available devices with: aplay -L");
   OLOG_ERROR("  Hint: Set in dawn.toml [audio] playback_device or WebUI Settings > Audio");

   if (command_processing_mode == CMD_MODE_DIRECT_ONLY) {
      snprintf(speech, MAX_COMMAND_LENGTH, "Sorry. A playback device called %s was not found.",
               value);
      text_to_speech(speech);
      return NULL;
   } else {
      snprintf(return_buffer, MAX_COMMAND_LENGTH, "Audio playback device '%s' not found", value);
      return return_buffer;
   }
}

/*
 * Note: Uses static buffer for return value - NOT thread-safe.
 * This is acceptable in the current single-threaded command processing model.
 * If multi-threaded command handling is added, refactor to caller-provided buffer.
 */
char *setPcmCaptureDevice(const char *actionName, char *value, int *should_respond) {
   char speech[MAX_COMMAND_LENGTH];
   static char return_buffer[MAX_COMMAND_LENGTH];

   *should_respond = 1;

   /* Handle NULL value (e.g., from "get" action without a value) */
   if (value == NULL) {
      OLOG_WARNING("setPcmCaptureDevice called with NULL value (action: %s)",
                   actionName ? actionName : "NULL");
      snprintf(return_buffer, MAX_COMMAND_LENGTH, "Current audio capture device: %s",
               pcm_capture_device);
      return return_buffer;
   }

   /* Search named devices by name and aliases */
   for (int i = 0; i < g_config.audio.named_device_count; i++) {
      const audio_named_device_t *d = &g_config.audio.named_devices[i];
      if (d->type != AUDIO_DEV_TYPE_CAPTURE)
         continue;

      /* Check primary name */
      bool match = (strcasecmp(d->name, value) == 0);

      /* Check aliases if primary name didn't match */
      if (!match) {
         for (int j = 0; j < d->alias_count && !match; j++) {
            if (strcasecmp(d->aliases[j], value) == 0) {
               match = true;
            }
         }
      }

      if (match) {
         OLOG_INFO("Setting audio capture device to \"%s\"", d->device);
         safe_strscpy(pcm_capture_device, d->device);

         if (command_processing_mode == CMD_MODE_DIRECT_ONLY) {
            snprintf(speech, MAX_COMMAND_LENGTH, "Switching capture device to %s.", d->name);
            text_to_speech(speech);
            return NULL;
         } else {
            snprintf(return_buffer, MAX_COMMAND_LENGTH, "Audio capture device switched to %s",
                     d->name);
            return return_buffer;
         }
      }
   }

   /* Device not found */
   OLOG_ERROR("Requested audio capture device not found: %s", value);
   OLOG_ERROR("  Hint: List available devices with: arecord -L");
   OLOG_ERROR("  Hint: Set in dawn.toml [audio] capture_device or WebUI Settings > Audio");

   if (command_processing_mode == CMD_MODE_DIRECT_ONLY) {
      snprintf(speech, MAX_COMMAND_LENGTH, "Sorry. A capture device called %s was not found.",
               value);
      text_to_speech(speech);
      return NULL;
   } else {
      snprintf(return_buffer, MAX_COMMAND_LENGTH, "Audio capture device '%s' not found", value);
      return return_buffer;
   }
}

/**
 * Normalize text for wake word and cancel word matching.
 * Converts to lowercase and removes all punctuation/special characters.
 * Returns allocated string that caller must free.
 *
 * Note: For command pattern matching (e.g., "turn on lights"), use
 * normalize_for_matching() from text_to_command_nuevo.h instead, which
 * preserves spaces and uses an output buffer.
 *
 * @param input Original text
 * @return Normalized text (caller must free), or NULL on error
 */
static char *normalize_wake_word_text(const char *input) {
   if (!input) {
      return NULL;
   }

   size_t len = strlen(input);
   char *normalized = (char *)malloc(len + 1);
   if (!normalized) {
      return NULL;
   }

   size_t j = 0;
   for (size_t i = 0; i < len; i++) {
      char c = input[i];
      // Convert to lowercase
      if (c >= 'A' && c <= 'Z') {
         normalized[j++] = c + 32;
      }
      // Keep lowercase letters, digits, and spaces
      else if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == ' ') {
         normalized[j++] = c;
      }
      // Skip punctuation and other characters
   }
   normalized[j] = '\0';

   return normalized;
}

// Legacy openAlsaPcmCaptureDevice() and openPulseaudioCaptureDevice() removed.
// Audio capture is now handled by audio_capture_thread using the audio_backend API.

/**
 * Generates a greeting message based on the current time of day.
 *
 * This function checks the system's local time and selects an appropriate greeting
 * for morning, day, or evening. It uses predefined global strings for each time-specific
 * greeting, ensuring that the greeting is contextually relevant.
 *
 * @return A pointer to a constant character string containing the selected greeting.
 *         The return value points to a global variable and should not be modified or freed.
 */
const char *timeOfDayGreeting(void) {
   time_t t = time(NULL);
   struct tm tm_storage;
   struct tm *local_time = localtime_r(&t, &tm_storage);  // Obtain local time (thread-safe)

   int hour = local_time->tm_hour;  // Extract the hour component of the current time.

   // Select the appropriate greeting based on the hour of the day.
   if (hour >= 3 && hour < 12) {
      return morning_greeting;  // Morning greeting from 3 AM to before 12 PM.
   } else if (hour >= 12 && hour < 18) {
      return day_greeting;  // Day greeting from 12 PM to before 6 PM.
   } else {
      return evening_greeting;  // Evening greeting for 6 PM onwards.
   }
}

/**
 * Captures audio into a buffer until it is full or an error occurs, managing its own local buffer.
 *
 * This function abstracts the audio capture process to work with either ALSA or PulseAudio,
 * depending on compilation flags. It allocates a local buffer for audio data capture,
 * copies captured data into a larger buffer provided by the caller, and ensures
 * that the larger buffer does not overflow. The local buffer is dynamically allocated
 * and managed within the function.
 *
 * @param myAudioControls A pointer to an audioControl structure containing audio capture settings
 * and state.
 * @param max_buff A pointer to the buffer where captured audio data will be accumulated.
 * @param max_buff_size The maximum size of max_buff, indicating how much data can be stored.
 * @param ret_buff_size A pointer to an integer where the function will store the total size of
 * captured audio data stored in max_buff upon successful completion.
 * @return Returns 0 on successful capture of audio data without filling the buffer.
 *         Returns 1 if a memory allocation failure occurs or an error occurred during audio
 * capture, such as a failure to read from the audio device.
 *
 * @note The function updates *ret_buff_size with the total size of captured audio data.
 *       It's crucial to ensure that max_buff is large enough to hold the expected amount of data.
 */
/**
 * @brief Capture audio from the ring buffer filled by the capture thread
 *
 * This function reads audio data from the ring buffer that is continuously
 * filled by the dedicated audio capture thread. This replaces the old
 * direct device reading approach with a non-blocking ring buffer read.
 *
 * @param myAudioControls Audio control structure (unused, kept for API compatibility)
 * @param max_buff Destination buffer for audio data
 * @param max_buff_size Maximum size of destination buffer
 * @param ret_buff_size Pointer to store actual bytes read
 * @return 0 on success, 1 on error
 */
int capture_buffer(audioControl *myAudioControls,
                   char *max_buff,
                   uint32_t max_buff_size,
                   uint32_t *ret_buff_size) {
   (void)myAudioControls;  // Unused parameter (kept for API compatibility)

   *ret_buff_size = 0;

   if (!audio_capture_ctx) {
      OLOG_ERROR("Audio capture thread not initialized");
      return 1;
   }

   // Check if capture thread is still running
   if (!audio_capture_is_running(audio_capture_ctx)) {
      OLOG_ERROR("Audio capture thread has stopped unexpectedly");
      return 1;
   }

   // Wait for enough data to be available in ring buffer (at least max_buff_size)
   // Timeout of 2 seconds to prevent indefinite blocking
   size_t available = audio_capture_wait_for_data(audio_capture_ctx, max_buff_size, 2000);
   if (available < max_buff_size) {
      OLOG_WARNING("Timeout waiting for audio data (got %zu bytes, needed %u)", available,
                   max_buff_size);
      // Read whatever is available
      if (available > 0) {
         *ret_buff_size = audio_capture_read(audio_capture_ctx, max_buff, available);
      }
      return 0;  // Not a fatal error, return partial data
   }

   // Read the requested amount of data from ring buffer
   *ret_buff_size = audio_capture_read(audio_capture_ctx, max_buff, max_buff_size);

   return 0;  // Success
}

/* Vision is handled by native tool calling (viewing tool) - no legacy global state needed */

dawn_state_t currentState = DAWN_STATE_INVALID;

/* Conversation history for WebUI sessions is stored in auth.db (conversations/messages tables).
 * LOCAL and DAP sessions do not persist conversation history to database.
 * WebUI export (JSON/HTML) is available via conversation history panel. */

/* Mutex for thread-safe conversation management */
static pthread_mutex_t conversation_mutex = PTHREAD_MUTEX_INITIALIZER;

/**
 * @brief Reset conversation context (save current, start fresh)
 *
 * Saves the current conversation to a JSON file, then resets the
 * conversation history to just the system message. Also resets metrics.
 * Can be triggered by TUI 'R' key or voice command.
 *
 * @note Thread-safe: Uses conversation_mutex for synchronization.
 */
void reset_conversation(void) {
   pthread_mutex_lock(&conversation_mutex);

   OLOG_INFO("Resetting conversation context...");

   session_t *local_session = session_get_local();
   if (!local_session) {
      OLOG_ERROR("Failed to get local session for reset");
      pthread_mutex_unlock(&conversation_mutex);
      return;
   }

   /* Note: Conversation history is persisted to DB via WebUI, no file export needed */

   /* A new context: its first turn freezes the prompt it runs under. */
   session_clear_history(local_session);


   /* Reset metrics */
   metrics_reset();

   OLOG_INFO("Conversation reset complete - fresh context ready");
   metrics_log_activity("Conversation reset - fresh context");

   pthread_mutex_unlock(&conversation_mutex);
}

/**
 * @brief Reset all subsystems for a new utterance
 *
 * Resets VAD, ASR, chunking manager, duration tracking, and pre-roll buffer.
 * Call this when transitioning back to DAWN_STATE_WAKEWORD_LISTEN or DAWN_STATE_SILENCE state
 * to ensure clean state for the next interaction.
 *
 * @param vad_ctx Silero VAD context to reset (can be NULL)
 * @param asr_ctx ASR context to reset (must not be NULL)
 * @param chunk_mgr Chunking manager to reset (can be NULL if Vosk mode)
 * @param silence_duration Pointer to silence duration to reset
 * @param speech_duration Pointer to speech duration to reset
 * @param recording_duration Pointer to recording duration to reset
 * @param preroll_write_pos Pointer to pre-roll write position to reset
 * @param preroll_valid_bytes Pointer to pre-roll valid bytes to reset
 */
static void reset_for_new_utterance(silero_vad_context_t *vad_ctx,
                                    asr_context_t *asr_ctx,
                                    chunking_manager_t *chunk_mgr,
                                    float *silence_duration,
                                    float *speech_duration,
                                    float *recording_duration,
                                    size_t *preroll_write_pos,
                                    size_t *preroll_valid_bytes) {
   // Reset VAD state for new interaction boundary
   if (vad_ctx) {
      vad_silero_reset(vad_ctx);
   }

   // Reset chunking manager (Whisper only)
   if (chunk_mgr) {
      chunking_manager_reset(chunk_mgr);
   }

   // Reset ASR for next utterance
   asr_reset(asr_ctx);

   // Reset duration tracking
   *silence_duration = 0.0f;
   *speech_duration = 0.0f;
   *recording_duration = 0.0f;

   // Keep the WAKEWORD_LISTEN endpointer in lockstep with the durations above.
   endpointer_reset(&s_ww_endpointer);

   // Reset pre-roll buffer
   *preroll_write_pos = 0;
   *preroll_valid_bytes = 0;
}

/**
 * @brief Check input queue and process any pending text commands.
 *
 * Checks the unified input queue for pending commands from any source
 * (TUI, future REST, WebSocket, etc.) and processes them if found.
 *
 * @param command_text_out Pointer to command text buffer to populate.
 * @param rec_state Output state to transition to on success.
 * @param silence_next_state State to return to after processing.
 * @return 1 if input was processed and state should change, 0 otherwise.
 */
static int check_and_process_input_queue(char **command_text_out,
                                         dawn_state_t *rec_state,
                                         dawn_state_t *silence_next_state) {
   if (!input_queue_has_item()) {
      return 0;
   }

   queued_input_t input;
   if (!input_queue_pop(&input)) {
      return 0;
   }

   OLOG_INFO("Text input from %s: %s", input_source_name(input.source), input.text);

   *command_text_out = strdup(input.text);
   s_next_command_unattended = *command_text_out && input.source == INPUT_SOURCE_MQTT;
   /* A typed command came with no wake word (and only once the pipeline is
    * free): one while she's still speaking is about her (her speech plays on,
    * not paused) */
   s_cancel_target = tts_is_speaking() ? CANCEL_TARGET_REPLY : CANCEL_TARGET_AUTO;
   if (*command_text_out == NULL) {
      OLOG_ERROR("Failed to allocate memory for text input from %s",
                 input_source_name(input.source));
      return 0;
   }

   *silence_next_state = DAWN_STATE_WAKEWORD_LISTEN;
   *rec_state = DAWN_STATE_PROCESS_COMMAND;
   return 1;
}

/* Publish AI State. Only send state if it's changed.
 * Note: If LLM is processing in background thread, we override the state
 * to PROCESS_COMMAND so the HUD shows "thinking/working" status. */
int publish_ai_state(dawn_state_t newState) {
   int rc = 0;

   /* Override state to PROCESS_COMMAND while LLM thread is running.
    * The main state machine returns to SILENCE for barge-in detection,
    * but externally we want to show that the AI is "thinking". */
   if (llm_processing && newState == DAWN_STATE_SILENCE) {
      newState = DAWN_STATE_PROCESS_COMMAND;
   }

   if (newState == currentState || newState == DAWN_STATE_INVALID) {
      return 0;
   }

   const char *state_name = dawn_state_name(newState);
   if (strcmp(state_name, "UNKNOWN") == 0) {
      OLOG_ERROR("Unknown state: %d", newState);
      return 1;
   }

   // Build JSON using json-c
   struct json_object *json = json_object_new_object();
   if (!json) {
      OLOG_ERROR("Error creating JSON object for AI state.");
      return 1;
   }

   json_object_object_add(json, "device", json_object_new_string("ai"));
   json_object_object_add(json, "name", json_object_new_string(g_config.general.ai_name));
   json_object_object_add(json, "state", json_object_new_string(state_name));
   json_object_object_add(json, "event", json_object_new_string("state_change"));
   json_object_object_add(json, "msg_type", json_object_new_string("event"));
   json_object_object_add(json, "timestamp", json_object_new_int64(ocp_get_timestamp_ms()));

   const char *json_str = json_object_to_json_string(json);
   /* The state changes whether or not the broker hears about it: with MQTT off
    * there's no broker, and one that dropped refuses every publish until it's
    * back.  Recording it here also keeps a failure to one log line per change. */
   rc = mosq ? mosquitto_publish(mosq, NULL, "hud", strlen(json_str), json_str, 0, false)
             : MOSQ_ERR_SUCCESS;
   if (rc != MOSQ_ERR_SUCCESS) {
      OLOG_ERROR("Error publishing: %s\n", mosquitto_strerror(rc));
   }

   json_object_put(json);

   struct json_object *fields = json_object_new_object();
   if (fields) {
      json_object_object_add(fields, "state", json_object_new_string(state_name));
   }
   dawn_events_publish("state_change", fields);

   // Update metrics with state transition
   metrics_update_state(newState);

   currentState = newState;

   return rc == MOSQ_ERR_SUCCESS ? 0 : 1;
}

/**
 * Displays help information for the program, outlining the usage and available command-line
 * options. The function dynamically adjusts the usage message based on whether the program name is
 * available from the command-line arguments.
 *
 * @param argc The number of command-line arguments passed to the program.
 * @param argv The array of command-line arguments. argv[0] is expected to contain the program name.
 */
void display_help(int argc, char *argv[]) {
   if (argc > 0) {
      printf("Usage: %s [options]\n\n", argv[0]);
   } else {
      printf("Usage: [options]\n\n");
   }

   // Print the list of available command-line options.
   printf("Options:\n");
   printf("  -c, --capture DEVICE   Specify the PCM capture device.\n");
   printf("  -d, --playback DEVICE  Specify the PCM playback device.\n");
   printf("  -l, --logfile LOGFILE  Specify the log filename instead of stdout/stderr.\n");
   printf("  -h, --help             Display this help message and exit.\n");
   printf("\nConfiguration:\n");
   printf("  --config PATH          Load configuration from PATH (default: search order).\n");
   printf("  --dump-config          Print effective configuration and exit.\n");
   printf("  --dump-settings        Print all settings with env vars and sources, then exit.\n");
   printf("  --audio-backend TYPE   Audio backend: auto (default), alsa, or pulse.\n");
   printf("  --server               Server mode: no local audio, WebUI + satellites only.\n");
   printf(
       "  -A, --asr-engine ENGINE          Set ASR engine (vosk or whisper, default: whisper).\n");
   printf("  -W, --whisper-model MODEL        Whisper model size (tiny, base, small, default: "
          "base).\n");
   printf("  -w, --whisper-path PATH          Path to Whisper models directory (default: "
          "../whisper.cpp/models).\n");
   printf("  -M, --music-dir PATH             Absolute path to music directory (default: "
          "~/Music).\n");
   printf("Search Summarization:\n");
   printf("  --summarize-backend BACKEND      Summarize large search results (disabled, local, "
          "default).\n");
   printf("  --summarize-threshold BYTES      Size threshold for summarization (default: 3072).\n");
   printf("Command Processing Modes:\n");
   printf("  -D, --commands-only    Direct command processing only (default).\n");
   printf("  -C, --llm-commands     Try direct commands first, then LLM if no match.\n");
   printf("  -L, --llm-only         LLM handles all commands, skip direct processing.\n");
#ifdef ENABLE_TUI
   printf("\nTerminal UI Options:\n");
   printf("  -T, --tui              Enable terminal UI dashboard.\n");
   printf("  -t, --theme THEME      TUI color theme (green, blue, bw). Default: green.\n");
#endif
#ifdef ENABLE_AEC
   printf("\nAEC Debug Options:\n");
   printf("  -R, --aec-record[=DIR] Record mic/ref/out audio during TTS (default dir: /tmp).\n");
#endif
   printf("\nMic Debug Options:\n");
   printf("  -r, --mic-record[=DIR] Record mic input during TTS (what VAD sees). "
          "Default: /tmp.\n");
   printf("  -a, --asr-record[=DIR] Record ASR input pre/post normalization. Default: /tmp.\n");
   printf("  -B, --no-bargein       Disable barge-in (ignore speech during TTS playback).\n");
}

/**
 * @brief LLM worker thread function
 *
 * This function runs in a separate thread to process LLM requests without blocking
 * the main audio processing loop. It reads the request data from shared buffers,
 * calls the LLM API, stores the response, and signals completion.
 *
 * @param arg Unused (required for pthread compatibility)
 * @return NULL
 */
void *llm_worker_thread(void *arg) {
   (void)arg;  // Unused

   // Lock mutex to access shared data
   pthread_mutex_lock(&llm_mutex);

   // Copy request data to local variable (minimize time holding mutex)
   char *request_text = llm_request_text ? strdup(llm_request_text) : NULL;

   pthread_mutex_unlock(&llm_mutex);

   // Clear interrupt flag before calling LLM
   llm_clear_interrupt();

   /* This thread runs the local turn begun on the main thread: its token gives it
    * the turn's settings and makes it the turn's writer (session_turn_begin).
    * Set before reading the settings, so it reads the turn's. */
   llm_cache_monitor_set_local_mic(true); /* this thread's calls are the local mic's turn */
   session_set_turn_token(s_local_turn_token);

   session_t *local_session = session_get_local();
   /* Parity with WebUI/satellite: the turn's memory and focus context, and a
    * compaction when the history reaches its window, before the call.  Here,
    * not on the audio loop: a summary can take a while, and a barge-in must be
    * heard while it runs. */
   if (request_text) {
      session_dispatch_user_turn(local_session, request_text);
   }
   /* A barge-in while it ran (a summary can take a while): the turn is not
    * sent, and the main loop handles the interrupt as it would one mid-call
    * (the streaming call below would clear the flag first). */
   const bool interrupted = llm_is_interrupt_requested();

   // Get local session's LLM config (for per-session LLM settings)
   session_llm_config_t session_config;
   session_get_llm_config(local_session, &session_config);

   /* Resolve to final config.  The main loop checked it before starting this
    * worker; one that can't run now (its key removed meanwhile) is not sent. */
   llm_resolved_config_t resolved_config;
   const bool can_run = llm_resolve_config(&session_config, &resolved_config) == 0;

   // Set command context so tool callbacks (e.g., switch_llm) use local session's config
   // Uses scope guard to ensure cleanup even on early returns
   SESSION_SCOPED_COMMAND_CONTEXT(local_session);

   // Call LLM with resolved config (this can take 10+ seconds)
   // The turn's own history, referenced for the call (other threads' writes to
   // it wait for the turn to end).
   // Vision is handled by native tool calling - viewing tool captures image internally
   struct json_object *history = interrupted || !can_run ? NULL
                                                         : session_get_turn_history(local_session);
   char *response = history
                        ? llm_chat_completion_streaming_tts_with_config(history, request_text,
                                                                        dawn_tts_sentence_callback,
                                                                        NULL, &resolved_config)
                        : NULL;
   session_put_history(local_session, history);
   s_pending_expression[0] = '\0'; /* a tag the reply never got to speak */
   llm_cache_monitor_set_local_mic(false);
   session_set_turn_token(0);
   // Command context auto-cleared by scope guard

   // A NULL response that wasn't interrupted may be a silent tool (skip_followup)
   // rather than an API error. Check before we lose the interrupt state.
   llm_response_silent = (response == NULL && !llm_is_interrupt_requested() &&
                          llm_tool_loop_did_skip_followup());
   // The call's error, read on this thread (thread-local) for a failed turn's mark.
   llm_response_error = llm_last_error();
   llm_response_wordless = (response != NULL && response[0] == '\0' &&
                            llm_tool_loop_ended_wordless());

   // Free local copy
   if (request_text) {
      free(request_text);
   }

   // Lock mutex to store response
   pthread_mutex_lock(&llm_mutex);

   // Store response (or NULL if interrupted/failed/silent tool)
   if (llm_response_text) {
      free(llm_response_text);
   }
   llm_response_text = response;  // Transfer ownership

   // Mark processing complete
   llm_processing = 0;


   pthread_mutex_unlock(&llm_mutex);

   OLOG_INFO("LLM worker thread finished");
   return NULL;
}

/**
 * @brief Expand a leading '~' in a config path into a runtime-resolved field.
 *
 * Called once at startup for each filesystem path in [paths]. Centralizes the
 * expansion that consumers previously each had to remember (the music queue DB
 * forgot it once — see UPGRADING/the tilde bug). The raw source is left intact
 * for serialization; only the resolved copy is normalized. Lives here in the
 * application layer rather than the config layer because path_expand_tilde()
 * is a Layer-1 helper and config is Layer 0 (no upward dependency allowed).
 *
 * On expansion failure (e.g. HOME unset, or the result exceeds resolved_len)
 * it falls back to copying the raw value so downstream never receives an empty
 * path; leaf DB openers still expand defensively as a second line.
 */
static void resolve_config_path(const char *raw, char *resolved, size_t resolved_len) {
   if (raw == NULL || raw[0] == '\0') {
      if (resolved_len > 0) {
         resolved[0] = '\0';
      }
      return;
   }
   if (!path_expand_tilde(raw, resolved, resolved_len)) {
      OLOG_WARNING("Could not expand path '%s'; using as-is", raw);
      snprintf(resolved, resolved_len, "%s", raw);
   }
}

/**
 * @brief The once-per-second work the main thread drives, in both server and
 *        local-voice mode.
 *
 * One list for both main loops, so a periodic task added for one mode can't be
 * missing from the other (the OTA rollout tick once was: server-mode rollouts
 * never fanned out or timed out).
 *
 * The list is explicit on purpose.  Each entry is a different subsystem's
 * periodic work, and with a handful of them one function is the easiest thing
 * to read.  The planned replacement is a registry: each subsystem calls
 * heartbeat_register(name, fn) from its init and both loops call
 * heartbeat_run(now), which removes the #ifdef and this file's knowledge of
 * who ticks.  It becomes worth its indirection when code this file can't name
 * needs a tick (tools loaded as plugins), or when ticks need different
 * intervals; build it then, not before.
 */
static void main_heartbeat_tick(time_t now) {
   /* OTA fleet rollout: canary/wave deadlines and deferred fan-out delivery. */
   ota_rollout_tick(now);
   /* SAGE proactive-attention heartbeat. */
   attention_tick(now);
   /* Evict finalized/abandoned live-partial replay-ring entries. */
   conv_stream_evict_stale(now);
   /* Delayed embedding retry after an embed failure (one atomic load when idle). */
   memory_embeddings_tick(now);
   /* Per-call usage rows to the database (queued off the provider paths). */
   llm_cache_monitor_flush();
#ifdef DAWN_ENABLE_PHONE_TOOL
   /* An answer the modem never confirmed; the daily log-retention sweep. */
   phone_service_tick(now);
#endif
#ifdef ENABLE_WEBUI
   /* Background-job completion monitor (dirty-gated). */
   jobs_monitor_tick(now);
   /* Live watch_readings gauge stream to subscribed Watches panels. */
   webui_watch_readings_tick();
#endif
}

int main(int argc, char *argv[]) {
   char *input_text = NULL;
   char *command_text = NULL;
   asr_result_t *asr_result = NULL;
   size_t prev_text_length = 0;
   int text_nochange = 0;
   int rc = 0;
   int opt = 0;
   const char *log_filename = NULL;

   // Audio Buffer
   uint32_t buff_size = 0;
   float temp_buff_size = DEFAULT_RATE * DEFAULT_CHANNELS * sizeof(int16_t) *
                          DEFAULT_CAPTURE_SECONDS;
   uint32_t max_buff_size = (uint32_t)ceil(temp_buff_size);
   char *max_buff = NULL;

   char *next_char_ptr = NULL;

   audioControl myAudioControls;

   int commandTimeout = 0;

   /* Array Counts */
   int numGoodbyeWords = sizeof(goodbyeWords) / sizeof(goodbyeWords[0]);
   int numWakeWords = NUM_WAKE_WORDS;
   int numIgnoreWords = sizeof(ignoreWords) / sizeof(ignoreWords[0]);

   int i = 0;

   dawn_state_t recState = DAWN_STATE_SILENCE;
   dawn_state_t silenceNextState = DAWN_STATE_WAKEWORD_LISTEN;

   // VAD state tracking
   float vad_speech_prob = 0.0f;
   float silence_duration = 0.0f;
   float speech_duration = 0.0f;     // For pause detection / chunking
   float recording_duration = 0.0f;  // Total recording time (prevents buffer overflow)

// Pre-roll buffer: captures audio before VAD trigger to avoid missing first words
// Size calculated from config: (sample_rate * channels * bytes_per_sample * ms / 1000)
// Maximum 2 seconds (64000 bytes at 16kHz mono 16-bit) for safety
// Using static array for predictable embedded memory footprint (avoids heap fragmentation)
#define VAD_PREROLL_MAX_MS 2000
#define VAD_PREROLL_MAX_BYTES 64000
#define VAD_PREROLL_DEFAULT_MS 500
   static unsigned char preroll_buffer[VAD_PREROLL_MAX_BYTES];
   static size_t preroll_buffer_size = 0;  // Actual usable size from config
   size_t preroll_write_pos = 0;
   size_t preroll_valid_bytes = 0;

   static struct option long_options[] = {
      { "capture", required_argument, NULL, 'c' },
      { "logfile", required_argument, NULL, 'l' },
      { "playback", required_argument, NULL, 'd' },
      { "help", no_argument, NULL, 'h' },
      { "llm-only", no_argument, NULL, 'L' },                   // LLM handles everything
      { "llm-commands", no_argument, NULL, 'C' },               // Commands first, then LLM
      { "commands-only", no_argument, NULL, 'D' },              // Direct commands only (explicit)
      { "asr-engine", required_argument, NULL, 'A' },           // ASR engine (vosk/whisper)
      { "whisper-model", required_argument, NULL, 'W' },        // Whisper model (tiny/base/small)
      { "whisper-path", required_argument, NULL, 'w' },         // Whisper models directory
      { "music-dir", required_argument, NULL, 'M' },            // Music directory (absolute path)
      { "mic-record", optional_argument, NULL, 'r' },           // Record mic input for debugging
      { "asr-record", optional_argument, NULL, 'a' },           // Record ASR pre/post normalization
      { "no-bargein", no_argument, NULL, 'B' },                 // Disable barge-in during TTS
      { "summarize-backend", required_argument, NULL, 256 },    // Search summarizer backend
      { "summarize-threshold", required_argument, NULL, 257 },  // Search summarizer threshold
      { "config", required_argument, NULL, 258 },               // Config file path
      { "dump-config", no_argument, NULL, 259 },                // Dump effective config and exit
      { "dump-settings", no_argument, NULL, 261 },              // Dump all settings with sources
      { "audio-backend", required_argument, NULL, 260 },        // Audio backend (auto/alsa/pulse)
      { "server", no_argument, NULL, 262 },                     // Server mode (no local audio)
#ifdef ENABLE_AEC
      { "aec-record", optional_argument, NULL, 'R' },  // Record AEC audio for debugging
#endif
#ifdef ENABLE_TUI
      { "tui", no_argument, NULL, 'T' },          // Enable TUI mode
      { "theme", required_argument, NULL, 't' },  // TUI theme (green/blue/bw)
#endif
      { 0, 0, 0, 0 }
   };
   int option_index = 0;
   asr_engine_type_t asr_engine =
       ASR_ENGINE_WHISPER;              // Default: Whisper base (best performance + accuracy)
   const char *asr_model_path = NULL;   // Will be set based on engine
   const char *whisper_model = "base";  // Default Whisper model (tiny/base/small)
   const char *whisper_path =
       "../whisper.cpp/models";  // Default Whisper models directory (relative to build/)
   char whisper_full_path[512];  // Buffer to construct full model path

   // Search summarizer config (defaults)
   summarizer_config_t summarizer_config = {
      .backend = SUMMARIZER_BACKEND_DISABLED,
      .failure_policy = SUMMARIZER_ON_FAILURE_PASSTHROUGH,
      .threshold_bytes = SUMMARIZER_DEFAULT_THRESHOLD,
      .target_summary_words = SUMMARIZER_DEFAULT_TARGET_WORDS,
      .target_ratio = TFIDF_DEFAULT_RATIO
   };

   // Config system variables
   const char *config_path = NULL;  // Explicit config file path from --config
   int dump_config = 0;             // --dump-config flag
   int dump_settings = 0;           // --dump-settings flag

   // CLI override flags - track which settings were set via CLI (takes priority over config file)
   // Using bitfield for efficiency: 4 bytes instead of 48+ bytes for individual ints
   enum {
      CLI_OVERRIDE_COMMAND_MODE = (1 << 0),
      CLI_OVERRIDE_WHISPER_MODEL = (1 << 1),
      CLI_OVERRIDE_WHISPER_PATH = (1 << 2),
      CLI_OVERRIDE_LOG_FILE = (1 << 4),
      CLI_OVERRIDE_MIC_RECORD = (1 << 5),
      CLI_OVERRIDE_ASR_RECORD = (1 << 6),
      CLI_OVERRIDE_AEC_RECORD = (1 << 7),
      CLI_OVERRIDE_TUI = (1 << 8),
      CLI_OVERRIDE_AUDIO_BACKEND = (1 << 9),
      CLI_OVERRIDE_SUMMARIZER_BACKEND = (1 << 10),
      CLI_OVERRIDE_SUMMARIZER_THRESHOLD = (1 << 11),
      CLI_OVERRIDE_RECORD_PATH = (1 << 12),
   };
   uint32_t cli_overrides = 0;

   // Audio backend selection (default: auto-detect)
   audio_backend_type_t audio_backend_type = AUDIO_BACKEND_AUTO;

   // Server mode: no local audio capture/playback (WebUI + satellites only)
   int server_mode = 0;

   // Construct default Whisper base model path
   snprintf(whisper_full_path, sizeof(whisper_full_path), "%s/ggml-%s.bin", whisper_path,
            whisper_model);
   asr_model_path = whisper_full_path;

   // Save argv early for potential restart via execve()
   dawn_save_argv(argc, argv);

   OLOG_INFO("%s Version %s: %s\n", APP_NAME, VERSION_NUMBER, dawn_git_sha);

   // Initialize curl globally and register cleanup handler
   curl_global_init(CURL_GLOBAL_DEFAULT);
   atexit(curl_global_cleanup);

   /* Short options; -R (AEC) and -T/-t (TUI) exist only when built in. */
   static const char short_options[] = "c:d:hl:LCDA:W:w:M:r::a::"
#ifdef ENABLE_AEC
                                       "R::"
#endif
#ifdef ENABLE_TUI
                                       "Tt:"
#endif
                                       "B";
   while ((opt = getopt_long(argc, argv, short_options, long_options, &option_index)) != -1) {
      switch (opt) {
         case 'c':
            safe_strscpy(pcm_capture_device, optarg);
            break;
         case 'd':
            safe_strscpy(pcm_playback_device, optarg);
            break;
         case 'h':
            display_help(argc, argv);
            exit(EXIT_SUCCESS);
         case 'l':
            log_filename = optarg;
            cli_overrides |= CLI_OVERRIDE_LOG_FILE;
            break;
         case 'L':
            command_processing_mode = CMD_MODE_LLM_ONLY;
            cli_overrides |= CLI_OVERRIDE_COMMAND_MODE;
            OLOG_INFO("LLM-only command processing enabled (CLI override)");
            break;
         case 'C':
            command_processing_mode = CMD_MODE_DIRECT_FIRST;
            cli_overrides |= CLI_OVERRIDE_COMMAND_MODE;
            OLOG_INFO("Commands-first with LLM fallback enabled (CLI override)");
            break;
         case 'D':
            command_processing_mode = CMD_MODE_DIRECT_ONLY;
            cli_overrides |= CLI_OVERRIDE_COMMAND_MODE;
            OLOG_INFO("Direct commands only mode enabled (CLI override)");
            break;
         case 'W':
            whisper_model = optarg;
            cli_overrides |= CLI_OVERRIDE_WHISPER_MODEL;
            OLOG_INFO("Whisper model set to: %s (CLI override)", whisper_model);
            break;
         case 'w':
            whisper_path = optarg;
            cli_overrides |= CLI_OVERRIDE_WHISPER_PATH;
            OLOG_INFO("Whisper models path set to: %s (CLI override)", whisper_path);
            break;
         case 'A':
#ifdef ENABLE_VOSK
            if (strcmp(optarg, "vosk") == 0) {
               asr_engine = ASR_ENGINE_VOSK;
               asr_model_path = "../models/vosk-model";  // Relative to build/
               OLOG_INFO("Using Vosk ASR engine");
            } else
#endif
                if (strcmp(optarg, "whisper") == 0) {
               asr_engine = ASR_ENGINE_WHISPER;
               // Construct full path: whisper_path/ggml-MODEL.bin
               snprintf(whisper_full_path, sizeof(whisper_full_path), "%s/ggml-%s.bin",
                        whisper_path, whisper_model);
               asr_model_path = whisper_full_path;
               OLOG_INFO("Using Whisper ASR engine with model: %s", asr_model_path);
            } else {
#ifdef ENABLE_VOSK
               OLOG_ERROR("Unknown ASR engine: %s. Using Whisper (default).", optarg);
#else
               OLOG_ERROR("Unknown ASR engine: %s (Vosk support not compiled in). Using Whisper.",
                          optarg);
#endif
            }
            break;
         case 'M':
#ifdef DAWN_ENABLE_MUSIC_TOOL
            set_music_directory(optarg);
            OLOG_INFO("Music directory set to: %s", optarg);
#else
            OLOG_WARNING("Music tool not compiled in, -M ignored");
#endif
            break;
#ifdef ENABLE_TUI
         case 'T':
            enable_tui = 1;
            cli_overrides |= CLI_OVERRIDE_TUI;
            OLOG_INFO("TUI mode enabled via CLI");
            break;
         case 't':
            if (strcasecmp(optarg, "green") == 0) {
               tui_theme = TUI_THEME_GREEN;
            } else if (strcasecmp(optarg, "blue") == 0) {
               tui_theme = TUI_THEME_BLUE;
            } else if (strcasecmp(optarg, "bw") == 0) {
               tui_theme = TUI_THEME_BW;
            } else {
               OLOG_WARNING("Unknown TUI theme: %s. Using green.", optarg);
               tui_theme = TUI_THEME_GREEN;
            }
            OLOG_INFO("TUI theme set to: %s", optarg);
            break;
#endif
         case 'r':
            // Enable mic recording, optionally with a directory
            mic_enable_recording(true);
            cli_overrides |= CLI_OVERRIDE_MIC_RECORD;
            if (optarg) {
               mic_set_recording_dir(optarg);
               cli_overrides |= CLI_OVERRIDE_RECORD_PATH;
            }
            OLOG_INFO("Mic recording enabled via CLI (dir: %s)", optarg ? optarg : "/tmp");
            break;
         case 'a':
            // Enable ASR recording, optionally with a directory
            // Recording starts/stops per-utterance in asr_reset()/asr_finalize()
            asr_enable_recording(true);
            cli_overrides |= CLI_OVERRIDE_ASR_RECORD;
            if (optarg) {
               asr_set_recording_dir(optarg);
               cli_overrides |= CLI_OVERRIDE_RECORD_PATH;
            }
            OLOG_INFO("ASR recording enabled via CLI (dir: %s)", optarg ? optarg : "/tmp");
            break;
#ifdef ENABLE_AEC
         case 'R':
            // Enable AEC recording, optionally with a directory
            aec_enable_recording(true);
            cli_overrides |= CLI_OVERRIDE_AEC_RECORD;
            if (optarg) {
               aec_set_recording_dir(optarg);
               cli_overrides |= CLI_OVERRIDE_RECORD_PATH;
            }
            OLOG_INFO("AEC recording enabled via CLI (dir: %s)", optarg ? optarg : "/tmp");
            break;
#endif
         case 'B':
            g_bargein_user_disabled = 1;
            OLOG_INFO("Barge-in disabled: speech during TTS will be ignored");
            break;
         case 256:  // --summarize-backend
            summarizer_config.backend = search_summarizer_parse_backend(optarg);
            cli_overrides |= CLI_OVERRIDE_SUMMARIZER_BACKEND;
            OLOG_INFO("Search summarization backend: %s (CLI override)",
                      search_summarizer_backend_name(summarizer_config.backend));
            break;
         case 257: {  // --summarize-threshold
            char *end = NULL;
            errno = 0;
            const unsigned long long bytes = strtoull(optarg, &end, 10);
            if (optarg[0] == '-' || end == optarg || *end != '\0' || errno != 0 ||
                bytes > SIZE_MAX) {
               fprintf(stderr, "--summarize-threshold needs a byte count, got '%s'\n", optarg);
               exit(EXIT_FAILURE);
            }
            summarizer_config.threshold_bytes = (size_t)bytes;
            cli_overrides |= CLI_OVERRIDE_SUMMARIZER_THRESHOLD;
            OLOG_INFO("Search summarization threshold: %zu bytes (CLI override)",
                      summarizer_config.threshold_bytes);
            break;
         }
         case 258:  // --config
            config_path = optarg;
            break;
         case 259:  // --dump-config
            dump_config = 1;
            break;
         case 261:  // --dump-settings
            dump_settings = 1;
            break;
         case 260:  // --audio-backend
            audio_backend_type = audio_backend_parse_type(optarg);
            cli_overrides |= CLI_OVERRIDE_AUDIO_BACKEND;
            OLOG_INFO("Audio backend set to: %s (CLI override)",
                      audio_backend_type_name(audio_backend_type));
            break;
         case 262:  // --server
            server_mode = 1;
            safe_strscpy(g_config.general.mode, "server");
            OLOG_INFO("Server mode: ENABLED (no local audio capture/playback)");
            break;
         case '?':
            display_help(argc, argv);
            exit(EXIT_FAILURE);
         default:
            display_help(argc, argv);
            exit(EXIT_FAILURE);
      }
   }

   // =========================================================================
   // Configuration System Initialization
   // Priority: Defaults -> Config file -> Environment -> CLI args (later)
   // =========================================================================

   // Step 1: Initialize with compile-time defaults
   config_set_defaults(&g_config);
   config_set_secrets_defaults(&g_secrets);

   // Step 2: Load configuration from file (if available)
   // config_load_from_search handles both explicit path and search logic
   int config_result = config_load_from_search(config_path, &g_config);
   if (config_path && config_result != 0) {
      // Explicit path was given but failed to load - this is an error
      fprintf(stderr, "Error: Failed to load config file: %s\n", config_path);
      return 1;
   }
   // If config_result != 0 without explicit path, no config file found - using defaults (OK)
   (void)config_result;  // Suppress unused warning when no explicit path given

   // Step 3: Load secrets file (search default locations)
   config_load_secrets_from_search(&g_secrets);

   // Step 4: Apply environment variable overrides (highest priority before CLI)
   config_apply_env(&g_config, &g_secrets);

   // Step 4a: Apply forward migrations of retired settings (must run after env
   // overrides can set a legacy value, and before config_validate below).
   config_migrate(&g_config);

   // Apply the configured timezone (file or DAWN_LOCALIZATION_TIMEZONE, so
   // after the overrides) to the process environment and resolve the daemon's
   // zone.  localtime_r and mktime use TZ; the per-user zone falls back to
   // tz_daemon().  Before any time-dependent code (greetings, scheduler, LLM
   // context).
   if (g_config.localization.timezone[0] != '\0') {
      setenv("TZ", g_config.localization.timezone, 1);
      tzset();
      OLOG_INFO("Timezone set to %s", g_config.localization.timezone);
   }
   tz_daemon_init(g_config.localization.timezone);

   // Step 4b: Resolve '~' in filesystem paths ONCE, into the runtime-only
   // *_resolved fields, so every consumer reads an already-expanded path
   // instead of each remembering to call path_expand_tilde. Runs after env +
   // migrations (which can still change the raw paths) and before any consumer
   // uses them. Raw fields stay untouched so config_write_toml round-trips '~'.
   resolve_config_path(g_config.paths.data_dir, g_config.paths.data_dir_resolved,
                       sizeof(g_config.paths.data_dir_resolved));
   resolve_config_path(g_config.paths.music_dir, g_config.paths.music_dir_resolved,
                       sizeof(g_config.paths.music_dir_resolved));

   // Step 4b: Apply config-based settings (CLI overrides take precedence)
   if (!(cli_overrides & CLI_OVERRIDE_COMMAND_MODE) &&
       g_config.commands.processing_mode[0] != '\0') {
      if (strcmp(g_config.commands.processing_mode, "llm_only") == 0) {
         command_processing_mode = CMD_MODE_LLM_ONLY;
      } else if (strcmp(g_config.commands.processing_mode, "direct_first") == 0) {
         command_processing_mode = CMD_MODE_DIRECT_FIRST;
      } else if (strcmp(g_config.commands.processing_mode, "direct_only") == 0) {
         command_processing_mode = CMD_MODE_DIRECT_ONLY;
      }
      /* Note: Invalid values would be caught by config_validate() above */
   }

   // Apply ASR config (CLI overrides take precedence)
   if (!(cli_overrides & CLI_OVERRIDE_WHISPER_MODEL) && g_config.asr.model[0] != '\0') {
      whisper_model = g_config.asr.model;
      OLOG_INFO("Whisper model from config: %s", whisper_model);
   }
   if (!(cli_overrides & CLI_OVERRIDE_WHISPER_PATH) && g_config.asr.models_path[0] != '\0') {
      whisper_path = g_config.asr.models_path;
      OLOG_INFO("Whisper models path from config: %s", whisper_path);
   }

   // Reconstruct Whisper path if either model or path came from config
   if (asr_engine == ASR_ENGINE_WHISPER) {
      snprintf(whisper_full_path, sizeof(whisper_full_path), "%s/ggml-%s.bin", whisper_path,
               whisper_model);
      asr_model_path = whisper_full_path;
   }

#ifdef ENABLE_TUI
   // Apply TUI config (CLI overrides take precedence)
   if (!(cli_overrides & CLI_OVERRIDE_TUI) && g_config.tui.enabled) {
      enable_tui = 1;
      OLOG_INFO("TUI mode enabled from config");
   }
#endif

   // Apply log file config (CLI overrides take precedence)
   if (!(cli_overrides & CLI_OVERRIDE_LOG_FILE) && g_config.general.log_file[0] != '\0') {
      log_filename = g_config.general.log_file;
      OLOG_INFO("Log file from config: %s", log_filename);
   }

   // Apply debug recording config (CLI overrides take precedence)
   // Set recording directory first if configured (but not if CLI provided a path)
   if (!(cli_overrides & CLI_OVERRIDE_RECORD_PATH) && g_config.debug.record_path[0] != '\0') {
      mic_set_recording_dir(g_config.debug.record_path);
      asr_set_recording_dir(g_config.debug.record_path);
#ifdef ENABLE_AEC
      aec_set_recording_dir(g_config.debug.record_path);
#endif
      OLOG_INFO("Debug recording path from config: %s", g_config.debug.record_path);
   }
   // Enable recordings from config if CLI didn't set them
   if (!(cli_overrides & CLI_OVERRIDE_MIC_RECORD) && g_config.debug.mic_record) {
      mic_enable_recording(true);
      OLOG_INFO("Mic recording enabled from config");
   }
   if (!(cli_overrides & CLI_OVERRIDE_ASR_RECORD) && g_config.debug.asr_record) {
      asr_enable_recording(true);
      OLOG_INFO("ASR recording enabled from config");
   }
#ifdef ENABLE_AEC
   if (!(cli_overrides & CLI_OVERRIDE_AEC_RECORD) && g_config.debug.aec_record) {
      aec_enable_recording(true);
      OLOG_INFO("AEC recording enabled from config");
   }
#endif
   // Apply audio backend from config if CLI didn't set it
   if (!(cli_overrides & CLI_OVERRIDE_AUDIO_BACKEND) && g_config.audio.backend[0] != '\0') {
      audio_backend_type = audio_backend_parse_type(g_config.audio.backend);
      OLOG_INFO("Audio backend from config: %s", audio_backend_type_name(audio_backend_type));
   }

   // Apply server mode from config (CLI --server takes precedence)
   if (!server_mode && strcmp(g_config.general.mode, "server") == 0) {
      server_mode = 1;
      OLOG_INFO("Server mode: ENABLED (from config [general] mode = \"server\")");
   }

   // Apply search summarizer settings from config if CLI didn't set them
   if (!(cli_overrides & CLI_OVERRIDE_SUMMARIZER_BACKEND) &&
       g_config.search.summarizer.backend[0] != '\0') {
      summarizer_config.backend = search_summarizer_parse_backend(
          g_config.search.summarizer.backend);
      OLOG_INFO("Search summarizer backend from config: %s",
                search_summarizer_backend_name(summarizer_config.backend));
   }
   if (!(cli_overrides & CLI_OVERRIDE_SUMMARIZER_THRESHOLD) &&
       g_config.search.summarizer.threshold_bytes > 0) {
      summarizer_config.threshold_bytes = g_config.search.summarizer.threshold_bytes;
      OLOG_INFO("Search summarizer threshold from config: %zu bytes",
                summarizer_config.threshold_bytes);
   }
   if (g_config.search.summarizer.target_words > 0) {
      summarizer_config.target_summary_words = g_config.search.summarizer.target_words;
      OLOG_INFO("Search summarizer target words from config: %zu",
                summarizer_config.target_summary_words);
   }
   if (g_config.search.summarizer.target_ratio > 0.0f) {
      summarizer_config.target_ratio = g_config.search.summarizer.target_ratio;
      OLOG_INFO("Search summarizer target ratio from config: %.2f", summarizer_config.target_ratio);
   }

   // Step 5: Handle --dump-config (print effective config and exit)
   if (dump_config) {
      config_dump(&g_config);
      return 0;
   }

   // Step 5b: Handle --dump-settings (print all settings with sources and exit)
   if (dump_settings) {
      config_dump_settings(&g_config, &g_secrets, config_get_loaded_path());
      return 0;
   }

   // Step 6: Validate configuration
   config_error_t config_errors[32];
   int error_count = config_validate(&g_config, &g_secrets, config_errors, 32);
   if (error_count > 0) {
      config_print_errors(config_errors, error_count);
      return 1;
   }

   // Step 6a: A stored copy of a built-in persona would hide the current one
   llm_persona_drop_builtin_copy();

   // Step 7: Initialize wake words from config (must be after config is finalized)
   init_wake_words();
   wake_word_init(g_config.general.ai_name);            /* Shared module for WebUI always-on */
   utterance_dedup_init(g_config.asr.dedup_window_sec); /* Cross-device utterance dedup gate */

   // Step 8: Initialize preroll buffer size from config
   // Buffer is statically allocated (VAD_PREROLL_MAX_BYTES), we just set the usable portion
   {
      int preroll_ms = g_config.vad.preroll_ms;
      if (preroll_ms <= 0) {
         preroll_ms = VAD_PREROLL_DEFAULT_MS;
      } else if (preroll_ms > VAD_PREROLL_MAX_MS) {
         fprintf(stderr, "Warning: vad.preroll_ms=%d exceeds max %d, clamping\n", preroll_ms,
                 VAD_PREROLL_MAX_MS);
         preroll_ms = VAD_PREROLL_MAX_MS;
      }
      // Calculate usable buffer size: 16kHz * 1 channel * 2 bytes * ms / 1000
      preroll_buffer_size = (size_t)(16000 * 1 * 2 * preroll_ms / 1000);
      // Static array is zero-initialized, no malloc needed
   }

   // Initialize logging
   if (log_filename) {
      if (init_logging(log_filename, LOG_TO_FILE) != 0) {
         fprintf(stderr, "Failed to initialize logging to file: %s\n", log_filename);
         return 1;
      }
   } else {
      if (init_logging(NULL, LOG_TO_CONSOLE) != 0) {
         fprintf(stderr, "Failed to initialize logging to console\n");
         return 1;
      }
   }

   /* Route DAWN_LOG_* from the common library through log_message(). */
   logging_bridge_install();

#ifdef ENABLE_TUI
   // Initialize TUI if enabled
   if (enable_tui) {
      if (tui_init(tui_theme) != 0) {
         OLOG_WARNING("TUI initialization failed, falling back to console mode");
         enable_tui = 0;
      } else {
         OLOG_INFO("TUI initialized with %s theme", tui_theme == TUI_THEME_GREEN  ? "green"
                                                    : tui_theme == TUI_THEME_BLUE ? "blue"
                                                    : tui_theme == TUI_THEME_BW   ? "black/white"
                                                                                  : "unknown");
         // Suppress console logging to avoid interfering with TUI
         logging_suppress_console(1);
      }
   }
#endif

   if (strcmp(pcm_capture_device, "") == 0) {
      safe_strscpy(pcm_capture_device, g_config.audio.capture_device);
   }

   if (strcmp(pcm_playback_device, "") == 0) {
      safe_strscpy(pcm_playback_device, g_config.audio.playback_device);
   }

   // Initialize metrics system (before anything records, and before LLM so config is tracked)
   if (metrics_init() != 0) {
      OLOG_WARNING("Failed to initialize metrics system - continuing without metrics");
   }

   /* Storage, before anything that can use it: tools start threads, MQTT and
    * the WebUI take input.  The database opens (and migrates) here, before any
    * other thread exists.  data_dir_resolved was tilde-expanded at startup. */
   const char *expanded_data_dir = g_config.paths.data_dir_resolved;
   char auth_db_path[CONFIG_PATH_MAX + 16];
   snprintf(auth_db_path, sizeof(auth_db_path), "%s/auth.db", expanded_data_dir);
   bool auth_db_ready = (auth_db_init(auth_db_path) == AUTH_DB_SUCCESS);
   if (!auth_db_ready) {
      OLOG_ERROR("Failed to initialize database - memory system disabled");
      OLOG_ERROR("  Hint: Check file permissions on %s", expanded_data_dir);
   }

#ifdef ENABLE_AUTH
   bool auth_crypto_ok = (auth_crypto_init() == AUTH_CRYPTO_SUCCESS);
   if (!auth_crypto_ok) {
      OLOG_ERROR("Failed to initialize auth crypto - authentication disabled");
   } else {
      /* Initialize image storage (depends on auth_db for metadata) */
      image_store_config_t img_config = {
         .max_size = (size_t)g_config.images.max_size_mb * 1024 * 1024,
         .max_per_user = g_config.images.max_per_user,
         .retention_days = g_config.images.retention_days,
         .cache_size_mb = g_config.images.cache_size_mb,
         .data_dir = expanded_data_dir,
      };
      if (image_store_init(&img_config) != IMAGE_STORE_SUCCESS) {
         OLOG_WARNING("Failed to initialize image store - vision uploads disabled");
      }

      /* Initialize document-original storage (shares the blob store with images).
       * Always initialize, even when originals are disabled, so the maintenance
       * sweep and account-deletion purge can still reclaim files left over from a
       * previously-enabled period.  New writes are gated on `originals_enabled`
       * at the upload path, not here. */
      if (document_originals_init(&g_config.documents, expanded_data_dir) != 0) {
         OLOG_WARNING("Failed to initialize document original store - originals not retained");
      }
   }
#endif

   // Initialize tool registry (modular tool system)
   // Graceful degradation: continue without tools if init fails
   bool tools_available = true;
   if (tool_registry_init() != 0) {
      OLOG_ERROR("Tool registry init failed - operating in degraded mode (no commands)");
      tools_available = false;
   }

   if (tools_available) {
      // Register all modular tools (conditionally compiled via DAWN_ENABLE_X_TOOL)
      tools_register_all();

      // Parse tool-specific config sections from config file
      // Tools must be registered before this call (via DAWN_ENABLE_X_TOOL defines)
      const char *loaded_config_path = config_get_loaded_path();
      if (loaded_config_path && strcmp(loaded_config_path, "(none - using defaults)") != 0) {
         if (tool_registry_parse_configs(loaded_config_path) != 0) {
            OLOG_WARNING("Tool config parsing failed - tools using defaults");
         }
      }

      // Initialize all registered tools (calls each tool's init function)
      if (tool_registry_init_tools() != 0) {
         OLOG_WARNING("Tool initialization failed - some tools may be unavailable");
      }

      // Lock registry to prevent further registrations during runtime
      tool_registry_lock();
   } else {
      OLOG_WARNING("Commands/tools disabled - voice interaction still available");
   }

   // Initialize LLM system early - must happen before prompt is built
   // so llm_tools_enabled() returns correct value for native tool calling
   llm_init();
   if (auth_db_ready) {
      /* Once: conversations stored on the default follow it from now on. */
      llm_selection_t def;
      llm_default_selection(&def);
      int unpinned = 0;
      if (conv_db_unpin_default_llm(def.type == LLM_LOCAL ? "local" : "cloud",
                                    cloud_provider_to_string(def.provider), def.model,
                                    &unpinned) == AUTH_DB_SUCCESS &&
          unpinned > 0) {
         OLOG_INFO("Conversations now following the default LLM: %d", unpinned);
      }
   }

   // Initialize context management (token tracking, auto-summarization)
   llm_context_init();

   // Force early initialization of system instructions before any threads start.
   // This ensures thread-safe access since the buffers are built once and cached.
   // Warm them so a session can read them without triggering a lazy rebuild on a
   // worker thread.
   (void)get_system_instructions();

   // Initialize session manager (creates local session)
   if (session_manager_init() != 0) {
      OLOG_ERROR("Failed to initialize session manager");
      return 1;
   }
   /* One turn per conversation: posts from outside a turn are written through
    * the lease, and a turn waiting past a job's runtime limit is reported. */
   conv_post_init();
   conv_turn_lease_set_stale_after(g_config.jobs.max_runtime_sec);

   // Register the prompt builder before any turn can run.
   /* The focus-source adapters, before the prompt builder that uses them.
    * They register whether or not memory.focus_injection is on: the runtime
    * gate is in build_focus_block(), so toggling it needs no restart. */
   if (memory_focus_adapters_register_all() != SUCCESS) {
      OLOG_ERROR("Failed to register memory focus adapters");
      return FAILURE;
   }
   if (external_focus_adapters_register_all() != SUCCESS) {
      OLOG_ERROR("Failed to register external focus adapters");
      return FAILURE;
   }

   /* The per-turn prompt builder, for every surface. */
   session_manager_set_prompt_builder(dawn_build_prompt);
   /* A "remember" made before its conversation existed gets it as its source. */
   session_set_fact_source_hook(memory_db_fact_attach_sources);

   // Initialize command router for worker thread request/response
   if (command_router_init() != 0) {
      OLOG_ERROR("Failed to initialize command router");
      return 1;
   }

   session_t *local_session = session_get_local();
   if (!local_session) {
      OLOG_ERROR("Failed to get local session");
      return 1;
   }

   // The local session starts a new context: its first turn freezes the
   // prompt it runs under (session_prefix.c).
   session_clear_history(local_session);

   /* Storage-backed state, before MQTT and the WebUI take input: the local
    * owner, watches, interrupted jobs, OTA releases, embeddings. */
   /* The local mic belongs to whoever the Local Device (the speaker) is assigned
    * to on the satellite page; unassigned, to the default voice user.  This
    * requests it; the voice loop applies it. */
   if (auth_db_ready) {
      satellite_mapping_t local_map;
      if (satellite_db_get(LOCAL_PSEUDO_SATELLITE_UUID, &local_map) == AUTH_DB_SUCCESS) {
         session_request_local_owner(local_map.user_id);
      }
   }

   /* SAGE proactive attention: load per-user watches + seed the safety set on
    * first run (needs auth_db open; before the WebUI can list or edit them).
    * Master switch [attention] enabled gates whether the heartbeat tick actually
    * evaluates + delivers. */
   if (auth_db_ready) {
      attention_init();
   }

   /* Background-job session pool (needs session_manager up so it can register
    * its resolver hook).  Gated on [jobs] enabled; non-fatal on failure.  Jobs
    * deliver their results through the WebUI, so they run only in WebUI builds
    * (and the job tools are registered only there). */
#ifdef ENABLE_WEBUI
   if (g_config.jobs.enabled) {
      if (job_manager_init() != SUCCESS) {
         OLOG_WARNING("job_manager init failed - background jobs disabled");
      } else {
         job_reinvoke_init(); /* register the reinvoke_parent processor */
      }
   }
#endif

   /* OTA subsystem (after the DB is ready — it reconciles device state — and
    * before the WebUI, which reads the releases it scans).
    * Non-fatal: a failure just leaves OTA serving disabled. */
   if (ota_init() != SUCCESS) {
      OLOG_WARNING("OTA init failed - over-the-air updates disabled");
   }
#ifdef ENABLE_WEBUI
   /* Wire the fleet-rollout orchestrator's delivery to the WS push path (keeps
    * ota_rollout free of the webui dependency — it calls back through this).
    * Without WebUI there is no delivery transport, so a rollout simply refuses
    * to start ("No delivery transport registered"). */
   ota_rollout_set_push_fn(webui_ota_push);
#endif

   /* Initialize memory embeddings (non-fatal — falls back to keyword search) */
   if (g_config.memory.enabled && g_config.memory.embedding_provider[0] != '\0') {
      if (memory_embeddings_init() != 0) {
         OLOG_WARNING("Memory embeddings init failed - semantic search disabled");
      } else {
         /* Recompute takes priority: if the model changed, re-index before backfilling.
          * If no recompute is needed, fall through to the normal backfill. */
         if (memory_embed_recompute_start() != 0) {
            OLOG_WARNING("Embedding recompute worker failed to start");
         }
         /* Every user's un-embedded facts, not just the voice user's.  If the
          * re-index above is running, the sweep is parked until it completes. */
         if (g_config.memory.embedding_backfill_on_startup) {
            memory_embeddings_request_backfill_all();
         }
      }
   }


   // Initialize audio backend (runtime selection between ALSA and PulseAudio)
   // In server mode, use AUDIO_BACKEND_NONE — no local audio hardware needed
   if (server_mode) {
      audio_backend_type = AUDIO_BACKEND_NONE;
      OLOG_INFO("Server mode: using null audio backend (no local audio hardware)");
   }
   int audio_init_result = audio_backend_init(audio_backend_type);
   if (audio_init_result != AUDIO_SUCCESS) {
      if (server_mode) {
         OLOG_WARNING("Audio backend init failed in server mode — continuing without audio");
      } else {
         OLOG_ERROR("Failed to initialize audio backend: %s",
                    audio_error_string(audio_init_result));
         OLOG_ERROR("  Hint: Check PulseAudio is running (pulseaudio --check) or try [audio] "
                    "backend = \"alsa\" in dawn.toml");
         return 1;
      }
   }
   OLOG_INFO("Audio backend initialized: %s", audio_backend_type_name(audio_backend_get_type()));
   music_speaker_set_device(getPcmPlaybackDevice());

   if (!server_mode) {
      // Initialize audio decoder subsystem (FLAC, MP3, Ogg Vorbis)
      if (audio_decoder_init() != AUDIO_DECODER_SUCCESS) {
         OLOG_ERROR("Failed to initialize audio decoder subsystem");
         OLOG_ERROR("  Hint: Ensure audio libraries are installed: sudo apt install libmpg123-dev "
                    "libvorbis-dev libflac-dev");
         return 1;
      }

      // Initialize music metadata database for search by artist/title/album
      // Construct path: {data_dir}/music.db (data_dir_resolved = ~ pre-expanded)
      char music_db_path[CONFIG_PATH_MAX + 16];
      snprintf(music_db_path, sizeof(music_db_path), "%s/music.db",
               g_config.paths.data_dir_resolved);
      if (music_db_init(music_db_path) == 0) {
         char queue_db_path[CONFIG_PATH_MAX + 24];
         snprintf(queue_db_path, sizeof(queue_db_path), "%s/music_queue.db",
                  g_config.paths.data_dir_resolved);
         if (music_queue_init(queue_db_path, music_db_path) != SUCCESS) {
            OLOG_WARNING("Music queue store failed to open; queues won't be kept");
         }
         // Register available music source providers before starting scanner
         music_scanner_register_source(plex_db_get_provider());

         // Start background scanner to index music library (pre-expanded dir)
         if (music_scanner_start(g_config.paths.music_dir_resolved,
                                 g_config.music.scan_interval_minutes, music_db_path) != 0) {
            OLOG_WARNING("Music scanner failed to start");
         }
      } else {
         OLOG_WARNING("Music database init failed");
      }

      // Start dedicated audio capture thread with ring buffer
      // Ring buffer size: 262144 bytes = ~8 seconds of audio at 16kHz mono 16-bit
      // Increased to prevent audio loss during Vosk processing which can take 100-500ms
      // Realtime priority: enabled (requires cap_sys_nice capability or root)
      OLOG_INFO("Starting audio capture thread...");
      audio_capture_ctx = audio_capture_start(pcm_capture_device, 262144, 1);
      if (!audio_capture_ctx) {
         OLOG_ERROR("Failed to start audio capture thread");
         return 1;
      }
   } else {
      OLOG_INFO("Server mode: skipping audio decoder, music scanner, and audio capture");
   }

   myAudioControls.full_buff_size = DEFAULT_FRAMES * DEFAULT_CHANNELS * sizeof(int16_t);

   OLOG_INFO("max_buff_size: %u, full_buff_size: %u\n", max_buff_size,
             myAudioControls.full_buff_size);

   max_buff = (char *)malloc(max_buff_size);
   if (max_buff == NULL) {
      OLOG_ERROR("malloc() failed on max_buff.\n");

      if (audio_capture_ctx) {
         audio_capture_stop(audio_capture_ctx);
         audio_capture_ctx = NULL;
      }

      return 1;
   }

   OLOG_INFO("Init ASR: %s", asr_engine_name(asr_engine));
   // Initialize ASR engine (Vosk or Whisper)
   asr_context_t *asr_ctx = asr_init(asr_engine, asr_model_path, DEFAULT_RATE);
   if (asr_ctx == NULL) {
      OLOG_ERROR("Error initializing ASR engine: %s\n", asr_engine_name(asr_engine));

      free(max_buff);

      if (audio_capture_ctx) {
         audio_capture_stop(audio_capture_ctx);
         audio_capture_ctx = NULL;
      }

      return 1;
   }

   /* E1: scale Whisper's encoder audio context to the utterance length (faster
    * transcription) with the configured floor. 0 = disabled (full 1500 window). */
   asr_set_audio_ctx(asr_ctx, g_config.asr.audio_ctx_floor > 0 ? -g_config.asr.audio_ctx_floor : 0);

   // Initialize chunking manager (Whisper only, persistent lifecycle)
   // Only if chunking is enabled in config
   chunking_manager_t *chunk_mgr = NULL;
   if (asr_engine == ASR_ENGINE_WHISPER && g_config.vad.chunking.enabled) {
      chunk_mgr = chunking_manager_init(asr_ctx);
      if (!chunk_mgr) {
         OLOG_ERROR("Failed to initialize chunking manager");
         asr_cleanup(asr_ctx);
         free(max_buff);
         if (audio_capture_ctx) {
            audio_capture_stop(audio_capture_ctx);
            audio_capture_ctx = NULL;
         }
         return 1;
      }
      OLOG_INFO("Chunking enabled via config");
   } else if (asr_engine == ASR_ENGINE_WHISPER) {
      OLOG_INFO("Chunking disabled via config");
   }

   /* MQTT Setup - conditionally enabled via config */
   if (g_config.mqtt.enabled) {
      OLOG_INFO("Init mosquitto.");
      mosquitto_lib_init();

      mosq = mosquitto_new(NULL, true, NULL);
      if (mosq == NULL) {
         OLOG_ERROR("Error: Out of memory.\n");
         free(max_buff);
         return 1;
      }

      /* Configure callbacks. This should be done before connecting ideally. */
      mosquitto_connect_callback_set(mosq, on_connect);
      mosquitto_subscribe_callback_set(mosq, on_subscribe);
      mosquitto_message_callback_set(mosq, on_message);

      /* Set reconnect parameters (min delay, max delay, exponential backoff) */
      mosquitto_reconnect_delay_set(mosq, 2, 30, true);

      /* Set MQTT authentication if credentials are configured */
      if (g_secrets.mqtt_username[0] != '\0') {
         rc = mosquitto_username_pw_set(mosq, g_secrets.mqtt_username,
                                        g_secrets.mqtt_password[0] != '\0' ? g_secrets.mqtt_password
                                                                           : NULL);
         if (rc != MOSQ_ERR_SUCCESS) {
            OLOG_ERROR("Failed to set MQTT credentials: %s", mosquitto_strerror(rc));
            OLOG_ERROR("  Hint: Check mqtt_username/mqtt_password in secrets.toml");
         } else {
            OLOG_INFO("MQTT authentication configured for user: %s", g_secrets.mqtt_username);
         }
      } else {
         /* Who can reach the broker is its own configuration, not DAWN's to know: a
          * broker on localhost (Ubuntu's mosquitto by default) is reachable only from
          * this machine. */
         OLOG_WARNING("MQTT security: no username set (mqtt_username/mqtt_password in "
                      "secrets.toml), so unless the broker requires client certificates, any "
                      "client that can reach broker %s can send DAWN commands",
                      g_config.mqtt.broker);
      }

      /* Without TLS, what crosses the network to a broker on another machine
       * is readable on the way: commands, texts and the codes that approve
       * actions asked for by text, and the broker password. */
      if (!g_config.mqtt.tls) {
         const char *b = g_config.mqtt.broker;
         const bool local = strcmp(b, "localhost") == 0 ||
                            strcmp(b, "localhost.localdomain") == 0 || strncmp(b, "127.", 4) == 0 ||
                            strcmp(b, "::1") == 0 || strcmp(b, "[::1]") == 0 ||
                            strcmp(b, "0.0.0.0") == 0;
         if (!local) {
            OLOG_WARNING(
                "MQTT SECURITY WARNING: TLS is off and broker %s isn't localhost; if it is "
                "another machine, commands, texts and credentials cross the network "
                "unencrypted. Set tls = true in dawn.toml [mqtt].",
                b);
         }
      }

      /* Configure MQTT TLS if enabled */
      if (g_config.mqtt.tls) {
         const char *ca = g_config.mqtt.tls_ca_cert[0] ? g_config.mqtt.tls_ca_cert : NULL;
         const char *cert = g_config.mqtt.tls_cert_path[0] ? g_config.mqtt.tls_cert_path : NULL;
         const char *key = g_config.mqtt.tls_key_path[0] ? g_config.mqtt.tls_key_path : NULL;

         /* Validate cert files are readable before passing to mosquitto */
         const char *paths[] = { ca, cert, key };
         const char *labels[] = { "CA cert", "client cert", "client key" };
         bool tls_ok = true;
         for (int i = 0; i < 3; i++) {
            if (paths[i] && access(paths[i], R_OK) != 0) {
               OLOG_ERROR("MQTT TLS %s not readable: %s (%s)", labels[i], paths[i],
                          strerror(errno));
               OLOG_ERROR("  Hint: Check file path and permissions in dawn.toml [mqtt]");
               tls_ok = false;
            }
         }

         if (!tls_ok) {
            OLOG_ERROR("MQTT disabled — TLS certificate files not accessible");
            OLOG_ERROR("  Hint: Verify TLS cert paths in dawn.toml [mqtt] or set tls = false to "
                       "disable TLS");
            mosquitto_destroy(mosq);
            mosq = NULL;
            goto mqtt_disabled;
         }

         rc = mosquitto_tls_set(mosq, ca, NULL, cert, key, NULL);
         if (rc != MOSQ_ERR_SUCCESS) {
            OLOG_ERROR("MQTT disabled — TLS setup failed: %s", mosquitto_strerror(rc));
            mosquitto_destroy(mosq);
            mosq = NULL;
            goto mqtt_disabled;
         }
         OLOG_INFO("MQTT TLS enabled (CA: %s)", ca ? ca : "system default");
      }

      /* Set Last Will and Testament for immediate disconnect detection */
      if (component_status_set_lwt(mosq) != 0) {
         OLOG_WARNING("Failed to set LWT - status notifications may be delayed");
      }

      /* Connect to MQTT server (broker from config). */
      rc = mosquitto_connect(mosq, g_config.mqtt.broker, g_config.mqtt.port, 60);
      if (rc != MOSQ_ERR_SUCCESS) {
         mosquitto_destroy(mosq);
         OLOG_ERROR("Error on mosquitto_connect(): %s\n", mosquitto_strerror(rc));
         OLOG_ERROR("  Hint: Check Mosquitto is running: sudo systemctl status mosquitto");
         OLOG_ERROR("  Hint: Verify [mqtt] broker and port in dawn.toml (default: 127.0.0.1:1883)");
         free(max_buff);
         return 1;
      } else {
         OLOG_INFO("Connected to local MQTT server.\n");
      }

      /* Its loop, which reads and dispatches what arrives, starts with the
       * other inputs once the daemon is up. */

      /* Make MQTT available for command processing (WebUI, worker pool) */
      worker_pool_set_mosq(mosq);
   } else {
      OLOG_INFO("MQTT disabled by config");
   }
mqtt_disabled:

   // TTS engine init — always needed (WebUI and satellites use TTS via WebSocket)
   OLOG_INFO("Init text to speech.");
   initialize_text_to_speech(pcm_playback_device);

   if (!server_mode) {
#ifdef ENABLE_AEC
      // Initialize AEC (must be after TTS which creates the resampler)
      OLOG_INFO("Init AEC for echo cancellation.");
      aec_config_t aec_config = aec_get_default_config();

      // Auto-detect platform for mobile mode
#ifdef PLATFORM_RPI
      aec_config.mobile_mode = true;
      OLOG_INFO("AEC: Using mobile mode for Raspberry Pi");
#endif

      if (aec_init(&aec_config) != 0) {
         OLOG_WARNING("AEC initialization failed - continuing without echo cancellation");
      }
#endif

      // Initialize Silero VAD (model path relative to working directory, same as Whisper)
      OLOG_INFO("Init Silero VAD for voice activity detection.");
      char vad_model_path[512];
      snprintf(vad_model_path, sizeof(vad_model_path), "models/silero_vad_16k_op15.onnx");
      vad_ctx = vad_silero_init(vad_model_path, NULL);  // Option B: separate OrtEnv
      if (!vad_ctx) {
         OLOG_WARNING("Failed to initialize Silero VAD - proceeding without VAD");
      } else {
         vad_silero_set_probability_callback(vad_ctx, vad_metrics_callback, NULL);
         OLOG_INFO("Silero VAD initialized successfully (opset15 model, 0.311ms inference)");
      }

      // Speak greeting with AEC delay calibration (uses boot greeting to measure acoustic delay)
      tts_speak_greeting_with_calibration(timeOfDayGreeting());

      // Wait for greeting to complete before enabling barge-in
      // This prevents VAD from interrupting the greeting during calibration
      OLOG_INFO("Waiting for boot greeting to complete...");
      int tts_result = tts_wait_for_completion(10000);  // 10 second timeout
      if (tts_result == 0) {
         OLOG_INFO("Boot greeting completed successfully");
      } else {
         OLOG_WARNING("Boot greeting wait timed out - continuing anyway");
      }

      // Flush audio buffer to discard any speech captured during greeting
      if (audio_capture_ctx) {
         audio_capture_clear(audio_capture_ctx);
         OLOG_INFO("Audio buffer cleared after boot greeting");
      }
   } else {
      OLOG_INFO("Server mode: skipping AEC, VAD, and boot greeting");
   }

   // Reset VAD state to clear any detections from greeting playback
   if (vad_ctx) {
      vad_silero_reset(vad_ctx);
      OLOG_INFO("VAD state reset after boot greeting");
   }

   // Enable barge-in now that greeting is complete
   // Priority: CLI (--no-bargein) > config (audio.bargein.enabled)
   if (g_bargein_user_disabled) {
      g_bargein_disabled = 1;
      OLOG_INFO("Barge-in disabled by CLI option");
   } else if (!g_config.audio.bargein.enabled) {
      g_bargein_disabled = 1;
      OLOG_INFO("Barge-in disabled by config file");
   } else {
      g_bargein_disabled = 0;
      OLOG_INFO("Barge-in enabled after boot greeting");
   }

   // Register the signal handler for SIGINT.
   if (signal(SIGINT, signal_handler) == SIG_ERR) {
      OLOG_ERROR("Error: Unable to register signal handler.\n");
      exit(EXIT_FAILURE);
   }

   // Ignore SIGPIPE process-wide: a write to a peer-closed socket (TLS via curl
   // on the messaging listener threads, libwebsockets, mosquitto) must return
   // EPIPE to the caller, not terminate the daemon. Disposition is process-wide,
   // so this covers every thread.
   signal(SIGPIPE, SIG_IGN);


   // Initialize search summarizer
   search_summarizer_init(&summarizer_config);

   /* Now that TTS is up, say which LLM the default is, or why it can't run. */
   llm_announce_selection();

   /* Initialize worker pool for WebUI/satellite audio processing */
#ifdef ENABLE_WEBUI
   if (g_config.webui.enabled) {
      OLOG_INFO("Initializing worker pool (%d workers)...", g_config.network.workers);
      if (worker_pool_init(asr_engine, asr_model_path) != 0) {
         OLOG_WARNING("Failed to init worker pool - voice input disabled");
      }
   }
#endif

#ifdef ENABLE_WEBUI
   /* Initialize WebUI server if enabled */
   if (g_config.webui.enabled) {
      OLOG_INFO("Initializing WebUI server...");
      if (webui_server_init(0, NULL) == WEBUI_SUCCESS) {
         OLOG_INFO("WebUI server started on port %d", webui_server_get_port());

         /* Start dedicated music streaming server (port = main + 1) */
         if (webui_music_server_init(0) == 0) {
            OLOG_INFO("Music streaming server started on port %d", webui_music_server_get_port());
         } else {
            OLOG_WARNING("Failed to start music streaming server - music will use main socket");
         }
      } else {
         OLOG_WARNING("Failed to start WebUI server - continuing without WebUI");
      }
   }
#endif

#ifdef ENABLE_AUTH
   if (auth_crypto_ok) {
      /* Initialize admin socket for dawn-admin CLI communication */
      if (admin_socket_init() != 0) {
         OLOG_WARNING("Failed to initialize admin socket - CLI management disabled");
      }

      /* Start background maintenance thread for auth database cleanup */
      if (auth_maintenance_start() != 0) {
         OLOG_WARNING("Failed to start auth maintenance thread");
      }

      /* Start memory extraction recovery worker — startup pass + recurring */
      if (memory_recovery_start() != 0) {
         OLOG_WARNING("Failed to start memory recovery thread");
      }
   }
#endif

   /* Everything is up: start the inputs that take messages the moment they
    * connect.  MQTT's loop and the tools (messaging's listeners, with their
    * backlog) first, then the scheduler, whose first pass fires missed events
    * through them, TTS and the WebUI. */
   if (mosq) {
      mosquitto_loop_start(mosq);
   }
   if (tools_available && tool_registry_start_tools() != 0) {
      OLOG_WARNING("Tool start failed - some tools may be unavailable");
   }
   if (scheduler_start() != SUCCESS) {
      OLOG_WARNING("Scheduler failed to start - alarms, timers and reminders disabled");
   }

   // Main loop
   if (server_mode) {
      // Server mode: no local audio state machine
      // WebUI, satellites, MQTT, scheduler, etc. run on their own threads
      // Main thread just waits for shutdown signal
      OLOG_INFO("Server mode active — WebUI and satellite connections ready");
      OLOG_INFO("Access WebUI at http%s://%s:%d", g_config.webui.https ? "s" : "",
                g_config.webui.bind_address[0] ? g_config.webui.bind_address : "0.0.0.0",
                g_config.webui.port);
      while (!quit) {
         sleep(1);
         main_heartbeat_tick(time(NULL));
      }
      goto server_shutdown;
   }

   OLOG_INFO("Listening...\n");
   while (!quit) {
      /* This loop runs many times a second; the heartbeat runs once per second. */
      {
         static time_t s_last_heartbeat = 0;
         time_t now = time(NULL);
         if (now != s_last_heartbeat) {
            s_last_heartbeat = now;
            main_heartbeat_tick(now);
         }
      }

#ifdef ENABLE_TUI
      // TUI update and input handling (runs at roughly 10-20 Hz based on loop timing)
      if (enable_tui) {
         tui_update();
         if (tui_handle_input()) {
            // User requested quit from TUI
            quit = 1;
            break;
         }
      }
#endif

      // Check if LLM thread has completed (non-blocking check)
      if (s_llm_thread_joinable && !llm_processing) {
         // LLM just completed - process the response
         OLOG_INFO("LLM thread completed - processing response");

         // Record pipeline completion time (ASR to LLM response complete)
         struct timeval pipeline_end_time;
         gettimeofday(&pipeline_end_time, NULL);
         double pipeline_ms = (pipeline_end_time.tv_sec - pipeline_start_time.tv_sec) * 1000.0 +
                              (pipeline_end_time.tv_usec - pipeline_start_time.tv_usec) / 1000.0;
         metrics_record_pipeline_total(pipeline_ms);
         OLOG_INFO("Pipeline time (ASR to LLM complete): %.1f ms", pipeline_ms);

         pthread_mutex_lock(&llm_mutex);
         char *response_text = llm_response_text;
         llm_response_text = NULL;  // Transfer ownership
         pthread_mutex_unlock(&llm_mutex);

         // Join the thread to clean up resources
         pthread_join(llm_thread, NULL);
         s_llm_thread_joinable = false;
         const bool stopped_by_user = s_reply_stopped_by_user;
         s_reply_stopped_by_user = false;
         /* The worker is done: this thread finishes the turn (its reply, or a
          * rollback) and ends it. */
         session_set_turn_token(s_local_turn_token);

         // Check if response was interrupted
         if (response_text == NULL && llm_is_interrupt_requested()) {
            OLOG_INFO("LLM was interrupted - discarding partial response");
            llm_clear_interrupt();

            /* Stopped by the user: keep the question with a stopped note, so
             * "do that again" still has it.  Interrupted by a new request: take
             * the whole exchange back out.  Either way the tool calls and
             * results the turn got to go (a lone tool call without its result
             * is rejected by the provider next turn). */
            if (!stopped_by_user || !session_stop_turn(local_session, STOPPED_REPLY_NOTE)) {
               (void)session_rollback_turn(local_session);
            }
         } else if (response_text != NULL) {
            // Process successful response
            OLOG_WARNING("AI: %s\n", response_text);

            // Update TUI with full raw LLM response (tags included, for debugging)
            metrics_set_last_ai_response(response_text);

            // TTS already handled by streaming callback - no need to call text_to_speech here.
            // Note: We don't touch TTS state here - let the state machine handle it.
            // If user interrupts with wake word, state machine will discard TTS;
            // without wake word, state machine will resume TTS.

            // Finalize to canonical clean text (strip residual tags + trailing
            // whitespace) and persist THAT to conversation history so the model
            // never sees stray tags on the next turn.  (Phase 1 will thread the
            // local session here for citation resolution.)
            response_final_t fin;
            /* A reply that couldn't be finalized is never stored raw (its
             * markers undefused): nothing goes into the history. */
            const bool finalized = llm_response_finalize(session_get_local(), response_text,
                                                         &fin) == SUCCESS;
            const char *history_text = finalized ? fin.text : "";

            // Skip empty content (an all-tags or whitespace-only response finalizes
            // to "") — an empty assistant message makes Claude reject the next turn.
            // Mirrors the guard in llm_call_finalize.
            if (history_text[0] != '\0') {
               session_add_turn_message(local_session, "assistant", history_text);
            } else if ((llm_response_wordless || (finalized && response_text[0] != '\0')) &&
                       !stopped_by_user) {
               /* The model ended without a word, or with only tags (a local
                * model's lone end-of-turn marker): told at the next question.  A
                * reply that couldn't be finalized may have been spoken: not this. */
               local_session->turn_failure = SESSION_TURN_FAILURE_NO_REPLY;
               (void)session_turn_mark_failed(local_session);
            }

            response_final_free(&fin);  // safe: fin.text is NULL on the finalize-failure path
            free(response_text);

            /* Mark successful interaction complete for idle timeout tracking */
            session_update_interaction_complete(local_session);
         } else if (llm_response_silent) {
            // Tool handled its own output (skip_followup with no text response)
            OLOG_INFO("Tool completed silently (no text response expected)");
            pthread_mutex_lock(&tts_mutex);
            if (tts_playback_state == TTS_PLAYBACK_PAUSE) {
               tts_playback_state = TTS_PLAYBACK_DISCARD;
               pthread_cond_signal(&tts_cond);
            }
            pthread_mutex_unlock(&tts_mutex);
         } else {
            // Response is NULL but not interrupted and not silent - error case
            pthread_mutex_lock(&tts_mutex);
            if (tts_playback_state == TTS_PLAYBACK_PAUSE) {
               tts_playback_state = TTS_PLAYBACK_DISCARD;
               pthread_cond_signal(&tts_cond);
            }
            pthread_mutex_unlock(&tts_mutex);

            OLOG_ERROR("LLM error - no response");
            /* The model is told at the next question (the session's live history). */
            local_session->turn_failure = llm_error_is_transient(llm_response_error)
                                              ? SESSION_TURN_FAILURE_UNAVAILABLE
                                              : SESSION_TURN_FAILURE_ERROR;
            (void)session_turn_mark_failed(local_session);
            text_to_speech("I'm sorry but I'm currently unavailable.");
         }
         end_local_turn();
      }

      publish_ai_state(recState);
      switch (recState) {
         case DAWN_STATE_SILENCE:
            pthread_mutex_lock(&tts_mutex);
            if (tts_playback_state == TTS_PLAYBACK_PAUSE) {
               tts_playback_state = TTS_PLAYBACK_PLAY;
               pthread_cond_signal(&tts_cond);
            }
            pthread_mutex_unlock(&tts_mutex);


            /* Check for text input from any source (TUI, MQTT device relay, future REST).
             * Gated on !llm_processing so a queued item is never popped into a turn while
             * the worker is running — it waits until the pipeline is free, so a
             * turn never starts while another is running. */
            apply_local_owner_change(local_session);
            if (take_voice_command(&command_text, &recState, &silenceNextState) ||
                (!local_llm_busy() &&
                 check_and_process_input_queue(&command_text, &recState, &silenceNextState))) {
               break;
            }

            /* Check voice conversation idle timeout (only when not processing LLM) */
            if (!local_llm_busy() && g_config.memory.enabled &&
                g_config.memory.conversation_idle_timeout_min > 0) {
               time_t last_interaction = local_session->last_interaction_complete;
               if (last_interaction > 0 && session_has_messages(local_session)) {
                  time_t idle_sec = time(NULL) - last_interaction;
                  time_t timeout_sec = g_config.memory.conversation_idle_timeout_min * 60;

                  if (idle_sec >= timeout_sec) {
                     OLOG_INFO("Session 0: Idle timeout after %d minutes, saving conversation",
                               g_config.memory.conversation_idle_timeout_min);
                     int64_t conv_id = 0;
                     if (session_save_voice_conversation(local_session, &conv_id) == 0 &&
                         conv_id > 0) {
                        OLOG_INFO("Session 0: Saved as conversation %lld", (long long)conv_id);
                     }
                  }
               }
            }

            capture_buffer(&myAudioControls, max_buff, max_buff_size, &buff_size);

            // Store audio in pre-roll buffer (circular buffer for speech padding)
            if (buff_size > 0) {
               size_t bytes_to_copy = buff_size;
               // Wrap around if necessary
               if (preroll_write_pos + bytes_to_copy > preroll_buffer_size) {
                  size_t first_chunk = preroll_buffer_size - preroll_write_pos;
                  size_t second_chunk = bytes_to_copy - first_chunk;
                  memcpy(preroll_buffer + preroll_write_pos, max_buff, first_chunk);
                  memcpy(preroll_buffer, max_buff + first_chunk, second_chunk);
                  preroll_write_pos = second_chunk;
               } else {
                  memcpy(preroll_buffer + preroll_write_pos, max_buff, bytes_to_copy);
                  preroll_write_pos += bytes_to_copy;
                  // Handle exact boundary case - wrap to 0 when reaching buffer end
                  if (preroll_write_pos >= preroll_buffer_size) {
                     preroll_write_pos = 0;
                  }
               }
               // Track valid bytes (up to buffer capacity)
               preroll_valid_bytes = (preroll_valid_bytes + bytes_to_copy > preroll_buffer_size)
                                         ? preroll_buffer_size
                                         : preroll_valid_bytes + bytes_to_copy;
            }

            // VAD-based wake word detection
            int speech_detected = 0;
            static int vad_debug_counter = 0;
            static int tts_vad_debounce = 0;  // Consecutive VAD detections during TTS
            static struct timespec
                tts_last_active;  // Timestamp when TTS was last active (monotonic)
            static struct timespec
                tts_started_at;  // Timestamp when TTS started playing (for startup cooldown)
            static int tts_was_playing = 0;  // Track TTS state transitions
            static int tts_timer_initialized = 0;
            static dawn_state_t prev_vad_state = DAWN_STATE_INVALID;  // Track state transitions

            // Music ducking state (reduces volume during speech detection)
            static int music_ducked = 0;               // Currently ducked?
            static struct timespec music_last_speech;  // Last speech detection time
            static int music_duck_initialized = 0;

            // Initialize timer on first run (ideally would be in main(), but keeping locality)
            if (!tts_timer_initialized) {
               clock_gettime(CLOCK_MONOTONIC, &tts_last_active);
               tts_last_active.tv_sec -= 10;      // Start 10s in the past (no cooldown at startup)
               tts_started_at = tts_last_active;  // Also initialize startup timer
               tts_timer_initialized = 1;
            }

            // Initialize music ducking timer
            if (!music_duck_initialized) {
               clock_gettime(CLOCK_MONOTONIC, &music_last_speech);
               music_last_speech.tv_sec -= 10;  // Start in the past (no ducking at startup)
               music_duck_initialized = 1;
            }

            // Reset debounce counter on state entry (prevents stale state from previous TTS)
            if (prev_vad_state != DAWN_STATE_SILENCE) {
               tts_vad_debounce = 0;
            }
            prev_vad_state = DAWN_STATE_SILENCE;

            if (vad_ctx && buff_size >= VAD_SAMPLE_SIZE * sizeof(int16_t)) {
               // Process through VAD (requires 512 samples = 32ms at 16kHz)
               const int16_t *samples = (const int16_t *)max_buff;
               vad_speech_prob = vad_silero_process(vad_ctx, samples, VAD_SAMPLE_SIZE);

               // Increment counter (used for periodic stats logging)
               vad_debug_counter++;

#ifdef ENABLE_AEC
               // AEC statistics logging every 600 iterations (~60 seconds)
               static unsigned int aec_stats_counter = 0;
               if (++aec_stats_counter >= 600) {
                  aec_stats_counter = 0;
                  aec_stats_t stats;
                  if (aec_get_stats(&stats) == 0 && stats.is_active) {
                     OLOG_INFO("AEC Stats: delay=%dms, processed=%llu, passed=%llu, errors=%d, "
                               "avg_time=%.1fus",
                               stats.estimated_delay_ms, (unsigned long long)stats.frames_processed,
                               (unsigned long long)stats.frames_passed_through,
                               stats.consecutive_errors, stats.avg_processing_time_us);
                  }
               }
#endif

               if (vad_speech_prob < 0.0f) {
                  OLOG_ERROR("SILENCE: VAD processing failed - assuming silence");
                  speech_detected = 0;  // Assume silence on error
                  tts_vad_debounce = 0;
               } else {
                  // Check if TTS is currently playing or paused (mutex-protected read)
                  pthread_mutex_lock(&tts_mutex);
                  int tts_playing_now = (tts_playback_state == TTS_PLAYBACK_PLAY ||
                                         tts_playback_state == TTS_PLAYBACK_PAUSE);
                  pthread_mutex_unlock(&tts_mutex);

                  // Track TTS start transition for startup cooldown
                  struct timespec now;
                  clock_gettime(CLOCK_MONOTONIC, &now);

                  if (tts_playing_now && !tts_was_playing) {
                     // TTS just started - record start time for startup cooldown
                     tts_started_at = now;
                  }
                  tts_was_playing = tts_playing_now;

                  // Update last active timestamp if TTS is playing (monotonic clock)
                  if (tts_playing_now) {
                     tts_last_active = now;
                  }

                  // Calculate time since TTS was last active (for post-TTS cooldown)
                  long elapsed_ms = (now.tv_sec - tts_last_active.tv_sec) * 1000 +
                                    (now.tv_nsec - tts_last_active.tv_nsec) / 1000000;

                  // Calculate time since TTS started (for startup cooldown)
                  long startup_elapsed_ms = (now.tv_sec - tts_started_at.tv_sec) * 1000 +
                                            (now.tv_nsec - tts_started_at.tv_nsec) / 1000000;

                  // TTS-aware VAD: use higher threshold if TTS playing OR within cooldown
                  int tts_is_active = tts_playing_now ||
                                      (elapsed_ms < g_config.audio.bargein.cooldown_ms);
                  float threshold = tts_is_active ? g_config.vad.speech_threshold_tts
                                                  : g_config.vad.speech_threshold;

#ifdef ENABLE_AEC
                  // AEC echo metrics for barge-in diagnostics. ERLE is unreliable at 48kHz
                  // (reads 0.2-2.8 dB regardless of actual performance). echo_likelihood may
                  // be viable for future VAD gating — log both to evaluate signal quality.
                  float erle_db = 0.0f;
                  float echo_likelihood = 0.0f;
                  if (tts_is_active) {
                     aec_stats_t aec_metrics;
                     if (aec_get_stats(&aec_metrics) == 0 && aec_metrics.metrics_valid) {
                        erle_db = aec_metrics.erle_db;
                        echo_likelihood = aec_metrics.residual_echo_likelihood;
                     }
                  }
#endif

                  if (vad_speech_prob >= threshold) {
                     // If barge-in is disabled (boot phase or CLI option), ignore all speech
                     if (g_bargein_disabled) {
                        tts_vad_debounce = 0;
                     } else if (tts_playing_now &&
                                startup_elapsed_ms < g_config.audio.bargein.startup_cooldown_ms) {
                        // During TTS startup cooldown: AEC needs time to converge, block barge-in
                        tts_vad_debounce = 0;  // Reset debounce during startup
                     } else if (tts_is_active) {
                        // During TTS (or cooldown): require consecutive detections (debounce)
                        tts_vad_debounce++;
#ifdef ENABLE_AEC
                        OLOG_INFO(
                            "TTS_VAD: prob=%.3f debounce=%d/%d ERLE=%.1fdB echo_likelihood=%.2f"
                            " tts_playing=%d",
                            vad_speech_prob, tts_vad_debounce, VAD_TTS_DEBOUNCE_COUNT, erle_db,
                            echo_likelihood, tts_playing_now);
#else
                        OLOG_INFO("TTS_VAD: prob=%.3f debounce=%d/%d tts_playing=%d",
                                  vad_speech_prob, tts_vad_debounce, VAD_TTS_DEBOUNCE_COUNT,
                                  tts_playing_now);
#endif
                        if (tts_vad_debounce >= VAD_TTS_DEBOUNCE_COUNT) {
                           speech_detected = 1;
#ifdef ENABLE_AEC
                           OLOG_INFO("SILENCE: TTS barge-in confirmed (debounce=%d, VAD=%.3f, "
                                     "ERLE=%.1fdB, echo_likelihood=%.2f, startup=%ldms)",
                                     tts_vad_debounce, vad_speech_prob, erle_db, echo_likelihood,
                                     startup_elapsed_ms);
#else
                           OLOG_INFO("SILENCE: TTS barge-in confirmed (debounce=%d, VAD=%.3f, "
                                     "startup=%ldms)",
                                     tts_vad_debounce, vad_speech_prob, startup_elapsed_ms);
#endif
                           metrics_record_bargein();
                        }
                     } else {
                        // No TTS: immediate detection
                        speech_detected = 1;
                     }
                  } else {
                     // Below threshold - reset debounce counter
                     if (tts_is_active && tts_vad_debounce > 0) {
                        OLOG_INFO("TTS_VAD: prob=%.3f RESET (was %d)", vad_speech_prob,
                                  tts_vad_debounce);
                     }
                     tts_vad_debounce = 0;
                  }
               }
            } else {
               // VAD not available - log error
               if (vad_debug_counter++ % 50 == 0) {
                  OLOG_ERROR("SILENCE: VAD unavailable - vad_ctx=%p, buff_size=%u, need=%zu",
                             vad_ctx, buff_size, VAD_SAMPLE_SIZE * sizeof(int16_t));
               }
               speech_detected = 0;  // Assume silence if VAD unavailable
            }

            // Music ducking: lower the speaker's music while someone speaks, restore it
            // after a cooldown or as soon as the music stops (the volume itself is untouched)
            if (speech_detected && music_speaker_is_playing()) {
               clock_gettime(CLOCK_MONOTONIC, &music_last_speech);
               if (!music_ducked) {
                  music_speaker_set_ducked(true);
                  music_ducked = 1;
                  OLOG_INFO("Music ducked (speech detected)");
               }
            } else if (music_ducked) {
               struct timespec now;
               clock_gettime(CLOCK_MONOTONIC, &now);
               double elapsed = (now.tv_sec - music_last_speech.tv_sec) +
                                (now.tv_nsec - music_last_speech.tv_nsec) / 1e9;
               if (elapsed >= MUSIC_DUCK_RESTORE_DELAY || !music_speaker_is_playing()) {
                  music_speaker_set_ducked(false);
                  OLOG_INFO("Music restored (%.1fs since speech)", elapsed);
                  music_ducked = 0;
               }
            }

            if (speech_detected) {
               OLOG_INFO("SILENCE: Speech detected (VAD: %.3f), transitioning to %s (pre-roll: %zu "
                         "bytes)\n",
                         vad_speech_prob, dawn_state_name(silenceNextState), preroll_valid_bytes);
               recState = silenceNextState;

               // Reset VAD state for new interaction (critical for preventing state accumulation)
               if (vad_ctx) {
                  vad_silero_reset(vad_ctx);
               }
               silence_duration = 0.0f;
               speech_duration = 0.0f;
               recording_duration = 0.0f;

               // Feed pre-roll buffer to ASR first (audio before VAD trigger)
               // Note: Pre-roll buffer will be reset AFTER feeding to ASR (line 2011-2013)
               // Pre-roll buffer is circular, so read from correct position
               if (preroll_valid_bytes > 0) {
                  // Defensive assertions for buffer invariants
                  assert(preroll_write_pos < preroll_buffer_size);
                  assert(preroll_valid_bytes <= preroll_buffer_size);

                  if (preroll_valid_bytes < preroll_buffer_size) {
                     // Buffer not yet full, read from beginning
                     asr_result = asr_process_partial(asr_ctx, (const int16_t *)preroll_buffer,
                                                      preroll_valid_bytes / sizeof(int16_t));
                  } else {
                     // Buffer full, read from write_pos to end, then beginning to write_pos
                     size_t first_chunk_bytes = preroll_buffer_size - preroll_write_pos;
                     asr_result = asr_process_partial(
                         asr_ctx, (const int16_t *)(preroll_buffer + preroll_write_pos),
                         first_chunk_bytes / sizeof(int16_t));
                     if (asr_result != NULL) {
                        asr_result_free(asr_result);
                        asr_result = NULL;
                     }
                     asr_result = asr_process_partial(asr_ctx, (const int16_t *)preroll_buffer,
                                                      preroll_write_pos / sizeof(int16_t));
                  }
                  if (asr_result != NULL) {
                     asr_result_free(asr_result);
                     asr_result = NULL;
                  }
               }

               // Then feed current chunk
               asr_result = asr_process_partial(asr_ctx, (const int16_t *)max_buff,
                                                buff_size / sizeof(int16_t));
               if (asr_result == NULL) {
                  OLOG_ERROR("asr_process_partial() returned NULL!\n");
               } else {
                  asr_result_free(asr_result);
                  asr_result = NULL;
               }

               // Reset pre-roll buffer for next detection
               preroll_write_pos = 0;
               preroll_valid_bytes = 0;
            }
            break;
         case DAWN_STATE_WAKEWORD_LISTEN:
            pthread_mutex_lock(&tts_mutex);
            if (tts_playback_state == TTS_PLAYBACK_PLAY) {
               tts_playback_state = TTS_PLAYBACK_PAUSE;
            }
            pthread_mutex_unlock(&tts_mutex);

            /* Check for text input from any source (TUI, MQTT device relay, future REST).
             * Gated on !llm_processing so a queued item is never popped into a turn while
             * the worker is running — it waits until the pipeline is free, so a
             * turn never starts while another is running. */
            if (take_voice_command(&command_text, &recState, &silenceNextState) ||
                (!local_llm_busy() &&
                 check_and_process_input_queue(&command_text, &recState, &silenceNextState))) {
               break;
            }

            capture_buffer(&myAudioControls, max_buff, max_buff_size, &buff_size);

            // VAD-based speech end detection
            int is_silence = 0;
            static int ww_vad_debug_counter = 0;
            if (vad_ctx && buff_size >= VAD_SAMPLE_SIZE * sizeof(int16_t)) {
               // Process through VAD
               vad_speech_prob = vad_silero_process(vad_ctx, (const int16_t *)max_buff,
                                                    VAD_SAMPLE_SIZE);

               if (ww_vad_debug_counter++ % 50 == 0) {
                  OLOG_INFO("WAKEWORD_LISTEN: VAD=%.3f", vad_speech_prob);
               }

               if (vad_speech_prob < 0.0f) {
                  OLOG_ERROR("WAKEWORD_LISTEN: VAD processing failed - assuming silence");
                  is_silence = 1;  // Assume silence on error
               } else {
                  is_silence = (vad_speech_prob < g_config.vad.silence_threshold);

                  // ENGINE-AWARE AUDIO ROUTING (chunk for Whisper, stream for Vosk)
                  if (!is_silence) {
                     if (asr_engine == ASR_ENGINE_WHISPER && chunk_mgr) {
                        // Whisper: Feed to chunking manager
                        int result = chunking_manager_add_audio(chunk_mgr,
                                                                (const int16_t *)max_buff,
                                                                buff_size / sizeof(int16_t));
                        if (result != 0) {
                           OLOG_ERROR("WAKEWORD_LISTEN: chunking_manager_add_audio() failed");
                        }
                     } else if (asr_engine == ASR_ENGINE_VOSK) {
                        // Vosk: Direct streaming path
                        asr_result = asr_process_partial(asr_ctx, (const int16_t *)max_buff,
                                                         buff_size / sizeof(int16_t));
                        if (asr_result == NULL) {
                           OLOG_ERROR("asr_process_partial() returned NULL!\n");
                        } else {
                           // Record what ASR is hearing for TUI display
                           if (asr_result->text && strlen(asr_result->text) > 0) {
                              metrics_set_last_asr_text(asr_result->text, 0);
                           }
                           asr_result_free(asr_result);
                           asr_result = NULL;
                        }
                     }
                  }
               }
            } else {
               // VAD not available - log error
               if (ww_vad_debug_counter++ % 50 == 0) {
                  OLOG_ERROR(
                      "WAKEWORD_LISTEN: VAD unavailable - vad_ctx=%p, buff_size=%u, need=%zu",
                      vad_ctx, buff_size, VAD_SAMPLE_SIZE * sizeof(int16_t));
               }
               is_silence = 1;  // Assume silence if VAD unavailable
            }

            // Adaptive-dwell endpointer, fed one frame per tick in lockstep with the
            // durations below. Shadow-only here (adaptive=false), so ww_ev's COMMIT fires on the
            // exact frame the legacy `silence_duration >= end_of_speech_duration` check would;
            // TENTATIVE/CANCEL are shadow-only signals (they change no timing) that record
            // the tentative->resume pause distribution. Config re-synced each tick so live
            // [vad] setting changes apply exactly as before. t_hush = the chunker's pause
            // (a natural tentative point); 0 disables tentative if chunking pause is 0.
            endpointer_configure(&s_ww_endpointer, g_config.vad.chunking.pause_duration,
                                 g_config.vad.end_of_speech_duration,
                                 g_config.vad.max_recording_duration, false);
            endpoint_event_t ww_ev = endpointer_feed(&s_ww_endpointer, !is_silence,
                                                     DEFAULT_CAPTURE_SECONDS);

            // Track silence and speech duration for speech end detection and chunking
            if (is_silence) {
               silence_duration += DEFAULT_CAPTURE_SECONDS;
            } else {
               speech_duration += DEFAULT_CAPTURE_SECONDS;
               silence_duration = 0.0f;  // Reset on speech
            }

            // Pause detection for chunking (Whisper only, similar to DAWN_STATE_COMMAND_RECORDING)
            if (asr_engine == ASR_ENGINE_WHISPER && chunk_mgr) {
               int should_finalize_chunk = 0;

               // Detect natural pauses (silence after sufficient speech)
               if (is_silence && speech_duration >= g_config.vad.chunking.min_duration &&
                   silence_duration >= g_config.vad.chunking.pause_duration) {
                  OLOG_INFO("WAKEWORD_LISTEN: Pause detected (%.1fs) after %.1fs speech - "
                            "finalizing chunk",
                            silence_duration, speech_duration);
                  should_finalize_chunk = 1;
               }

               // Force chunk on max duration
               if (speech_duration >= g_config.vad.chunking.max_duration) {
                  OLOG_INFO("WAKEWORD_LISTEN: Max chunk duration reached (%.1fs) - forcing chunk",
                            speech_duration);
                  should_finalize_chunk = 1;
               }

               // Finalize chunk if triggered
               if (should_finalize_chunk && !chunking_manager_is_finalizing(chunk_mgr)) {
                  char *chunk_text = NULL;
                  int result = chunking_manager_finalize_chunk(chunk_mgr, &chunk_text);

                  if (result == 0) {
                     if (chunk_text) {
                        OLOG_INFO("WAKEWORD_LISTEN: Chunk %zu finalized: \"%s\"",
                                  chunking_manager_get_num_chunks(chunk_mgr) - 1, chunk_text);
                        // Update TUI with what was heard
                        metrics_set_last_asr_text(chunk_text, 0);
                        free(chunk_text);
                     }
                     // Reset speech duration after successful chunk
                     speech_duration = 0.0f;
                  } else {
                     OLOG_ERROR("WAKEWORD_LISTEN: Chunk finalization failed");
                  }
               }
            }

            // Track total recording duration (prevents buffer overflow from background
            // conversation)
            recording_duration += DEFAULT_CAPTURE_SECONDS;

            // Flag to trigger wake word processing after finalization
            int should_check_wake_word = 0;

            // Check for maximum recording duration (safety limit for buffer).
            // Routed through the endpointer (adaptive=false => identical to the
            // legacy `recording_duration >= max_recording_duration`, which wins
            // over end-of-speech).
            if (ww_ev == ENDPOINT_COMMIT && endpointer_commit_forced(&s_ww_endpointer)) {
               OLOG_WARNING("WAKEWORD_LISTEN: Max recording duration reached (%.1fs), forcing "
                            "finalization to prevent buffer overflow.\n",
                            recording_duration);
               recording_duration = 0.0f;
               silence_duration = 0.0f;
               speech_duration = 0.0f;
               endpointer_reset(&s_ww_endpointer);
               // Reset pre-roll buffer
               preroll_write_pos = 0;
               preroll_valid_bytes = 0;

               // ENGINE-AWARE FINALIZATION
               if (asr_engine == ASR_ENGINE_WHISPER && chunk_mgr) {
                  // Whisper: Finalize any pending audio then get concatenated text
                  if (chunking_manager_get_buffer_usage(chunk_mgr) > 0) {
                     char *pending_chunk = NULL;
                     OLOG_INFO("WAKEWORD_LISTEN: Finalizing pending audio at max duration");
                     int result = chunking_manager_finalize_chunk(chunk_mgr, &pending_chunk);
                     if (result == 0 && pending_chunk) {
                        OLOG_INFO("WAKEWORD_LISTEN: Pending chunk finalized: \"%s\"",
                                  pending_chunk);
                        free(pending_chunk);
                     }
                  }

                  size_t num_chunks = chunking_manager_get_num_chunks(chunk_mgr);
                  input_text = chunking_manager_get_full_text(chunk_mgr);
                  if (input_text) {
                     OLOG_WARNING("Input (from %zu chunks): %s\n", num_chunks, input_text);
                  } else {
                     OLOG_WARNING("Input: (no chunks at max duration timeout)\n");
                  }
                  should_check_wake_word =
                      1;  // Set flag even with NULL input to trigger state transition
               } else {
                  // Vosk: Direct finalization
                  asr_result = asr_finalize(asr_ctx);
                  if (asr_result && asr_result->text) {
                     input_text = strdup(asr_result->text);
                     OLOG_WARNING("Input: %s\n", input_text);
                  } else {
                     OLOG_WARNING(
                         "Input: (Vosk finalize returned NULL or empty at max duration)\n");
                  }
                  if (asr_result) {
                     asr_result_free(asr_result);
                     asr_result = NULL;
                  }
                  should_check_wake_word =
                      1;  // Set flag even with NULL input to trigger state transition
               }
            }
            // Check if speech has ended (silence threshold). Routed through the
            // endpointer (adaptive=false => identical to the legacy
            // `silence_duration >= end_of_speech_duration`).
            else if (ww_ev == ENDPOINT_COMMIT) {
               // Adaptive-dwell shadow instrumentation: the pause distribution a
               // future adaptive endpoint would have to respect. voiced = total
               // speech this utterance; max_pause = longest mid-utterance gap that
               // still resumed (never cut off).
               OLOG_INFO("EOS shadow: voiced=%.2fs tentatives=%d resumes=%d max_pause=%.2fs",
                         (double)s_ww_endpointer.speech_s, s_ww_endpointer.tentative_count,
                         s_ww_endpointer.resume_count, (double)s_ww_endpointer.max_pause_s);
               silence_duration = 0.0f;
               speech_duration = 0.0f;
               recording_duration = 0.0f;
               endpointer_reset(&s_ww_endpointer);
               // Reset pre-roll buffer
               preroll_write_pos = 0;
               preroll_valid_bytes = 0;
               OLOG_WARNING(
                   "WAKEWORD_LISTEN: Speech ended (%.1fs silence), checking for wake word.\n",
                   g_config.vad.end_of_speech_duration);

               // ENGINE-AWARE FINALIZATION
               if (asr_engine == ASR_ENGINE_WHISPER && chunk_mgr) {
                  // Whisper: Finalize any pending audio then get concatenated text
                  // This ensures short utterances (< VAD_MIN_CHUNK_DURATION) are transcribed
                  if (chunking_manager_get_buffer_usage(chunk_mgr) > 0) {
                     char *pending_chunk = NULL;
                     OLOG_INFO(
                         "WAKEWORD_LISTEN: Finalizing pending audio buffer before get_full_text");
                     int result = chunking_manager_finalize_chunk(chunk_mgr, &pending_chunk);
                     if (result == 0 && pending_chunk) {
                        OLOG_INFO("WAKEWORD_LISTEN: Pending chunk finalized: \"%s\"",
                                  pending_chunk);
                        free(pending_chunk);
                     }
                  }

                  size_t num_chunks = chunking_manager_get_num_chunks(chunk_mgr);
                  input_text = chunking_manager_get_full_text(chunk_mgr);
                  if (input_text) {
                     OLOG_WARNING("Input (from %zu chunks): %s\n", num_chunks, input_text);
                  } else {
                     OLOG_WARNING("Input: (no chunks finalized)\n");
                  }
                  should_check_wake_word =
                      1;  // Set flag even with NULL input to trigger state transition
               } else {
                  // Vosk: Direct finalization
                  asr_result = asr_finalize(asr_ctx);
                  if (asr_result == NULL) {
                     OLOG_ERROR("asr_finalize() returned NULL!\n");
                  } else {
                     OLOG_WARNING("Input: %s\n", asr_result->text ? asr_result->text : "");
                     if (asr_result->text) {
                        input_text = strdup(asr_result->text);
                        metrics_set_last_user_command(asr_result->text);
                     } else {
                        input_text = NULL;
                     }
                     asr_result_free(asr_result);
                     asr_result = NULL;
                  }
                  should_check_wake_word =
                      1;  // Set flag even with NULL input to trigger state transition
               }
            }

            // WAKE WORD PROCESSING (shared by max duration and speech end paths)
            if (should_check_wake_word) {
               if (input_text) {
                  // Normalize for wake word matching (removes all punctuation)
                  char *normalized_text = normalize_wake_word_text(input_text);

                  for (i = 0; i < numGoodbyeWords; i++) {
                     if (normalized_text && strcmp(normalized_text, goodbyeWords[i]) == 0) {
                        pthread_mutex_lock(&tts_mutex);
                        if (tts_playback_state == TTS_PLAYBACK_PAUSE) {
                           tts_playback_state = TTS_PLAYBACK_DISCARD;
                           pthread_cond_signal(&tts_cond);
                        }
                        pthread_mutex_unlock(&tts_mutex);

                        text_to_speech("Goodbye.");

                        quit = 1;
                     }
                  }

                  /* A bare cancel phrase said over her speech (no wake word
                   * needed): stop and confirm. */
                  pthread_mutex_lock(&tts_mutex);
                  const bool speaking = tts_playback_state == TTS_PLAYBACK_PAUSE;
                  pthread_mutex_unlock(&tts_mutex);
                  if (speaking && wake_word_is_cancel(input_text)) {
                     OLOG_WARNING("Cancel word detected.\n");
                     s_cancel_target = CANCEL_TARGET_REPLY; /* said over her speech */
                     acknowledge_cancel();
                     silenceNextState = DAWN_STATE_WAKEWORD_LISTEN;
                     recState = DAWN_STATE_SILENCE;
                     // Reset all subsystems for new utterance
                     reset_for_new_utterance(vad_ctx, asr_ctx, chunk_mgr, &silence_duration,
                                             &speech_duration, &recording_duration,
                                             &preroll_write_pos, &preroll_valid_bytes);
                  }

                  // Search for wake word in normalized text
                  for (i = 0; i < numWakeWords; i++) {
                     char *found_ptr = normalized_text ? strstr(normalized_text, wakeWords[i])
                                                       : NULL;
                     if (found_ptr != NULL) {
                        OLOG_WARNING("Wake word detected.\n");

                        // Check if LLM is currently processing - if so, interrupt it
                        if (llm_processing) {
                           OLOG_INFO(
                               "Wake word detected during LLM processing - requesting interrupt");
                           llm_request_interrupt();
                        }

                        // Calculate offset in normalized text
                        size_t offset = found_ptr - normalized_text;
                        size_t wakeWordLength = strlen(wakeWords[i]);

                        // Find corresponding position in original text
                        // (accounting for removed punctuation)
                        size_t orig_offset = 0;
                        size_t norm_offset = 0;
                        while (norm_offset < offset && input_text[orig_offset] != '\0') {
                           char c = input_text[orig_offset];
                           if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                               (c >= '0' && c <= '9') || c == ' ') {
                              norm_offset++;
                           }
                           orig_offset++;
                        }

                        // Advance past wake word in original text
                        while (norm_offset < offset + wakeWordLength &&
                               input_text[orig_offset] != '\0') {
                           char c = input_text[orig_offset];
                           if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                               (c >= '0' && c <= '9') || c == ' ') {
                              norm_offset++;
                           }
                           orig_offset++;
                        }

                        next_char_ptr = input_text + orig_offset;
                        break;
                     }
                  }

                  if (i < numWakeWords) {
                     pthread_mutex_lock(&tts_mutex);
                     /* Whether this wake word cut a reply off, for a cancel phrase */
                     s_cancel_target = tts_playback_state == TTS_PLAYBACK_PAUSE ||
                                               tts_is_speaking() || local_llm_busy() ||
                                               s_pending_voice_command
                                           ? CANCEL_TARGET_REPLY
                                           : CANCEL_TARGET_AUTO;
                     if (tts_playback_state == TTS_PLAYBACK_PAUSE) {
                        tts_playback_state = TTS_PLAYBACK_DISCARD;
                        pthread_cond_signal(&tts_cond);
                     }
                     pthread_mutex_unlock(&tts_mutex);
                  }

                  if (i < numWakeWords) {
                     // Skip whitespace and punctuation to see if there's actual command text
                     const char *check_ptr = next_char_ptr;
                     OLOG_INFO("Wake word found. next_char_ptr='%s'",
                               next_char_ptr ? next_char_ptr : "(null)");
                     while (*check_ptr != '\0' &&
                            (*check_ptr == ' ' || *check_ptr == '.' || *check_ptr == ',' ||
                             *check_ptr == '!' || *check_ptr == '?')) {
                        check_ptr++;
                     }
                     OLOG_INFO("After skip, check_ptr='%s' (len=%zu)", check_ptr,
                               strlen(check_ptr));

                     /* The only "it heard me" signal: a bare wake word goes on to
                      * SILENCE, and one with a command straight to PROCESS_COMMAND. */
                     struct json_object *wake = json_object_new_object();
                     if (wake) {
                        json_object_object_add(wake, "with_command",
                                               json_object_new_boolean(*check_ptr != '\0'));
                     }
                     dawn_events_publish("wake_word", wake);

                     if (*check_ptr == '\0') {
                        // No command after wake word - transition to DAWN_STATE_COMMAND_RECORDING
                        OLOG_WARNING("Wake word detected with no command, transitioning to "
                                     "COMMAND_RECORDING.\n");
                        /* The wake word alone stopped any reply of hers: what comes
                         * next is a new request ("pause" then means the music, even
                         * while an interrupted tool call is still finishing) */
                        s_cancel_target = CANCEL_TARGET_MUSIC;
                        text_to_speech("Hello.");

                        commandTimeout = 0;
                        silenceNextState = DAWN_STATE_COMMAND_RECORDING;
                        recState = DAWN_STATE_SILENCE;

                        // Reset all subsystems for new utterance
                        reset_for_new_utterance(vad_ctx, asr_ctx, chunk_mgr, &silence_duration,
                                                &speech_duration, &recording_duration,
                                                &preroll_write_pos, &preroll_valid_bytes);
                     } else {
                        // Skip leading whitespace and punctuation to get actual command text
                        const char *cmd_start = next_char_ptr;
                        while (*cmd_start != '\0' &&
                               (*cmd_start == ' ' || *cmd_start == '.' || *cmd_start == ',' ||
                                *cmd_start == '!' || *cmd_start == '?')) {
                           cmd_start++;
                        }
                        command_text = strdup(cmd_start);
                        free(input_text);
                        input_text = NULL;

                        /* Capitalize first letter of the extracted command */
                        if (command_text && command_text[0] >= 'a' && command_text[0] <= 'z') {
                           command_text[0] -= 32;
                        }

                        // Log the user command for TUI activity feed
                        if (command_text) {
                           metrics_set_last_user_command(command_text);
                        }

                        recState = DAWN_STATE_PROCESS_COMMAND;

                        // Reset all subsystems for new utterance
                        reset_for_new_utterance(vad_ctx, asr_ctx, chunk_mgr, &silence_duration,
                                                &speech_duration, &recording_duration,
                                                &preroll_write_pos, &preroll_valid_bytes);
                     }
                  } else {
                     pthread_mutex_lock(&tts_mutex);
                     if (tts_playback_state == TTS_PLAYBACK_PAUSE) {
                        tts_playback_state = TTS_PLAYBACK_PLAY;
                        pthread_cond_signal(&tts_cond);
                     }
                     pthread_mutex_unlock(&tts_mutex);

                     silenceNextState = DAWN_STATE_WAKEWORD_LISTEN;
                     recState = DAWN_STATE_SILENCE;

                     // Reset all subsystems for new utterance (no wake word detected)
                     reset_for_new_utterance(vad_ctx, asr_ctx, chunk_mgr, &silence_duration,
                                             &speech_duration, &recording_duration,
                                             &preroll_write_pos, &preroll_valid_bytes);
                  }

                  // Cleanup normalized text
                  if (normalized_text) {
                     free(normalized_text);
                  }

                  // Cleanup input text
                  if (input_text) {
                     free(input_text);
                     input_text = NULL;
                  }
               } else {
                  // No content to process, transition back to DAWN_STATE_SILENCE to avoid infinite
                  // loop
                  OLOG_INFO(
                      "WAKEWORD_LISTEN: No content to process, returning to DAWN_STATE_SILENCE.\n");
                  silenceNextState = DAWN_STATE_WAKEWORD_LISTEN;
                  recState = DAWN_STATE_SILENCE;
                  // Reset all subsystems for new utterance
                  reset_for_new_utterance(vad_ctx, asr_ctx, chunk_mgr, &silence_duration,
                                          &speech_duration, &recording_duration, &preroll_write_pos,
                                          &preroll_valid_bytes);
               }
            }
            buff_size = 0;
            break;
         case DAWN_STATE_COMMAND_RECORDING:
            pthread_mutex_lock(&tts_mutex);
            if (tts_playback_state == TTS_PLAYBACK_PAUSE) {
               tts_playback_state = TTS_PLAYBACK_DISCARD;
               pthread_cond_signal(&tts_cond);
            }
            pthread_mutex_unlock(&tts_mutex);

            capture_buffer(&myAudioControls, max_buff, max_buff_size, &buff_size);

            // Use VAD for speech end detection in command recording
            int cmd_speech_detected = 0;
            static int cmd_vad_debug_counter = 0;
            if (vad_ctx && buff_size >= VAD_SAMPLE_SIZE * sizeof(int16_t)) {
               vad_speech_prob = vad_silero_process(vad_ctx, (const int16_t *)max_buff,
                                                    VAD_SAMPLE_SIZE);

               if (cmd_vad_debug_counter++ % 50 == 0) {
                  OLOG_INFO("COMMAND_RECORDING: VAD=%.3f", vad_speech_prob);
               }

               if (vad_speech_prob < 0.0f) {
                  OLOG_ERROR("COMMAND_RECORDING: VAD processing failed - assuming silence");
                  cmd_speech_detected = 0;
               } else {
                  cmd_speech_detected = (vad_speech_prob >= g_config.vad.speech_threshold);
               }
            } else {
               if (cmd_vad_debug_counter++ % 50 == 0) {
                  OLOG_ERROR(
                      "COMMAND_RECORDING: VAD unavailable - vad_ctx=%p, buff_size=%u, need=%zu",
                      vad_ctx, buff_size, VAD_SAMPLE_SIZE * sizeof(int16_t));
               }
               cmd_speech_detected = 0;
            }

            // ENGINE-AWARE AUDIO ROUTING (Architecture Review Issues #1, #2, #3)
            if (asr_engine == ASR_ENGINE_WHISPER && chunk_mgr) {
               // Whisper mode: Feed audio to chunking manager (which mediates ASR)
               int result = chunking_manager_add_audio(chunk_mgr, (const int16_t *)max_buff,
                                                       buff_size / sizeof(int16_t));
               if (result != 0) {
                  OLOG_ERROR("COMMAND_RECORDING: chunking_manager_add_audio() failed");
               }
               // NO direct ASR calls in Whisper mode - chunking_manager owns ASR interactions
            } else if (asr_engine == ASR_ENGINE_VOSK) {
               // Vosk mode: Direct ASR path for streaming partials (unchanged)
               if (cmd_speech_detected) {
                  // Reduced logging to avoid noise with 100ms polling
                  /* For an additional layer of "silence," check if ASR output is changing */
                  asr_result = asr_process_partial(asr_ctx, (const int16_t *)max_buff,
                                                   buff_size / sizeof(int16_t));
                  if (asr_result == NULL) {
                     OLOG_ERROR("asr_process_partial() returned NULL!\n");
                  } else {
                     size_t current_length = asr_result->text ? strlen(asr_result->text) : 0;
                     // Record what ASR is hearing for TUI display
                     if (current_length > 0) {
                        metrics_set_last_asr_text(asr_result->text, 0);
                     }
                     if (current_length == prev_text_length) {
                        text_nochange = 1;
                     }
                     prev_text_length = current_length;
                     asr_result_free(asr_result);
                     asr_result = NULL;
                  }
               }
            }

            // Track speech and silence duration for pause detection
            if (cmd_speech_detected) {
               speech_duration += DEFAULT_CAPTURE_SECONDS;
               silence_duration = 0.0f;  // Reset silence when speech detected
            } else {
               silence_duration += DEFAULT_CAPTURE_SECONDS;  // Track silence duration
            }

            // Pause detection for chunking (Whisper only - Week 3 implementation)
            if (asr_engine == ASR_ENGINE_WHISPER && chunk_mgr) {
               int should_finalize_chunk = 0;

               // Detect natural pauses for chunking (silence after sufficient speech)
               if (!cmd_speech_detected && speech_duration >= g_config.vad.chunking.min_duration &&
                   silence_duration >= g_config.vad.chunking.pause_duration) {
                  OLOG_INFO("COMMAND_RECORDING: Pause detected (%.1fs) after %.1fs speech - "
                            "finalizing chunk",
                            silence_duration, speech_duration);
                  should_finalize_chunk = 1;
               }

               // Force chunk on max duration (even if speech continues)
               if (speech_duration >= g_config.vad.chunking.max_duration) {
                  OLOG_INFO("COMMAND_RECORDING: Max chunk duration reached (%.1fs) - forcing chunk",
                            speech_duration);
                  should_finalize_chunk = 1;
               }

               // Finalize chunk if triggered (with re-entrance check)
               if (should_finalize_chunk && !chunking_manager_is_finalizing(chunk_mgr)) {
                  char *chunk_text = NULL;
                  int result = chunking_manager_finalize_chunk(chunk_mgr, &chunk_text);

                  if (result == 0) {
                     if (chunk_text) {
                        OLOG_INFO("COMMAND_RECORDING: Chunk %zu finalized: \"%s\"",
                                  chunking_manager_get_num_chunks(chunk_mgr) - 1, chunk_text);
                        // Update TUI with what was heard
                        metrics_set_last_asr_text(chunk_text, 0);
                        free(chunk_text);
                     }
                     // Reset speech duration after successful chunk finalization
                     speech_duration = 0.0f;
                  } else {
                     OLOG_ERROR("COMMAND_RECORDING: Chunk finalization failed");
                  }
               }
            }

            // Only use text_nochange for Vosk (which has meaningful partials).
            // Whisper always returns empty partials, so rely solely on VAD for silence detection.
            if (!cmd_speech_detected || (text_nochange && asr_engine == ASR_ENGINE_VOSK)) {
               commandTimeout++;
               text_nochange = 0;
            } else {
               commandTimeout = 0;
               text_nochange = 0;
            }

            if (commandTimeout >= DEFAULT_COMMAND_TIMEOUT) {
               commandTimeout = 0;
               OLOG_WARNING("COMMAND_RECORDING: Command processing.\n");

               // ENGINE-AWARE FINALIZATION (Architecture Review Issue #3)
               if (asr_engine == ASR_ENGINE_WHISPER && chunk_mgr) {
                  // Whisper mode: Finalize any pending audio then get concatenated text
                  // This ensures short commands (< VAD_MIN_CHUNK_DURATION) are transcribed
                  if (chunking_manager_get_buffer_usage(chunk_mgr) > 0) {
                     char *pending_chunk = NULL;
                     OLOG_INFO("COMMAND_RECORDING: Finalizing pending audio buffer");
                     int result = chunking_manager_finalize_chunk(chunk_mgr, &pending_chunk);
                     if (result == 0 && pending_chunk) {
                        OLOG_INFO("COMMAND_RECORDING: Pending chunk finalized: \"%s\"",
                                  pending_chunk);
                        free(pending_chunk);
                     }
                  }

                  size_t num_chunks = chunking_manager_get_num_chunks(chunk_mgr);
                  command_text = chunking_manager_get_full_text(chunk_mgr);

                  if (command_text) {
                     OLOG_WARNING("Input (from %zu chunks): %s\n", num_chunks, command_text);
                     metrics_set_last_user_command(command_text);
                  } else {
                     OLOG_WARNING("Input: (no chunks finalized)\n");
                  }

                  // chunking_manager_get_full_text() internally calls reset(), so we're ready
                  // for next utterance. ASR context is still owned by chunking_manager.
                  recState = DAWN_STATE_PROCESS_COMMAND;
               } else {
                  // Vosk mode: Direct ASR finalization (unchanged)
                  asr_result = asr_finalize(asr_ctx);
                  if (asr_result == NULL) {
                     OLOG_ERROR("asr_finalize() returned NULL!\n");
                  } else {
                     OLOG_WARNING("Input: %s\n", asr_result->text ? asr_result->text : "");

                     if (asr_result->text) {
                        command_text = strdup(asr_result->text);
                        metrics_set_last_user_command(asr_result->text);
                     } else {
                        command_text = NULL;
                     }
                     asr_result_free(asr_result);
                     asr_result = NULL;

                     recState = DAWN_STATE_PROCESS_COMMAND;

                     // Reset ASR and chunking manager (durations will be reset when returning to
                     // DAWN_STATE_WAKEWORD_LISTEN)
                     if (chunk_mgr) {
                        chunking_manager_reset(chunk_mgr);
                     }
                     asr_reset(asr_ctx);
                  }
               }
            }
            buff_size = 0;
            break;
         case DAWN_STATE_PROCESS_COMMAND:
            s_command_unattended = s_next_command_unattended;
            s_next_command_unattended = false;
            // Skip processing if command is empty, whitespace, or a silence marker
            if (asr_transcript_is_blank(command_text)) {
               OLOG_INFO("Ignoring empty or invalid command\n");
               s_voice_command_from_hold = false;
               if (command_text) {
                  free(command_text);
                  command_text = NULL;
               }
               silenceNextState = DAWN_STATE_WAKEWORD_LISTEN;
               recState = DAWN_STATE_SILENCE;
               // Reset all subsystems for new utterance
               reset_for_new_utterance(vad_ctx, asr_ctx, chunk_mgr, &silence_duration,
                                       &speech_duration, &recording_duration, &preroll_write_pos,
                                       &preroll_valid_bytes);
               break;
            }

            /* "Okay Friday, stop": the wake word already interrupted the reply;
             * confirm instead of sending the phrase to the model. */
            if (wake_word_is_cancel(command_text)) {
               s_voice_command_from_hold = false;
               acknowledge_cancel();
               free(command_text);
               command_text = NULL;
               silenceNextState = DAWN_STATE_WAKEWORD_LISTEN;
               recState = DAWN_STATE_SILENCE;
               reset_for_new_utterance(vad_ctx, asr_ctx, chunk_mgr, &silence_duration,
                                       &speech_duration, &recording_duration, &preroll_write_pos,
                                       &preroll_valid_bytes);
               break;
            }

            /* Cross-device dedup: if a nearby satellite (or another session)
             * already produced a command event within the window, this local
             * mic heard the same spoken command — drop it and return to
             * listening so the user gets exactly one response.  Covers all
             * processing modes since it runs before the mode branch below. */
            const bool from_hold = s_voice_command_from_hold;
            s_voice_command_from_hold = false;
            if (!from_hold && utterance_dedup_check(local_session->session_id)) {
               OLOG_INFO("Dedup suppressed duplicate local utterance: \"%s\"", command_text);
               free(command_text);
               command_text = NULL;
               silenceNextState = DAWN_STATE_WAKEWORD_LISTEN;
               recState = DAWN_STATE_SILENCE;
               reset_for_new_utterance(vad_ctx, asr_ctx, chunk_mgr, &silence_duration,
                                       &speech_duration, &recording_duration, &preroll_write_pos,
                                       &preroll_valid_bytes);
               break;
            }

            int direct_command_found = 0;

            /* Snapshot busy once for this utterance.  While a turn is running
             * (or its result isn't handled yet), this utterance is held until it
             * ends (see the bail below), so its user message isn't added yet;
             * both decisions use this one snapshot (the worker can clear
             * llm_processing between the two points). */
            const bool llm_busy = local_llm_busy();
            /* Answered now, this newer request supersedes one still held (the
             * interrupted reply ended while it was being spoken). */
            if (!llm_busy && s_pending_voice_command) {
               OLOG_INFO("Newer request answered now; dropping the one held for the "
                         "interrupted reply");
               free(s_pending_voice_command);
               s_pending_voice_command = NULL;
            }

            /* Match a voice shortcut first (compile-time patterns; it only reads the
             * registry), so a passphrase command never reaches the history as spoken.
             * Normalized for matching (lowercase, punctuation stripped): Whisper's
             * "Turn on the lights." -> "turn on the lights". */
            char treg_command[MAX_COMMAND_LENGTH + MAX_WORD_LENGTH];
            char treg_topic[MAX_WORD_LENGTH];
            bool treg_matched = false;
            /* A matched passphrase command (shutdown <passphrase>) stays out of the
             * history and away from the model.  In llm_only there's no shortcut to
             * carry it, so the model gets it, as it always has. */
            bool treg_secret = false;
            if (command_processing_mode != CMD_MODE_LLM_ONLY) {
               /* A tool's availability can depend on the session (its vision
                * settings), so match with the local session as the context */
               SESSION_SCOPED_COMMAND_CONTEXT(local_session);
               char normalized_text[MAX_COMMAND_LENGTH];
               normalize_for_matching(command_text, normalized_text, sizeof(normalized_text));
               treg_matched = try_tool_registry_match(normalized_text, treg_command,
                                                      sizeof(treg_command), treg_topic,
                                                      sizeof(treg_topic), &treg_secret);
            }

            // Add user message to conversation history first (needed for vision context),
            // as the first message of the turn it starts: the turn owns it from here
            // (rollback on interrupt, the history pin).  Skipped while busy (the
            // utterance is dropped at the busy bail).
            /* Whether this utterance began a turn: only then is it this
             * utterance's to end.  While busy, the open turn is the worker's. */
            const bool began_turn = command_processing_mode != CMD_MODE_DIRECT_ONLY && !llm_busy;
            if (began_turn) {
               session_turn_begin(local_session, 0, session_effective_user_id(local_session));
               s_local_turn_token = session_turn_token();
               s_local_turn_open = true;
               if (s_command_unattended) {
                  session_turn_mark_background(local_session);
               }
               /* The history goes to the model and to memory extraction */
               session_add_turn_message(local_session, "user",
                                        treg_secret ? VOICE_PASSPHRASE_PLACEHOLDER : command_text);
            }

            /* Process Commands before AI if LLM command processing is disabled */
            if (command_processing_mode != CMD_MODE_LLM_ONLY) {
               /* Set command context so callbacks use local session (auto-cleared on scope exit) */
               SESSION_SCOPED_COMMAND_CONTEXT(local_session);

               if (treg_matched) {
                  pthread_mutex_lock(&tts_mutex);
                  if (tts_playback_state == TTS_PLAYBACK_PAUSE) {
                     tts_playback_state = TTS_PLAYBACK_DISCARD;
                     pthread_cond_signal(&tts_cond);
                  }
                  pthread_mutex_unlock(&tts_mutex);

                  metrics_log_activity("TREG direct match");

                  /* Handled, or it gives way to the LLM below */
                  direct_command_found = run_direct_command(treg_command, treg_secret, began_turn);
               }

               /* Note: JSON-based pattern matching removed - tool_registry handles all patterns */
               /* Command context auto-cleared by scope guard */
               (void)0; /* Empty statement after label */
            }

            // Handle direct command found - transition back to listening state
            if (direct_command_found) {
               if (began_turn) {
                  end_local_turn(); /* no LLM turn follows */
               }

               // Free command text since we're done processing
               if (command_text) {
                  free(command_text);
                  command_text = NULL;
               }

               // Return to listening state
               silenceNextState = DAWN_STATE_WAKEWORD_LISTEN;
               recState = DAWN_STATE_SILENCE;

               // Reset all subsystems for new utterance
               reset_for_new_utterance(vad_ctx, asr_ctx, chunk_mgr, &silence_duration,
                                       &speech_duration, &recording_duration, &preroll_write_pos,
                                       &preroll_valid_bytes);
               break;  // Exit DAWN_STATE_PROCESS_COMMAND case
            }

            /* Try LLM processing if:
             * - We're in LLM-only mode, OR
             * - We're in direct-first mode but no direct command was found, OR
             * - We're in direct-only mode but no direct command was found (for ignore word
             * processing)
             */
            if (command_processing_mode == CMD_MODE_LLM_ONLY ||
                (command_processing_mode == CMD_MODE_DIRECT_FIRST && !direct_command_found) ||
                (command_processing_mode == CMD_MODE_DIRECT_ONLY && !direct_command_found)) {
               OLOG_WARNING("Processing with LLM (mode: %d, direct found: %d).\n",
                            command_processing_mode, direct_command_found);

               int ignoreCount = 0;

               // Check ignore words (only if we're in direct-only mode and no command found)
               if (command_processing_mode == CMD_MODE_DIRECT_ONLY && !direct_command_found) {
                  for (ignoreCount = 0; ignoreCount < numIgnoreWords; ignoreCount++) {
                     if (strcmp(command_text, ignoreWords[ignoreCount]) == 0) {
                        OLOG_WARNING("Ignore word detected.\n");

                        pthread_mutex_lock(&tts_mutex);
                        if (tts_playback_state == TTS_PLAYBACK_PAUSE) {
                           tts_playback_state = TTS_PLAYBACK_PLAY;
                           pthread_cond_signal(&tts_cond);
                        }
                        pthread_mutex_unlock(&tts_mutex);

                        break;
                     }
                  }
               }

               if (ignoreCount < numIgnoreWords &&
                   command_processing_mode == CMD_MODE_DIRECT_ONLY) {
                  OLOG_WARNING("Input ignored. Found in ignore list.\n");
                  free(command_text);
                  command_text = NULL;
                  silenceNextState = DAWN_STATE_WAKEWORD_LISTEN;
                  recState = DAWN_STATE_SILENCE;

                  // Reset all subsystems for new utterance (ignored empty command)
                  reset_for_new_utterance(vad_ctx, asr_ctx, chunk_mgr, &silence_duration,
                                          &speech_duration, &recording_duration, &preroll_write_pos,
                                          &preroll_valid_bytes);
               } else {
                  // Check if an LLM thread is already running (from a previous request or
                  // interrupt). Uses the llm_busy snapshot taken at the top of this turn so
                  // it agrees with the user-message append gate above — when busy the append
                  // was skipped, so there is nothing to remove here; the queued request
                  // adds its own when it runs.
                  if (llm_busy) {
                     /* The wake word interrupted the reply in progress (or it is
                      * finishing): answer this request once that turn has ended
                      * and rolled back, rather than dropping it after having
                      * cancelled the reply. */
                     hold_voice_command(command_text);
                     command_text = NULL;

                     // Return to listening state
                     silenceNextState = DAWN_STATE_WAKEWORD_LISTEN;
                     recState = DAWN_STATE_SILENCE;

                     // Reset all subsystems for new utterance
                     reset_for_new_utterance(vad_ctx, asr_ctx, chunk_mgr, &silence_duration,
                                             &speech_duration, &recording_duration,
                                             &preroll_write_pos, &preroll_valid_bytes);
                     break;  // Exit DAWN_STATE_PROCESS_COMMAND case
                  }

                  /* The turn this LLM request runs in: begun with the user message
                   * above.  Defensive: a turn must be open by now. */
                  if (!s_local_turn_open) {
                     session_turn_begin(local_session, 0, session_effective_user_id(local_session));
                     s_local_turn_token = session_turn_token();
                     s_local_turn_open = true;
                     if (s_command_unattended) {
                        session_turn_mark_background(local_session);
                     }
                  }

                  // Check for thinking trigger phrases and enable extended thinking for this
                  // request
                  if (llm_check_thinking_trigger(command_text)) {
                     OLOG_INFO(
                         "Voice trigger detected - enabling extended thinking for this request");
                     session_llm_config_t trigger_config;
                     session_get_llm_config(local_session, &trigger_config);
                     safe_strscpy(trigger_config.thinking_mode, "enabled");
                     /* This turn only (this thread holds the turn begun with
                      * the user message): later turns keep their setting. */
                     session_set_turn_llm_config(local_session, &trigger_config);
                  }

                  /* An LLM that can't run: the question comes back out and the
                   * reason is spoken (direct commands above still ran). */
                  char refusal[LLM_SELECTION_REASON_MAX];
                  if (session_turn_selection_problem(local_session, refusal, sizeof(refusal)) !=
                      0) {
                     OLOG_WARNING("Voice command refused: %s", refusal);
                     (void)session_rollback_turn(local_session);
                     end_local_turn();
                     free(command_text);
                     command_text = NULL;
                     text_to_speech(refusal);

                     silenceNextState = DAWN_STATE_WAKEWORD_LISTEN;
                     recState = DAWN_STATE_SILENCE;
                     reset_for_new_utterance(vad_ctx, asr_ctx, chunk_mgr, &silence_duration,
                                             &speech_duration, &recording_duration,
                                             &preroll_write_pos, &preroll_valid_bytes);
                     break;  // Exit DAWN_STATE_PROCESS_COMMAND case
                  }

                  /* The turn is carried by the worker thread (its token): it
                   * dispatches it (the turn's context, and a compaction when the
                   * history reaches its window, off this loop) and runs it, and
                   * it is ended here once the worker is joined.  This thread
                   * takes the token back only to end the turn. */
                  session_set_turn_token(0);

                  // Spawn LLM thread to process request (non-blocking)
                  pthread_mutex_lock(&llm_mutex);

                  // Free any previous request/response data
                  if (llm_request_text) {
                     free(llm_request_text);
                  }
                  if (llm_response_text) {
                     free(llm_response_text);
                     llm_response_text = NULL;
                  }

                  // Set up request data (transfer ownership of command_text to thread)
                  llm_request_text = command_text;
                  command_text = NULL;  // Thread will free this

                  // Mark LLM as processing and record pipeline start time
                  llm_processing = 1;
                  gettimeofday(&pipeline_start_time, NULL);

                  pthread_mutex_unlock(&llm_mutex);

                  // Spawn worker thread
                  int thread_result = pthread_create(&llm_thread, NULL, llm_worker_thread, NULL);
                  s_llm_thread_joinable = (thread_result == 0);
                  if (thread_result != 0) {
                     OLOG_ERROR("Failed to create LLM thread: %d", thread_result);
                     /* Unanswered: take the question back out, or the next
                      * turn sends two user messages in a row. */
                     session_set_turn_token(s_local_turn_token);
                     (void)session_rollback_turn(local_session);
                     end_local_turn();
                     pthread_mutex_lock(&llm_mutex);
                     llm_processing = 0;
                     if (llm_request_text) {
                        free(llm_request_text);
                        llm_request_text = NULL;
                     }
                     pthread_mutex_unlock(&llm_mutex);

                     text_to_speech("I'm sorry but I'm currently unavailable.");
                  } else {
                     OLOG_INFO("LLM thread spawned - continuing audio processing");
                  }

                  // Return to listening state - audio processing continues while LLM works
                  silenceNextState = DAWN_STATE_WAKEWORD_LISTEN;
                  recState = DAWN_STATE_SILENCE;

                  // Reset all subsystems for new utterance
                  reset_for_new_utterance(vad_ctx, asr_ctx, chunk_mgr, &silence_duration,
                                          &speech_duration, &recording_duration, &preroll_write_pos,
                                          &preroll_valid_bytes);
                  break;  // Exit DAWN_STATE_PROCESS_COMMAND case - LLM will complete asynchronously
               }
            }

            break;  // DAWN_STATE_PROCESS_COMMAND case end
         default:
            OLOG_ERROR("I really shouldn't be here.\n");
      }
   }

server_shutdown:
   OLOG_INFO("Quit.\n");

#ifdef ENABLE_WEBUI
   /* First, while the logins it checks are still readable: close the
    * connections as a restart, not a revoke */
   OLOG_INFO("Shutdown: webui_server_quiesce");
   webui_server_quiesce();
#endif
   /* No turn waits for a conversation from here on (each ends unsent), and
    * posts queued behind running turns are written while the database is up. */
   OLOG_INFO("Shutdown: conv_turn_lease_shutdown");
   conv_turn_lease_shutdown();

   // Stop heartbeat immediately — no dependencies on other subsystems
   OLOG_INFO("Shutdown: stopping heartbeat");
   component_status_publish_offline(mosq);
   component_status_shutdown();
   attention_shutdown();

   // Ensure LLM thread is stopped before cleanup
   // This prevents resource leaks if restart was requested during LLM processing
   if (s_llm_thread_joinable) {
      OLOG_INFO("Shutdown: waiting for LLM thread...");
      llm_request_interrupt();

      // Wait for thread with timeout (5 seconds max for responsive restart)
      struct timespec timeout;
      clock_gettime(CLOCK_REALTIME, &timeout);
      timeout.tv_sec += 5;

      int join_result = pthread_timedjoin_np(llm_thread, NULL, &timeout);
      if (join_result == 0) {
         OLOG_INFO("Shutdown: LLM thread completed");
      } else if (join_result == ETIMEDOUT) {
         OLOG_WARNING("Shutdown: LLM thread timed out, cancelling");
         pthread_cancel(llm_thread);
         pthread_join(llm_thread, NULL);
      } else {
         OLOG_ERROR("Shutdown: error joining LLM thread: %d", join_result);
      }
      llm_processing = 0;
      s_llm_thread_joinable = false;
   }
   end_local_turn();
   free(s_pending_voice_command); /* a request never answered */
   s_pending_voice_command = NULL;

   /* Save any non-empty voice conversation before shutdown */
   if (local_session && session_has_messages(local_session)) {
      OLOG_INFO("Shutdown: saving Session 0 voice conversation");
      int64_t conv_id = 0;
      if (session_save_voice_conversation(local_session, &conv_id) == 0 && conv_id > 0) {
         OLOG_INFO("Shutdown: saved as conversation %lld", (long long)conv_id);
      }
   }

#if defined(DAWN_ENABLE_EMAIL_TOOL) && defined(ENABLE_WEBUI)
   /* The WebUI's email work uses the auth DB and the email service, both torn
    * down below; stop it first (new requests are refused from here on). */
   OLOG_INFO("Shutdown: webui_email_exec_stop");
   webui_email_exec_stop();
#endif
   /* Tools' own threads (stop hooks) call into jobs and the database: stop them
    * before either goes. */
   if (tools_available) {
      OLOG_INFO("Shutdown: tool_registry_stop_tools");
      tool_registry_stop_tools();
   }

   /* Background jobs: cancel running jobs before auth/DB teardown (their workers
    * use sessions + conv_db).  Unregisters the resolver + requests cancellation;
    * detached workers observe it and tear down their own sessions. */
#ifdef ENABLE_WEBUI
   OLOG_INFO("Shutdown: job_manager_shutdown");
   job_manager_shutdown();
#endif

#ifdef ENABLE_AUTH
   /* Shutdown auth subsystem in reverse initialization order.  All memory
    * workers stop BEFORE admin_socket_shutdown so an in-flight admin
    * command can complete its synchronous response path, AND before
    * auth_db_shutdown since every worker reads SQLite through s_db.
    *
    * Workers grouped together (recovery / summarize-missing / reextract)
    * — all three are admin-triggered or boot-triggered and
    * compile under ENABLE_AUTH only; calling their _stop()s on a non-AUTH
    * build is dead code at best.  Recompute worker is part of the same
    * group; auth_maintenance is its own concern. */
   OLOG_INFO("Shutdown: memory_extraction_stop_queue");
   memory_extraction_stop_queue();
   OLOG_INFO("Shutdown: memory_recovery_stop");
   memory_recovery_stop();
   OLOG_INFO("Shutdown: memory_embed_recompute_stop");
   memory_embed_recompute_stop();
   OLOG_INFO("Shutdown: memory_summarize_missing_stop");
   memory_summarize_missing_stop();
   OLOG_INFO("Shutdown: memory_db_admin_stop_reextract_worker");
   memory_db_admin_stop_reextract_worker();
   OLOG_INFO("Shutdown: auth_maintenance_stop");
   auth_maintenance_stop();
   OLOG_INFO("Shutdown: admin_socket_shutdown");
   admin_socket_shutdown();
   document_originals_shutdown();
   OLOG_INFO("Shutdown: image_store_shutdown");
   image_store_shutdown();
   /* Tear down the shared blob store once, after all consumers have dropped
    * their readiness (statements themselves are owned + finalized by auth_db). */
   blob_store_shutdown();
   OLOG_INFO("Shutdown: auth_crypto_shutdown");
   auth_crypto_shutdown();
#endif
   /* Sessions destroyed and not yet finished: while the database and memory
    * subsystems are up, so their final metrics and memory extraction still
    * reach them.  Then nothing more is finished until session_manager_cleanup
    * (after the WebUI, whose connections may still hold some): a finish
    * racing the teardown below could find them half-closed. */
   if (!session_reaper_drain(SESSION_REAPER_SHUTDOWN_DRAIN_MS)) {
      OLOG_WARNING("Shutdown: %d destroyed session(s) still referenced", session_reaper_pending());
   }
   session_reaper_hold();
   OLOG_INFO("Shutdown: memory_embeddings_cleanup");
   memory_embeddings_cleanup();
   document_embed_cache_shutdown();
   OLOG_INFO("Shutdown: embedding_engine_cleanup");
   embedding_engine_cleanup();
   llm_cache_monitor_flush(); /* the last calls' usage rows */
   OLOG_INFO("Shutdown: auth_db_shutdown");
   auth_db_shutdown();

   OLOG_INFO("Shutdown: cleanup_text_to_speech");
   cleanup_text_to_speech();

   // Cleanup Silero VAD
   if (vad_ctx) {
      OLOG_INFO("Shutdown: cleaning up Silero VAD");
      vad_silero_cleanup(vad_ctx);
      vad_ctx = NULL;
   }

   OLOG_INFO("Shutdown: disconnecting MQTT");
   mosquitto_disconnect(mosq);
   mosquitto_loop_stop(mosq, false);
   mosquitto_lib_cleanup();

   // Note: WebUI conversation histories are persisted to auth.db during the session.
   // LOCAL/DAP session histories are not persisted (in-memory only).
   // File-based chat_history_*.json export has been removed.


   // NOTE: session_manager_cleanup() moved to after webui_server_shutdown()
   // WebSocket sessions hold references that are only released when WebUI shuts down

   OLOG_INFO("Shutdown: command_router");
   command_router_shutdown();

   OLOG_INFO("Shutdown: llm_rate_limit");
   llm_rate_limit_cleanup();

#ifdef DAWN_ENABLE_CODE_PROJECTS
   OLOG_INFO("Shutdown: code_project_service");
   code_project_service_shutdown(); /* join the import worker before registry teardown */
#endif
#ifdef DAWN_ENABLE_MCP_BRIDGE_TOOL
   OLOG_INFO("Shutdown: mcp_bridge");
   mcp_bridge_shutdown(); /* disconnect MCP clients + free slot table */
#endif

   OLOG_INFO("Shutdown: tool_registry");
   tool_registry_shutdown();

   /* Before the music library and decoders it plays from go */
   OLOG_INFO("Shutdown: music speaker");
   music_speaker_cleanup();

   // Cleanup chunking manager (if initialized)
   if (chunk_mgr) {
      OLOG_INFO("Shutdown: chunking_manager");
      chunking_manager_cleanup(chunk_mgr);
   }

   // Stop ASR recording if active and cleanup ASR
   OLOG_INFO("Shutdown: ASR");
   asr_stop_recording();
   asr_cleanup(asr_ctx);

#ifdef ENABLE_AEC
   OLOG_INFO("Shutdown: AEC");
   aec_cleanup();
#endif

   // Stop audio capture thread and clean up resources
   if (audio_capture_ctx) {
      OLOG_INFO("Shutdown: audio_capture");
      audio_capture_stop(audio_capture_ctx);
      audio_capture_ctx = NULL;
   }

   OLOG_INFO("Shutdown: music_scanner");
   music_scanner_stop();
   music_db_cleanup();

   OLOG_INFO("Shutdown: audio_decoder");
   audio_decoder_cleanup();

   OLOG_INFO("Shutdown: audio_backend");
   audio_backend_cleanup();

   free(max_buff);
   free(command_text); /* an utterance still held at shutdown */

   // Note: preroll_buffer is statically allocated, no free needed

   // Note: curl_global_cleanup() is called via atexit() registered at startup

   /* Metrics are in-memory only (dawn_metrics_t in src/ui/metrics.c).
    * File-based dawn_stats_*.json export has been removed. */

#ifdef ENABLE_WEBUI
   if (webui_music_server_is_running()) {
      OLOG_INFO("Shutdown: webui_music_server");
      webui_music_server_shutdown();
   }
   if (webui_server_is_running()) {
      OLOG_INFO("Shutdown: webui_server");
      webui_server_shutdown();
   }
   if (worker_pool_is_initialized()) {
      OLOG_INFO("Shutdown: worker_pool");
      worker_pool_shutdown();
   }
#endif
   /* After the WebUI's players and the speaker are gone (a tool call still
    * holding one at exit keeps its queue, see music_queue_shutdown) */
   music_queue_shutdown();

   /* Cleanup session manager AFTER WebUI shutdown so WebSocket sessions are released */
   session_manager_cleanup();

   metrics_cleanup();

#ifdef ENABLE_TUI
   // Cleanup TUI before closing logging
   if (enable_tui) {
      tui_cleanup();
      // Re-enable console logging for any final messages
      logging_suppress_console(0);
   }
#endif

   // Close the log file properly
   close_logging();

   // Check if restart was requested (e.g., from WebUI after config change)
   // s_saved_argv[0] is set if dawn_save_argv() succeeded
   if (g_restart_requested && s_saved_argv[0] != NULL) {
      // Use /proc/self/exe for reliable path to current executable
      // This handles cases where argv[0] might be relative or modified
      extern char **environ;
      printf("Restarting DAWN...\n");
      fflush(stdout);

      // execve() replaces the entire process image, so:
      // - All memory (heap, stack, BSS) is released by the kernel
      // - No need to free s_saved_argv or other resources
      // - File descriptors without FD_CLOEXEC remain open (none expected here)
      execve("/proc/self/exe", s_saved_argv, environ);

      // If we get here, execve failed
      perror("Failed to restart DAWN");
      return 1;
   }

   // s_saved_argv uses static storage, no cleanup needed
   return 0;
}
