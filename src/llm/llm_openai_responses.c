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
 * OpenAI /v1/responses API implementation. Used for the gpt-5.4 family where
 * /v1/chat/completions rejects reasoning_effort + function tools. Operates in
 * stateless mode (Mode B) — echoes prior reasoning items in the input array
 * rather than relying on server state via previous_response_id, so resumed
 * conversations and operator-driven history mutation continue to work.
 *
 * The turn's output items (reasoning, text, function calls) are captured in
 * order as provider-neutral blocks (llm_turn_blocks.h); the next request
 * replays OpenAI's own reasoning items from them.
 */

#include "llm/llm_openai_responses.h"

#include <ctype.h>
#include <curl/curl.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "config/dawn_config.h"
#include "core/curl_buffer.h"
#include "core/session_manager.h"
#include "llm/llm_cache_monitor.h"
#include "llm/llm_capabilities.h"
#include "llm/llm_command_parser.h"
#include "llm/llm_context.h"
#include "llm/llm_history_kind.h"
#include "llm/llm_interface.h"
#include "llm/llm_key_tag.h"
#include "llm/llm_model_version.h"
#include "llm/llm_openai_internal.h"
#include "llm/llm_openai_responses_input.h"
#include "llm/llm_request_capture.h"
#include "llm/llm_streaming.h"
#include "llm/llm_tool_images_render.h"
#include "llm/llm_tools.h"
#include "llm/llm_turn_blocks.h"
#include "llm/sse_parser.h"
#include "logging.h"
#include "ui/metrics.h"
#include "utils/string_utils.h"
#ifdef ENABLE_WEBUI
#include "webui/webui_server.h"
#endif

/* External CURL progress callback for interrupt support (defined in dawn.c) */
extern int llm_curl_progress_callback(void *clientp,
                                      curl_off_t dltotal,
                                      curl_off_t dlnow,
                                      curl_off_t ultotal,
                                      curl_off_t ulnow);

/* External cancellation check */
extern int llm_is_interrupt_requested(void);
extern int llm_get_effective_timeout_ms(void);

/* Cap on raw HTTP body capture (used only for error message extraction on
 * non-200). 200 responses don't actually need this — the SSE parser consumes
 * the stream directly — so the cap is sized for the much smaller error envelope.
 * Most OpenAI error JSON is well under 1 KB; 8 KB leaves headroom for verbose
 * validation arrays without burning memory on every healthy stream. */
#define RESPONSES_RAW_BUFFER_MAX (8 * 1024)

/* Endpoint path. Internal — not part of the public header. */
#define OPENAI_RESPONSES_ENDPOINT "/v1/responses"

/* =============================================================================
 * Streaming context (wraps llm_stream_context_t with Responses-specific state)
 * ============================================================================= */

/**
 * @brief Per-stream state for the Responses event handler.
 *
 * Function call assembly: each function_call item gets a slot in
 * stream_ctx->tool_calls[] and a parallel argument buffer here. Items are
 * matched by their `item_id` (fc_...) since deltas reference item_id, not
 * call_id. We also track an active_index for the most-recent in-progress
 * function_call as a fast path for the common single-tool-at-a-time case.
 */
typedef struct {
   sse_parser_t *sse_parser;
   llm_stream_context_t *stream_ctx;

   /* Raw response capture for error message extraction on non-200.  Cap
    * at RESPONSES_RAW_BUFFER_MAX (8 KB) — matches Claude's streaming
    * context pattern (see llm_claude.c). */
   curl_buffer_t raw_response;

   /* Per-function-call state. item_ids parallel stream_ctx->tool_calls[].
    * fc_args_len tracks the running argument-buffer length so per-delta append
    * is O(1) instead of O(n) (avoids strlen on each delta). */
   char fc_item_ids[LLM_TOOLS_MAX_PARALLEL_CALLS][64];
   size_t fc_args_len[LLM_TOOLS_MAX_PARALLEL_CALLS];
   int fc_count;
   int active_fc_index; /* -1 when no function_call item open */

   /* The turn's output items as blocks, in order (llm_turn_blocks.h).  Their
    * sizes are capped so a misbehaving upstream can't bloat every later
    * request: reasoning on its own, everything together as well (a turn over
    * that keeps no blocks, and replays as plain text and tool calls). */
   struct json_object *blocks;
   size_t reasoning_bytes;
   size_t block_bytes;
   bool blocks_over;
   const char *model;
   char carrier[LLM_CARRIER_MAX]; /* who issued its reasoning (llm_turn_blocks_carrier) */

   /* Final response.id captured at response.completed */
   char response_id[64];

   /* Captured usage from response.completed */
   int reasoning_tokens;
} responses_stream_ctx_t;

/* =============================================================================
 * History conversion: DAWN's chat-completions-shaped history → Responses input
 * ============================================================================= */

/**
 * @brief Convert chat-completions tool definitions to the Responses flat schema.
 *
 * Chat completions: [{type:"function", function:{name,description,parameters}}]
 * Responses:        [{type:"function", name, description, parameters, strict?}]
 *
 * Returns a new array (caller json_object_put). Returns NULL if input is NULL.
 */
static struct json_object *flatten_tools_for_responses(struct json_object *cc_tools) {
   if (!cc_tools || json_object_get_type(cc_tools) != json_type_array)
      return NULL;

   struct json_object *out = json_object_new_array();
   int n = json_object_array_length(cc_tools);
   for (int i = 0; i < n; i++) {
      struct json_object *tool = json_object_array_get_idx(cc_tools, i);
      struct json_object *type_obj, *fn_obj;
      if (!json_object_object_get_ex(tool, "type", &type_obj))
         continue;
      if (strcmp(json_object_get_string(type_obj), "function") != 0)
         continue;
      if (!json_object_object_get_ex(tool, "function", &fn_obj))
         continue;

      struct json_object *flat = json_object_new_object();
      json_object_object_add(flat, "type", json_object_new_string("function"));

      struct json_object *name_obj, *desc_obj, *params_obj;
      if (json_object_object_get_ex(fn_obj, "name", &name_obj)) {
         json_object_object_add(flat, "name",
                                json_object_new_string(json_object_get_string(name_obj)));
      }
      if (json_object_object_get_ex(fn_obj, "description", &desc_obj)) {
         json_object_object_add(flat, "description",
                                json_object_new_string(json_object_get_string(desc_obj)));
      }
      if (json_object_object_get_ex(fn_obj, "parameters", &params_obj)) {
         json_object_object_add(flat, "parameters", json_object_get(params_obj));
      }
      json_object_array_add(out, flat);
   }
   return out;
}

/* =============================================================================
 * Reasoning effort selection
 * ============================================================================= */

/* The request's reasoning effort: the session's mode and effort resolved
 * against the model (models.toml [thinking.openai]).  "disabled" is effort
 * "none"; a model that can't turn reasoning off, or a utility call, gets its
 * lowest level (a utility call with its own utility_effort gets that).  Always explicit: an omitted
 * effort runs OpenAI's default. */
static const char *select_reasoning_effort(const char *model_name,
                                           llm_thinking_resolved_t *resolved) {
   llm_thinking_resolve_current(LLM_CLOUD, CLOUD_PROVIDER_OPENAI, model_name, resolved);
   if (!resolved->controllable) {
      return NULL;
   }
   if (resolved->mode == LLM_THINK_DISABLED) {
      return "none";
   }
   return resolved->effort[0] ? resolved->effort : NULL;
}

/* =============================================================================
 * Request building
 * ============================================================================= */

static bool is_current_session_remote_local(void) {
   session_t *s = session_get_command_context();
   if (!s)
      return false;
   return s->type != SESSION_TYPE_LOCAL;
}


/**
 * @brief Build the full Responses request JSON payload.
 *
 * @param prior_response_id Optional previous_response_id for Mode A (NULL → Mode B).
 *                          Reserved for future session-scoped optimization; current
 *                          callers always pass NULL.
 */
static struct json_object *build_responses_request(struct json_object *history,
                                                   const char *input_text,
                                                   const char *model_name,
                                                   const char *carrier,
                                                   int iteration,
                                                   const char *prior_response_id) {
   struct json_object *root = json_object_new_object();

   json_object_object_add(root, "model", json_object_new_string(model_name));
   json_object_object_add(root, "stream", json_object_new_boolean(1));
   /* Stateless: don't persist on the server. Mode B echoes reasoning items in input. */
   json_object_object_add(root, "store", json_object_new_boolean(0));

   /* Explicit prompt caching (prompt_cache_options + prompt_cache_breakpoint) is a
    * GPT-5.6+ feature; gpt-5.4/5.5 also route through this Responses path
    * (llm_openai_model_prefers_responses_api: minor >= 4) and reject those fields as
    * unknown params. Gate both on model >= 5.6. */
   int cache_major = 0, cache_minor = 0;
   llm_parse_model_version(model_name, &cache_major, &cache_minor);
   const bool cache_explicit_supported = (cache_major > 5) ||
                                         (cache_major == 5 && cache_minor >= 6);

   /* Without the routing key, live measurement showed only the static
    * instructions+tools header caching across turns. */
   llm_openai_add_prompt_cache_key(root);

   /* Prompt-cache mode (GPT-5.6+ only — see cache_explicit_supported). "implicit" keeps
    * OpenAI's automatic end-of-messages breakpoint (preserves the within-turn tool-loop
    * hit; for an append-only conversation request it is also what caches the history
    * across turns) AND honors the explicit prompt_cache_breakpoint that build_input
    * stamps on the last stable input_text before a volatile block. Only a history
    * without a frozen prefix (a research run) has a volatile block; there the explicit
    * breakpoint is what lets the history cache across rounds (the documented "a shared
    * prefix is not always a cached prefix" fix). Raw-JSON path, so this works regardless of the
    * Python SDK's type lag. TTL defaults to 30m on 5.6, so it is left unset.
    *
    * Deliberate cost tradeoff: implicit mode re-writes the ~2K changing volatile+question
    * suffix each turn at the 1.25x cache-write rate. That is dwarfed by now reading the
    * large stable history prefix at 0.1x instead of re-writing it, and — unlike an
    * explicit-only mode — it preserves within-turn tool-loop caching (tool outputs are
    * appended after the question, so the implicit end breakpoint caches the growing prefix
    * iteration-to-iteration). Do not "optimize" to explicit-only without re-measuring. */
   if (cache_explicit_supported) {
      struct json_object *pco = json_object_new_object();
      if (pco != NULL) {
         json_object_object_add(pco, "mode", json_object_new_string("implicit"));
         json_object_object_add(root, "prompt_cache_options", pco);
      }
   }

   /* Always request encrypted_content so we can round-trip reasoning items */
   struct json_object *include_arr = json_object_new_array();
   json_object_array_add(include_arr, json_object_new_string("reasoning.encrypted_content"));
   json_object_object_add(root, "include", include_arr);

   /* Reasoning config */
   llm_thinking_resolved_t resolved;
   const char *effort = select_reasoning_effort(model_name, &resolved);
   if (effort) {
      struct json_object *reasoning = json_object_new_object();
      json_object_object_add(reasoning, "effort", json_object_new_string(effort));
      if (resolved.mode != LLM_THINK_DISABLED) {
         json_object_object_add(reasoning, "summary", json_object_new_string("auto"));
      }
      json_object_object_add(root, "reasoning", reasoning);
      OLOG_INFO("Responses: reasoning effort '%s' for %s%s", effort, model_name,
                resolved.clamped ? " (setting resolved to what the model accepts)" : "");
   }

   /* System → instructions: ONLY the leading system message (a conversation's frozen
    * prefix), kept byte-stable across turns so [instructions][tools][history] forms a
    * cacheable prefix. A conversation's turn context is part of its question; only a
    * history without a frozen prefix (a research run) has a per-turn volatile block,
    * repositioned into `input` (below). The prefix is always present on the live path,
    * so the field presence is itself stable. */
   char *instructions = llm_responses_extract_stable_instructions(history);
   if (instructions) {
      json_object_object_add(root, "instructions", json_object_new_string(instructions));
      free(instructions);
   }
   char *volatile_ctx = llm_responses_extract_volatile_context(history);
   int leading_run = llm_responses_count_leading_system_run(history);

   /* Input items (or previous_response_id for Mode A) */
   if (prior_response_id && *prior_response_id) {
      json_object_object_add(root, "previous_response_id",
                             json_object_new_string(prior_response_id));
      /* Only attach the new user message — server has the rest. NOTE: Mode A is
       * currently unused (callers pass NULL). If it is ever revived, the volatile
       * TURN CONTEXT block must be repositioned here too (prepend it before the new
       * user message) or per-turn memory/time context vanishes from these turns. */
      struct json_object *input = json_object_new_array();
      if (input_text && *input_text) {
         struct json_object *item = json_object_new_object();
         json_object_object_add(item, "type", json_object_new_string("message"));
         json_object_object_add(item, "role", json_object_new_string("user"));
         struct json_object *content_array = json_object_new_array();
         struct json_object *part = json_object_new_object();
         json_object_object_add(part, "type", json_object_new_string("input_text"));
         json_object_object_add(part, "text", json_object_new_string(input_text));
         json_object_array_add(content_array, part);
         json_object_object_add(item, "content", content_array);
         json_object_array_add(input, item);
      }
      json_object_object_add(root, "input", input);
      free(volatile_ctx);
   } else {
      /* A model that takes no images reads a fixed text for each a tool
       * returned (llm_tool_images_render.h). */
      struct json_object *shown = is_vision_enabled_for_current_llm()
                                      ? json_object_get(history)
                                      : llm_tool_images_without(history);
      struct json_object *input = shown ? llm_responses_build_input(shown, input_text, volatile_ctx,
                                                                    leading_run,
                                                                    cache_explicit_supported,
                                                                    carrier, model_name)
                                        : NULL;
      json_object_put(shown);
      free(volatile_ctx);
      if (!input) {
         json_object_put(root);
         return NULL;
      }
      json_object_object_add(root, "input", input);
   }

   /* max_output_tokens: reasoning counts toward it, so it follows the effort
    * (every Responses request is streamed); held to the window once the tools
    * are attached (below). */
   const int max_output = llm_reply_max_tokens(LLM_CLOUD, CLOUD_PROVIDER_OPENAI, model_name,
                                               &resolved, true);
   json_object_object_add(root, "max_output_tokens", json_object_new_int(max_output));

   /* Tools.  The loop's last call (iteration at the cap), for a text answer:
    * the tools stay (the request reads as every other did), none may be
    * called. */
   if (llm_tools_enabled(NULL)) {
      struct json_object *cc_tools = llm_tools_request_tools(history,
                                                             is_current_session_remote_local(),
                                                             false, false, NULL);
      if (cc_tools) {
         struct json_object *flat = flatten_tools_for_responses(cc_tools);
         json_object_put(cc_tools);
         if (flat && json_object_array_length(flat) > 0) {
            json_object_object_add(root, "tools", flat);
            json_object_object_add(root, "tool_choice",
                                   json_object_new_string(
                                       iteration >= LLM_TOOLS_MAX_ITERATIONS ? "none" : "auto"));
            json_object_object_add(root, "parallel_tool_calls", json_object_new_boolean(1));
         } else if (flat) {
            json_object_put(flat);
         }
      }
   }

   /* Held to the room the window leaves, the tools included; replaced in
    * place.  input_text counts only when the input above appended it. */
   struct json_object *request_tools = NULL;
   json_object_object_get_ex(root, "tools", &request_tools);
   json_object_object_add(root, "max_output_tokens",
                          json_object_new_int(
                              llm_context_fit_reply(max_output, history, input_text, request_tools,
                                                    LLM_CLOUD, CLOUD_PROVIDER_OPENAI, model_name)));

   return root;
}

/* =============================================================================
 * SSE event handler
 * ============================================================================= */

/* Largest aggregate reasoning (encrypted content and summary) a turn keeps
 * for replay, and largest total of all its blocks. */
#define RESPONSES_REASONING_BYTES_CAP (256 * 1024)
#define RESPONSES_BLOCK_BYTES_CAP (4 * 1024 * 1024)

/* Count @p bytes toward the turn's blocks; past the cap, keep none. */
static bool responses_blocks_fit(responses_stream_ctx_t *rctx, size_t bytes) {
   if (rctx->blocks_over) {
      return false;
   }
   if (rctx->block_bytes + bytes > RESPONSES_BLOCK_BYTES_CAP) {
      OLOG_WARNING("Responses: turn output over %d bytes; its blocks aren't kept (replayed as "
                   "text and tool calls)",
                   RESPONSES_BLOCK_BYTES_CAP);
      rctx->blocks_over = true;
      json_object_put(rctx->blocks);
      rctx->blocks = NULL;
      return false;
   }
   rctx->block_bytes += bytes;
   return true;
}

/* A reasoning item's summary rebuilt from its text parts (not the upstream
 * object as sent).  Adds the text's size to @p bytes. */
static struct json_object *responses_summary(struct json_object *item, size_t *bytes) {
   struct json_object *in = NULL;
   struct json_object *out = json_object_new_array();
   if (!out || !json_object_object_get_ex(item, "summary", &in) ||
       !json_object_is_type(in, json_type_array)) {
      return out;
   }
   const size_t n = json_object_array_length(in);
   for (size_t i = 0; i < n; i++) {
      struct json_object *text = NULL;
      if (!json_object_object_get_ex(json_object_array_get_idx(in, i), "text", &text)) {
         continue;
      }
      const char *t = json_object_get_string(text);
      if (!t) {
         continue;
      }
      struct json_object *part = json_object_new_object();
      if (!part) {
         continue;
      }
      json_object_object_add(part, "type", json_object_new_string("summary_text"));
      json_object_object_add(part, "text", json_object_new_string(t));
      json_object_array_add(out, part);
      *bytes += strlen(t);
   }
   return out;
}

/* A string field of an output item, or NULL. */
static const char *item_str(struct json_object *item, const char *key) {
   struct json_object *v = NULL;
   return json_object_object_get_ex(item, key, &v) ? json_object_get_string(v) : NULL;
}

/**
 * @brief Record a finished output item as the turn's next block
 *
 * Reasoning keeps only what a replay needs (type, id, summary,
 * encrypted_content); a message's output_text parts become text; a function
 * call becomes a tool call under its call_id (the tool loop reconciles these
 * with the calls that ran).  Other item types aren't replayed.
 */
static void responses_capture_item(responses_stream_ctx_t *rctx,
                                   const char *type,
                                   struct json_object *item) {
   if (rctx->blocks_over) {
      return;
   }
   if (!rctx->blocks) {
      rctx->blocks = llm_turn_blocks_new();
      if (!rctx->blocks) {
         return;
      }
   }
   if (strcmp(type, "reasoning") == 0) {
      const char *enc = item_str(item, "encrypted_content");
      size_t size = enc ? strlen(enc) : 0;
      struct json_object *summary = responses_summary(item, &size);
      if (rctx->reasoning_bytes + size > RESPONSES_REASONING_BYTES_CAP) {
         OLOG_WARNING("Responses: reasoning items %zu+%zu bytes exceed the %d cap; not kept "
                      "for replay",
                      rctx->reasoning_bytes, size, RESPONSES_REASONING_BYTES_CAP);
         json_object_put(summary);
         return;
      }
      struct json_object *native = json_object_new_object();
      if (!native || !summary || !responses_blocks_fit(rctx, size)) {
         json_object_put(native);
         json_object_put(summary);
         return;
      }
      json_object_object_add(native, "type", json_object_new_string("reasoning"));
      const char *id = item_str(item, "id");
      if (id) {
         json_object_object_add(native, "id", json_object_new_string(id));
      }
      json_object_object_add(native, "summary", summary);
      if (enc) {
         json_object_object_add(native, "encrypted_content", json_object_new_string(enc));
      }
      rctx->reasoning_bytes += size;
      llm_turn_blocks_add_reasoning(rctx->blocks, rctx->carrier, LLM_FORMAT_OPENAI, rctx->model,
                                    native);
   } else if (strcmp(type, "message") == 0) {
      struct json_object *content;
      if (!json_object_object_get_ex(item, "content", &content) ||
          !json_object_is_type(content, json_type_array)) {
         return;
      }
      const size_t n = json_object_array_length(content);
      for (size_t i = 0; i < n; i++) {
         struct json_object *part = json_object_array_get_idx(content, i);
         const char *ptype = item_str(part, "type");
         const char *text = item_str(part, "text");
         if (ptype && strcmp(ptype, "output_text") == 0 && text &&
             responses_blocks_fit(rctx, strlen(text))) {
            llm_turn_blocks_add_text(rctx->blocks, text);
         }
      }
   } else if (strcmp(type, "function_call") == 0) {
      const char *call_id = item_str(item, "call_id");
      const char *name = item_str(item, "name");
      const char *args = item_str(item, "arguments");
      const size_t size = (args ? strlen(args) : 0) + (name ? strlen(name) : 0);
      if (call_id && name && responses_blocks_fit(rctx, size)) {
         llm_turn_blocks_add_tool_call(rctx->blocks, call_id, name, args);
      }
   }
}

/**
 * @brief Locate or create a function_call slot keyed by item_id.
 *
 * Returns the index in stream_ctx->tool_calls.calls[], or -1 on overflow.
 */
static int responses_fc_slot(responses_stream_ctx_t *rctx, const char *item_id) {
   if (!item_id)
      return -1;
   /* Reject item_ids that won't fit in the slot — silently truncating could let
    * two distinct ids collide on their first 63 bytes, which would route
    * arguments from one call into another's buffer. OpenAI ids are currently
    * ~40 chars; reject anything that approaches the buffer limit. */
   size_t id_len = strlen(item_id);
   if (id_len >= sizeof(rctx->fc_item_ids[0])) {
      OLOG_WARNING("Responses: rejecting function_call item_id of %zu bytes (>%zu)", id_len,
                   sizeof(rctx->fc_item_ids[0]) - 1);
      return -1;
   }
   for (int i = 0; i < rctx->fc_count; i++) {
      if (strcmp(rctx->fc_item_ids[i], item_id) == 0)
         return i;
   }
   if (rctx->fc_count >= LLM_TOOLS_MAX_PARALLEL_CALLS) {
      OLOG_WARNING("Responses: function_call overflow (max %d)", LLM_TOOLS_MAX_PARALLEL_CALLS);
      return -1;
   }
   int idx = rctx->fc_count++;
   memcpy(rctx->fc_item_ids[idx], item_id, id_len);
   rctx->fc_item_ids[idx][id_len] = '\0';
   if (idx >= rctx->stream_ctx->tool_calls.count) {
      rctx->stream_ctx->tool_calls.count = idx + 1;
   }
   return idx;
}

/**
 * @brief Append a string delta to a function_call's argument buffer.
 *
 * O(1) per call — uses the cached fc_args_len[idx] instead of strlen'ing
 * the accumulated buffer (which is O(n²) over a multi-KB JSON-args stream
 * delivered in many small deltas).
 */
static void responses_fc_append_args(responses_stream_ctx_t *rctx, int idx, const char *delta) {
   if (idx < 0 || !delta)
      return;
   tool_call_t *call = &rctx->stream_ctx->tool_calls.calls[idx];
   bool was_cut = call->args_truncated;
   llm_tools_args_append(call->arguments, &rctx->fc_args_len[idx], &call->args_truncated, delta,
                         strlen(delta), false);
   if (call->args_truncated && !was_cut) {
      OLOG_WARNING("Responses: function_call '%s' args cut at %d bytes", call->name,
                   LLM_TOOLS_ARGS_LEN - 1);
   }
}

/**
 * @brief Whitelist of SSE event types this handler actually consumes.
 *
 * Cheap pre-parse filter: the Responses stream emits ~20 distinct event types
 * and we only care about 9 of them. Skipping the parse for the rest (especially
 * high-frequency ones like response.in_progress, response.content_part.added/done,
 * response.output_text.done, plus the built-in tool status events) avoids a
 * json_tokener_parse + json_object_put on every heartbeat — material savings on
 * reasoning-heavy turns that emit 50–200 events/sec.
 */
static bool responses_event_is_handled(const char *event_type) {
   return strcmp(event_type, "response.output_text.delta") == 0 ||
          strcmp(event_type, "response.reasoning_summary_text.delta") == 0 ||
          strcmp(event_type, "response.output_item.added") == 0 ||
          strcmp(event_type, "response.function_call_arguments.delta") == 0 ||
          strcmp(event_type, "response.function_call_arguments.done") == 0 ||
          strcmp(event_type, "response.output_item.done") == 0 ||
          strcmp(event_type, "response.completed") == 0 ||
          strcmp(event_type, "response.incomplete") == 0 ||
          strcmp(event_type, "response.failed") == 0 || strcmp(event_type, "error") == 0;
}

static void responses_handle_event(const char *event_type, const char *event_data, void *userdata) {
   responses_stream_ctx_t *rctx = (responses_stream_ctx_t *)userdata;
   if (!event_type || !event_data || !rctx)
      return;

   /* Skip ignored event types BEFORE the JSON parse — those are the bulk of
    * the stream during reasoning turns. */
   if (!responses_event_is_handled(event_type))
      return;

   struct json_object *root = json_tokener_parse(event_data);
   if (!root) {
      return;
   }

#ifdef ENABLE_WEBUI
   /* Cache once per event — used by multiple branches below. */
   session_t *ws = session_get_command_context();
   bool has_ws_session = ws && ws->type == SESSION_TYPE_WEBUI;
#endif

   if (strcmp(event_type, "response.output_text.delta") == 0) {
      struct json_object *d;
      if (json_object_object_get_ex(root, "delta", &d)) {
         const char *txt = json_object_get_string(d);
         if (txt && *txt) {
            /* Forward to text chunk callback (TTS sink) and accumulate */
            if (rctx->stream_ctx->callback) {
               rctx->stream_ctx->callback(txt, rctx->stream_ctx->callback_userdata);
            }
            if (rctx->stream_ctx->chunk_callback) {
               rctx->stream_ctx->chunk_callback(LLM_CHUNK_TEXT, txt,
                                                rctx->stream_ctx->chunk_callback_userdata);
            }
            /* Best-effort accumulate via re-feed of generic stream handler is unsafe
             * (different event shape). Instead, the single-shot reader uses
             * llm_stream_get_response_ref which reads accumulated_response. We append
             * directly using the same growth pattern by emitting a synthetic delta. */
            llm_stream_append_text(rctx->stream_ctx, txt);
         }
      }
   } else if (strcmp(event_type, "response.reasoning_summary_text.delta") == 0) {
      struct json_object *d;
      if (json_object_object_get_ex(root, "delta", &d)) {
         const char *txt = json_object_get_string(d);
         if (txt && *txt) {
            llm_stream_append_thinking(rctx->stream_ctx, txt);
            rctx->stream_ctx->has_thinking = 1;
            if (rctx->stream_ctx->chunk_callback) {
               rctx->stream_ctx->chunk_callback(LLM_CHUNK_THINKING, txt,
                                                rctx->stream_ctx->chunk_callback_userdata);
            }
#ifdef ENABLE_WEBUI
            if (has_ws_session) {
               webui_send_thinking_delta(ws, txt);
            }
#endif
         }
      }
   } else if (strcmp(event_type, "response.output_item.added") == 0) {
      struct json_object *item;
      if (json_object_object_get_ex(root, "item", &item)) {
         struct json_object *type_obj;
         if (json_object_object_get_ex(item, "type", &type_obj)) {
            const char *t = json_object_get_string(type_obj);
            if (t && strcmp(t, "function_call") == 0) {
               struct json_object *id_obj, *call_id_obj, *name_obj;
               const char *item_id = NULL;
               if (json_object_object_get_ex(item, "id", &id_obj)) {
                  item_id = json_object_get_string(id_obj);
               }
               int idx = responses_fc_slot(rctx, item_id);
               if (idx >= 0) {
                  rctx->active_fc_index = idx;
                  tool_call_t *call = &rctx->stream_ctx->tool_calls.calls[idx];
                  if (json_object_object_get_ex(item, "call_id", &call_id_obj)) {
                     safe_strscpy(call->id, json_object_get_string(call_id_obj));
                  }
                  if (json_object_object_get_ex(item, "name", &name_obj)) {
                     safe_strscpy(call->name, json_object_get_string(name_obj));
                  }
                  call->arguments[0] = '\0';
                  call->args_truncated = false;
                  rctx->fc_args_len[idx] = 0;
                  rctx->stream_ctx->has_tool_calls = 1;
               }
            } else if (t && strcmp(t, "reasoning") == 0) {
               /* Reasoning items are captured on .done (encrypted_content
                * isn't populated until the item closes); only its time starts here. */
               llm_stream_thinking_began(rctx->stream_ctx);
            }
         }
      }
#ifdef ENABLE_WEBUI
      if (has_ws_session) {
         struct json_object *type_obj, *item_inner;
         if (json_object_object_get_ex(root, "item", &item_inner) &&
             json_object_object_get_ex(item_inner, "type", &type_obj) &&
             json_object_get_string(type_obj) &&
             strcmp(json_object_get_string(type_obj), "reasoning") == 0) {
            webui_send_thinking_start(ws, "openai");
         }
      }
#endif
   } else if (strcmp(event_type, "response.function_call_arguments.delta") == 0) {
      struct json_object *id_obj, *delta_obj;
      const char *item_id = NULL;
      if (json_object_object_get_ex(root, "item_id", &id_obj)) {
         item_id = json_object_get_string(id_obj);
      }
      int idx = (item_id ? responses_fc_slot(rctx, item_id) : rctx->active_fc_index);
      if (json_object_object_get_ex(root, "delta", &delta_obj)) {
         responses_fc_append_args(rctx, idx, json_object_get_string(delta_obj));
      }
   } else if (strcmp(event_type, "response.function_call_arguments.done") == 0) {
      /* Authoritative final arguments — overwrite the accumulated buffer */
      struct json_object *id_obj, *args_obj;
      const char *item_id = NULL;
      if (json_object_object_get_ex(root, "item_id", &id_obj)) {
         item_id = json_object_get_string(id_obj);
      }
      int idx = (item_id ? responses_fc_slot(rctx, item_id) : rctx->active_fc_index);
      if (idx >= 0 && json_object_object_get_ex(root, "arguments", &args_obj)) {
         tool_call_t *call = &rctx->stream_ctx->tool_calls.calls[idx];
         const char *args = json_object_get_string(args_obj);
         if (args) {
            llm_tools_args_append(call->arguments, &rctx->fc_args_len[idx], &call->args_truncated,
                                  args, strlen(args), true);
            if (call->args_truncated) {
               OLOG_WARNING("Responses: function_call '%s' args cut at %d bytes", call->name,
                            LLM_TOOLS_ARGS_LEN - 1);
            }
         }
      }
   } else if (strcmp(event_type, "response.output_item.done") == 0) {
      struct json_object *item;
      if (json_object_object_get_ex(root, "item", &item)) {
         struct json_object *type_obj;
         if (json_object_object_get_ex(item, "type", &type_obj)) {
            const char *t = json_object_get_string(type_obj);
            if (t && strcmp(t, "function_call") == 0) {
               rctx->active_fc_index = -1;
            } else if (t && strcmp(t, "reasoning") == 0) {
               llm_stream_thinking_ended(rctx->stream_ctx);
            }
            if (t) {
               responses_capture_item(rctx, t, item);
            }
         }
      }
#ifdef ENABLE_WEBUI
      if (has_ws_session) {
         struct json_object *item_inner, *type_obj;
         if (json_object_object_get_ex(root, "item", &item_inner) &&
             json_object_object_get_ex(item_inner, "type", &type_obj) &&
             json_object_get_string(type_obj) &&
             strcmp(json_object_get_string(type_obj), "reasoning") == 0) {
            webui_send_thinking_end(ws, rctx->stream_ctx->thinking_size > 0);
         }
      }
#endif
   } else if (strcmp(event_type, "response.completed") == 0 ||
              strcmp(event_type, "response.incomplete") == 0) {
      /* Incomplete: it stopped at the output limit, the same response shape. */
      struct json_object *resp = NULL;
      if (json_object_object_get_ex(root, "response", &resp)) {
         struct json_object *id_obj, *usage_obj;
         if (json_object_object_get_ex(resp, "id", &id_obj)) {
            const char *id = json_object_get_string(id_obj);
            if (id) {
               size_t id_len = strlen(id);
               if (id_len >= sizeof(rctx->response_id)) {
                  /* Truncation here would silently break a future Mode A
                   * (previous_response_id) follow-up — log so it's noticed. */
                  OLOG_WARNING("Responses: response.id length %zu exceeds buffer %zu, truncating",
                               id_len, sizeof(rctx->response_id) - 1);
               }
               safe_strscpy(rctx->response_id, id);
            }
         }
         if (json_object_object_get_ex(resp, "usage", &usage_obj)) {
            /* Responses-API usage shape:
             *   { "input_tokens": N,
             *     "input_tokens_details": { "cached_tokens": M },
             *     "output_tokens": N,
             *     "output_tokens_details": { "reasoning_tokens": M },
             *     "total_tokens": N }
             *
             * Up to this commit only reasoning_tokens was extracted — input/
             * output/cached_tokens were silently dropped, so per-session metrics
             * for gpt-5.4* (the only Responses-routed family today) reported
             * zeros across the board and OpenAI cache activity was invisible.
             * Mirror the chat-completions parser at llm_openai_chat_completions.c
             * so the two paths feed metrics identically. */
            int input_tokens = 0;
            int output_tokens = 0;
            int cached_tokens = 0;

            struct json_object *tok_obj;
            if (json_object_object_get_ex(usage_obj, "input_tokens", &tok_obj))
               input_tokens = json_object_get_int(tok_obj);
            if (json_object_object_get_ex(usage_obj, "output_tokens", &tok_obj))
               output_tokens = json_object_get_int(tok_obj);

            int cache_write_tokens = 0;
            struct json_object *in_details;
            if (json_object_object_get_ex(usage_obj, "input_tokens_details", &in_details)) {
               if (json_object_object_get_ex(in_details, "cached_tokens", &tok_obj))
                  cached_tokens = json_object_get_int(tok_obj);
               /* GPT-5.6+ also reports cache_write_tokens (prefix newly written to cache,
                * billed 1.25x). Tracking it confirms the explicit breakpoint is creating a
                * reusable write and shows the cross-turn read/write split. */
               if (json_object_object_get_ex(in_details, "cache_write_tokens", &tok_obj))
                  cache_write_tokens = json_object_get_int(tok_obj);
               if (cached_tokens > 0 || cache_write_tokens > 0)
                  OLOG_DEBUG("OpenAI Responses cache: %d read, %d write tokens", cached_tokens,
                             cache_write_tokens);
            }

            struct json_object *out_details;
            if (json_object_object_get_ex(usage_obj, "output_tokens_details", &out_details)) {
               struct json_object *r_tokens;
               if (json_object_object_get_ex(out_details, "reasoning_tokens", &r_tokens)) {
                  rctx->reasoning_tokens = json_object_get_int(r_tokens);
                  rctx->stream_ctx->reasoning_tokens = rctx->reasoning_tokens;
               }
            }

            if (input_tokens > 0 || output_tokens > 0) {
               metrics_record_llm_tokens(LLM_CLOUD, CLOUD_PROVIDER_OPENAI, input_tokens,
                                         output_tokens, cached_tokens);
               uint32_t session_id = llm_context_usage_session(session_get_command_context());
               llm_usage_report_t usage = { .prompt_tokens = input_tokens,
                                            .completion_tokens = output_tokens,
                                            .cached_tokens = cached_tokens,
                                            .cache_write_tokens = cache_write_tokens,
                                            .type = LLM_CLOUD,
                                            .provider = CLOUD_PROVIDER_OPENAI };
               llm_context_update_usage(session_id, &usage);
               OLOG_DEBUG("Responses usage: %d input, %d output, %d cached, %d write tokens",
                          input_tokens, output_tokens, cached_tokens, cache_write_tokens);
            }
         }
      }
      /* Set finish_reason consistent with chat-completions semantics */
      if (strcmp(event_type, "response.incomplete") == 0) {
         /* Stopped at the output limit, unless a filter stopped it. */
         struct json_object *details = NULL, *reason = NULL;
         const bool filtered = json_object_object_get_ex(resp, "incomplete_details", &details) &&
                               json_object_object_get_ex(details, "reason", &reason) &&
                               strcmp(json_object_get_string(reason)
                                          ? json_object_get_string(reason)
                                          : "",
                                      "content_filter") == 0;
         safe_strscpy(rctx->stream_ctx->finish_reason, filtered ? "content_filter" : "length");
      } else if (rctx->stream_ctx->has_tool_calls) {
         safe_strscpy(rctx->stream_ctx->finish_reason, "tool_calls");
      } else {
         safe_strscpy(rctx->stream_ctx->finish_reason, "stop");
      }
      rctx->stream_ctx->stream_complete = 1;
   } else if (strcmp(event_type, "response.failed") == 0 || strcmp(event_type, "error") == 0) {
      struct json_object *err;
      const char *msg = NULL;
      if (json_object_object_get_ex(root, "error", &err)) {
         struct json_object *m;
         if (json_object_object_get_ex(err, "message", &m)) {
            msg = json_object_get_string(m);
         }
      } else {
         struct json_object *resp, *resp_err, *m;
         if (json_object_object_get_ex(root, "response", &resp) &&
             json_object_object_get_ex(resp, "error", &resp_err) &&
             json_object_object_get_ex(resp_err, "message", &m)) {
            msg = json_object_get_string(m);
         }
      }
      OLOG_ERROR("Responses stream %s: %s", event_type, msg ? msg : "(no message)");
      safe_strscpy(rctx->stream_ctx->finish_reason, "error");
      safe_strscpy(rctx->stream_ctx->stream_error, msg && msg[0] ? msg : event_type);
      rctx->stream_ctx->stream_complete = 1;
   }

   json_object_put(root);
}

/* =============================================================================
 * CURL write callback
 * ============================================================================= */

static size_t responses_write_callback(void *contents, size_t size, size_t nmemb, void *userdata) {
   responses_stream_ctx_t *rctx = (responses_stream_ctx_t *)userdata;
   size_t total = size * nmemb;
   const char *data = (const char *)contents;

   /* Stopped: take no more of what curl already holds (a short write ends the
    * transfer).  Each event fed on would run its sentence through speech. */
   if (llm_transfer_cancelled()) {
      return 0;
   }

   /* Capture raw response for error message extraction (cap at
    * RESPONSES_RAW_BUFFER_MAX).  Matches Claude's streaming context
    * pattern (see llm_claude.c). */
   if (rctx->raw_response.size < RESPONSES_RAW_BUFFER_MAX) {
      size_t space = RESPONSES_RAW_BUFFER_MAX - rctx->raw_response.size;
      size_t to_copy = total < space ? total : space;
      curl_buffer_write_callback(contents, 1, to_copy, &rctx->raw_response);
   }

   sse_parser_feed(rctx->sse_parser, data, total);
   return total;
}

/* =============================================================================
 * Public entry point
 * ============================================================================= */

int llm_openai_responses_streaming_single_shot(struct json_object *conversation_history,
                                               const char *input_text,
                                               const char *base_url,
                                               const char *api_key,
                                               const char *model,
                                               llm_openai_text_chunk_callback chunk_callback,
                                               void *callback_userdata,
                                               int iteration,
                                               struct llm_tool_response *result) {
   if (!result) {
      return 1;
   }
   memset(result, 0, sizeof(*result));

   /* Resolve model */
   const char *model_name = model;
   if (!model_name || !*model_name) {
      model_name = llm_get_default_openai_model();
   }
   if (!model_name || !*model_name) {
      OLOG_ERROR("Responses: no model name");
      return 1;
   }

   /* Whose reasoning this request may replay, and whose this turn's is: the
    * endpoint and the key's organization. */
   char carrier[LLM_CARRIER_MAX];
   llm_request_carrier(base_url, api_key, carrier, sizeof(carrier));

   /* Build request JSON */
   struct json_object *root = build_responses_request(conversation_history, input_text, model_name,
                                                      carrier, iteration,
                                                      /*prior_response_id=*/NULL);
   if (!root) {
      OLOG_ERROR("Responses: failed to build request");
      return 1;
   }

   llm_cache_monitor_note_request(root); /* for this call's "LLM cache:" line */
   const char *payload = json_object_to_json_string_ext(root, JSON_C_TO_STRING_PLAIN |
                                                                  JSON_C_TO_STRING_NOSLASHESCAPE);

   OLOG_INFO("OpenAI Responses iter %d: url=%s%s model=%s payload=%zu bytes", iteration, base_url,
             OPENAI_RESPONSES_ENDPOINT, model_name, strlen(payload));

   /* Streaming context */
   responses_stream_ctx_t rctx;
   memset(&rctx, 0, sizeof(rctx));
   rctx.active_fc_index = -1;
   rctx.model = model_name;
   snprintf(rctx.carrier, sizeof(rctx.carrier), "%s", carrier);
   curl_buffer_init_with_max(&rctx.raw_response, RESPONSES_RAW_BUFFER_MAX);

   rctx.stream_ctx = llm_stream_create(LLM_CLOUD, CLOUD_PROVIDER_OPENAI, chunk_callback,
                                       callback_userdata);
   if (!rctx.stream_ctx) {
      OLOG_ERROR("Responses: failed to create stream context");
      json_object_put(root);
      curl_buffer_free(&rctx.raw_response);
      return 1;
   }

   rctx.sse_parser = sse_parser_create(responses_handle_event, &rctx);
   if (!rctx.sse_parser) {
      OLOG_ERROR("Responses: failed to create SSE parser");
      llm_stream_free(rctx.stream_ctx);
      json_object_put(root);
      curl_buffer_free(&rctx.raw_response);
      return 1;
   }

   /* CURL setup with one retry on transient connect failures */
   CURL *curl = NULL;
   struct curl_slist *headers = NULL;
   CURLcode res = CURLE_OK;
   char full_url[2048 + 32];

   const int max_attempts = llm_provider_errors_quiet() ? 1 : 2;
   for (int attempt = 0; attempt < max_attempts; attempt++) {
      curl = curl_easy_init();
      if (!curl) {
         OLOG_ERROR("Responses: curl_easy_init failed");
         sse_parser_free(rctx.sse_parser);
         llm_stream_free(rctx.stream_ctx);
         json_object_put(root);
         curl_buffer_free(&rctx.raw_response);
         return 1;
      }

      headers = llm_openai_build_headers(api_key, base_url);
      headers = curl_slist_append(headers, "Accept: text/event-stream");

      snprintf(full_url, sizeof(full_url), "%s%s", base_url, OPENAI_RESPONSES_ENDPOINT);
      curl_easy_setopt(curl, CURLOPT_URL, full_url);
      curl_easy_setopt(curl, CURLOPT_POSTFIELDS, payload);
      llm_request_capture("openai-responses", full_url, headers, payload);
      curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
      curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, responses_write_callback);
      curl_easy_setopt(curl, CURLOPT_WRITEDATA, &rctx);
      curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
      curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, llm_curl_progress_callback);
      curl_easy_setopt(curl, CURLOPT_XFERINFODATA, NULL);
      curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS,
                       llm_provider_errors_quiet() ? LLM_FALLBACK_CONNECT_TIMEOUT_MS
                                                   : LLM_CONNECT_TIMEOUT_MS);
      {
         int eff_to = llm_get_effective_timeout_ms();
         long lspt = 60L;
         if (eff_to > 60000) {
            lspt = (long)(eff_to / 1000);
         }
         curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1L);
         curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, lspt);
      }

      res = curl_easy_perform(curl);
      if (res == CURLE_OK)
         break;

      bool retryable = (res == CURLE_COULDNT_CONNECT || res == CURLE_COULDNT_RESOLVE_HOST);
      if (res == CURLE_OPERATION_TIMEDOUT && rctx.raw_response.size == 0) {
         retryable = true;
      }
      if (retryable && attempt < max_attempts - 1) {
         OLOG_WARNING("Responses: CURL connect failed (%s), retrying", curl_easy_strerror(res));
         curl_easy_cleanup(curl);
         curl_slist_free_all(headers);
         curl = NULL;
         headers = NULL;
         curl_buffer_reset(&rctx.raw_response);
         sse_parser_reset(rctx.sse_parser);
         for (int ms = 0; ms < 1000; ms += 100) {
            if (llm_is_interrupt_requested())
               break;
            usleep(100000);
         }
         continue;
      }

      /* The write callback ends a stopped transfer with a short write. */
      const bool stopped = res == CURLE_ABORTED_BY_CALLBACK ||
                           (res == CURLE_WRITE_ERROR && llm_transfer_cancelled());
      if (stopped) {
         OLOG_INFO("Responses: transfer interrupted by user");
         /* What had streamed, with the output items that finished. */
         llm_stream_fill_stopped(rctx.stream_ctx, result);
         result->blocks = rctx.blocks;
         rctx.blocks = NULL;
      } else {
         OLOG_ERROR("Responses: curl_easy_perform failed: %s", curl_easy_strerror(res));
      }
      llm_note_curl_failure(curl, res);
#ifdef ENABLE_WEBUI
      if (!stopped && !(llm_provider_errors_quiet() && llm_error_is_transient(llm_last_error()))) {
         session_t *s = session_get_command_context();
         if (s && s->type == SESSION_TYPE_WEBUI) {
            const char *err_code = (res == CURLE_OPERATION_TIMEDOUT) ? "LLM_TIMEOUT" : "LLM_ERROR";
            webui_send_error(s, err_code, curl_easy_strerror(res));
         }
      }
#endif
      curl_easy_cleanup(curl);
      curl_slist_free_all(headers);
      sse_parser_free(rctx.sse_parser);
      llm_stream_free(rctx.stream_ctx);
      json_object_put(root);
      curl_buffer_free(&rctx.raw_response);
      json_object_put(rctx.blocks);
      return 1;
   }

   long http_code = 0;
   curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
   if (http_code != 200) {
      const char *err_msg = llm_openai_parse_error_message(rctx.raw_response.data, http_code);
      OLOG_ERROR("Responses: HTTP %ld: %s", http_code, err_msg);
      if (http_code == 429 || (http_code >= 500 && http_code < 600)) {
         llm_set_last_error(LLM_ERR_TRANSIENT_NETWORK);
      }
#ifdef ENABLE_WEBUI
      session_t *s = session_get_command_context();
      if (s && s->type == SESSION_TYPE_WEBUI &&
          !(llm_provider_errors_quiet() && llm_error_is_transient(llm_last_error()))) {
         webui_send_error(s, "LLM_ERROR", err_msg);
      }
#endif
      curl_easy_cleanup(curl);
      curl_slist_free_all(headers);
      sse_parser_free(rctx.sse_parser);
      llm_stream_free(rctx.stream_ctx);
      json_object_put(root);
      curl_buffer_free(&rctx.raw_response);
      json_object_put(rctx.blocks);
      return 1;
   }

   curl_easy_cleanup(curl);
   curl_slist_free_all(headers);

   if (llm_stream_check_finished(rctx.stream_ctx, "Responses") != 0) {
      sse_parser_free(rctx.sse_parser);
      llm_stream_free(rctx.stream_ctx);
      json_object_put(root);
      curl_buffer_free(&rctx.raw_response);
      json_object_put(rctx.blocks);
      return 1;
   }

   /* Populate result from stream + responses-specific captures */
   if (rctx.stream_ctx->has_tool_calls && rctx.stream_ctx->tool_calls.count > 0) {
      result->has_tool_calls = true;
      memcpy(&result->tool_calls, &rctx.stream_ctx->tool_calls, sizeof(tool_call_list_t));
   }
   result->text = llm_stream_get_response(rctx.stream_ctx);
   result->thinking_content = llm_stream_get_thinking(rctx.stream_ctx);
   result->thinking_ms = llm_stream_get_thinking_ms(rctx.stream_ctx);
   result->reasoning_tokens = rctx.reasoning_tokens;
   if (rctx.stream_ctx->finish_reason[0] != '\0') {
      safe_strscpy(result->finish_reason, rctx.stream_ctx->finish_reason);
   }

   /* Round-trip metadata */
   if (rctx.response_id[0] != '\0') {
      result->response_id = strdup(rctx.response_id);
   }
   /* The turn's blocks: what the next request replays. */
   result->blocks = rctx.blocks;
   rctx.blocks = NULL;

#ifdef ENABLE_WEBUI
   if (rctx.reasoning_tokens > 0) {
      session_t *ws = session_get_command_context();
      if (ws && ws->type == SESSION_TYPE_WEBUI) {
         webui_send_reasoning_summary(ws, rctx.reasoning_tokens);
      }
   }
#endif

   sse_parser_free(rctx.sse_parser);
   llm_stream_free(rctx.stream_ctx);
   json_object_put(root);
   curl_buffer_free(&rctx.raw_response);

   return 0;
}
