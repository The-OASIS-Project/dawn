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

#ifndef LLM_STREAMING_H
#define LLM_STREAMING_H

#include <stddef.h>
#include <stdint.h>
#include <sys/time.h>

#include "llm/llm_claude_binding.h"
#include "llm/llm_claude_blocks.h"
#include "llm/llm_interface.h"
#include "llm/llm_reasoning_details.h"
#include "llm/llm_tools.h"

/**
 * @brief Callback function type for text chunks from LLM stream
 *
 * Called for each incremental text chunk received from the LLM.
 * The text should be processed immediately (e.g., sent to TTS).
 *
 * @param text Incremental text chunk
 * @param userdata User-provided context pointer
 */
typedef void (*text_chunk_callback)(const char *text, void *userdata);

/**
 * @brief Chunk types for extended thinking/reasoning support
 *
 * Used to distinguish between regular response text and thinking/reasoning
 * content from models that support extended thinking (Claude, DeepSeek-R1).
 */
typedef enum {
   LLM_CHUNK_TEXT,    /**< Regular response text content */
   LLM_CHUNK_THINKING /**< Thinking/reasoning content */
} llm_chunk_type_t;

/**
 * @brief Extended callback for chunks with type information
 *
 * Called for each chunk with its type, allowing callers to handle
 * thinking content separately from regular text (e.g., different UI display).
 *
 * @param type Chunk type (text or thinking)
 * @param text Chunk content
 * @param userdata User-provided context pointer
 */
typedef void (*llm_chunk_callback)(llm_chunk_type_t type, const char *text, void *userdata);

/* =============================================================================
 * Provider-Specific Stream State
 * =============================================================================
 * Each LLM provider has different streaming formats requiring different state:
 *
 * - Claude: Event-based state machine with explicit transitions
 *   (message_start → content_block_start → content_block_delta → ... → message_stop)
 *
 * - OpenAI: Self-contained chunks with incremental tool argument deltas
 *
 * - Local (llama.cpp): Uses OpenAI-compatible format
 * ============================================================================= */

/**
 * @brief Claude-specific streaming state
 *
 * Claude's SSE format is a state machine with explicit event types.
 * This struct tracks the current position in that state machine.
 */
typedef struct {
   int message_started;             /**< message_start event received */
   int content_block_active;        /**< Currently inside a content block */
   int input_tokens;                /**< Input tokens from message_start usage */
   int cache_creation_input_tokens; /**< Tokens written to the prompt cache this turn (non-zero
                                         when cache_control: ephemeral is honored and a fresh
                                         entry was created).  Populated from message_start.usage. */
   int cache_read_input_tokens;     /**< Tokens served from cache (billed at the model's cache-read
                                         price).  Populated from message_start.usage. */
   char message_id[64];             /**< message_start message.id (cache diagnostics' next key) */
   char cache_miss_reason[32]; /**< message_start diagnostics.cache_miss_reason.type ("" = none) */
   int cache_missed_tokens;    /**< ...cache_miss_reason.cache_missed_input_tokens */
   llm_claude_drops_t drops;   /**< input_transformations (message_start / final message_delta) */

   /* Tool use block tracking */
   int tool_block_active;              /**< Currently in a tool_use block */
   int tool_index;                     /**< Current tool block index */
   char tool_id[LLM_TOOLS_ID_LEN];     /**< Tool call ID from content_block_start */
   char tool_name[LLM_TOOLS_NAME_LEN]; /**< Tool name from content_block_start */
   char tool_args[LLM_TOOLS_ARGS_LEN]; /**< Accumulated partial_json */
   size_t tool_args_len;               /**< Length of accumulated args */
   bool tool_args_overflow;            /**< args exceeded the buffer and were clipped */

   /* Visual progress tracking (render_visual tool) */
   int visual_progress_active; /**< Notify frontend when render_visual generation starts */

   /* Thinking block tracking (extended thinking) */
   int thinking_block_active;    /**< Currently in a thinking block */
   llm_claude_capture_t capture; /**< Every content block, in order, as sent (the turn's replay) */
} claude_stream_state_t;

/**
 * @brief OpenAI-specific streaming state
 *
 * OpenAI streams tool call arguments as deltas that must be accumulated.
 * Each tool call (up to LLM_TOOLS_MAX_PARALLEL_CALLS) has its own buffer.
 */
typedef struct {
   char tool_args_buffer[LLM_TOOLS_MAX_PARALLEL_CALLS][LLM_TOOLS_ARGS_LEN];
   bool tool_args_overflow[LLM_TOOLS_MAX_PARALLEL_CALLS]; /**< per-call: args clipped at the cap */
   size_t tool_args_len[LLM_TOOLS_MAX_PARALLEL_CALLS];    /**< per-call length, so a delta doesn't
                                                             re-measure the buffer */
} openai_stream_state_t;

/**
 * @brief LLM stream context structure
 *
 * Maintains state for processing streaming LLM responses.
 * Extracts text deltas based on provider-specific format.
 */
typedef struct {
   /* Provider identification */
   llm_type_t llm_type;             /**< LLM type (LOCAL or CLOUD) */
   cloud_provider_t cloud_provider; /**< Cloud provider (if CLOUD) */
   int anthropic_wire; /**< 1: an Anthropic Messages stream (llm_stream_create_messages) */

   /* Callback for streaming text to caller */
   text_chunk_callback callback; /**< User callback for text chunks */
   void *callback_userdata;      /**< User context passed to callback */

   /* Extended callback for thinking support (optional) */
   llm_chunk_callback chunk_callback; /**< Callback with chunk type (NULL if not used) */
   void *chunk_callback_userdata;     /**< User context for chunk callback */

   /* Provider-specific state (union - only one is active based on cloud_provider)
    * Using a union makes it explicit that Claude and OpenAI parsing are mutually
    * exclusive, and reduces memory from ~40KB to ~32KB per stream context. */
   union {
      claude_stream_state_t claude; /**< Claude state machine tracking */
      openai_stream_state_t openai; /**< OpenAI tool args accumulation */
   } provider;

   /* Accumulated complete response for conversation history */
   char *accumulated_response;
   size_t accumulated_size;
   size_t accumulated_capacity;

   /* Accumulated thinking content (extended thinking) */
   char *accumulated_thinking; /**< Full thinking content */
   size_t thinking_size;       /**< Current thinking content length */
   size_t thinking_capacity;   /**< Allocated thinking buffer size */
   int thinking_active;        /**< 1 if thinking content is being received */
   int has_thinking;           /**< 1 if any thinking content was received */
   int reasoning_tokens;       /**< OpenAI o-series reasoning tokens (from usage) */
   uint64_t thinking_open_ms;  /**< Monotonic ms the open reasoning block began; 0 = none open */
   uint64_t thinking_total_ms; /**< Summed length of the call's closed reasoning blocks */

   /* Inline <think> tag filtering state (for models that emit think tags in content) */
   int inside_think_tag;       /**< 1 if currently inside inline <think> block */
   char think_tag_partial[16]; /**< Partial tag buffer for cross-chunk splits */
   int think_tag_partial_len;  /**< Length of partial tag data */

   /* Stream completion tracking */
   int stream_complete;    /**< 1 when stream has ended */
   char stream_error[160]; /**< A failure the stream reported; "" = none */
   char finish_reason[32]; /**< Final finish/stop reason from stream */

   /* TTFT (Time To First Token) tracking for metrics */
   struct timeval stream_start_time; /**< When stream request was initiated */
   int first_token_received;         /**< Flag: 1 if first token has been received */

   /* Real-time token metrics (llama.cpp with timings_per_token: true) */
   int tokens_generated;       /**< Running count of output tokens from timings */
   float tokens_per_second;    /**< Current generation rate from timings */
   int realtime_prompt_tokens; /**< Prompt tokens from first timing chunk */
   int realtime_cached_tokens; /**< KV cache hit tokens from timings */

   /* Tool calls output (populated by either provider) */
   tool_call_list_t tool_calls; /**< Accumulated tool calls */
   int has_tool_calls;          /**< Flag: 1 if tool_calls detected in response */

   /* Chat-completions reasoning to replay (outside the provider union: a
    * Claude stream leaves them NULL).  Gemini signs its reasoning per tool
    * call; OpenRouter streams reasoning_details pieces, merged by type and index
    * and type.  Both go back only to the endpoint and model that issued them
    * (llm_stream_chat_blocks). */
   char *call_signatures[LLM_TOOLS_MAX_PARALLEL_CALLS]; /**< heap, by tool-call index */
   llm_reasoning_details_t reasoning_details;           /**< OpenRouter pieces, merged */
   char served_model[128]; /**< the model the response says served it ("" = not said) */
} llm_stream_context_t;

/**
 * @brief Create a new LLM stream context
 *
 * An OpenAI-format stream (Chat Completions, Responses, local); an Anthropic
 * Messages stream is llm_stream_create_messages().
 *
 * @param llm_type LLM type (LLM_LOCAL or LLM_CLOUD)
 * @param cloud_provider Cloud provider (if LLM_CLOUD)
 * @param callback Function to call for each text chunk
 * @param userdata User context pointer passed to callback
 * @return Newly allocated stream context, or NULL on error
 */
llm_stream_context_t *llm_stream_create(llm_type_t llm_type,
                                        cloud_provider_t cloud_provider,
                                        text_chunk_callback callback,
                                        void *userdata);

/**
 * @brief Create a stream context for an Anthropic Messages stream
 *
 * Parsed as Messages events whoever serves it; usage books under
 * @p cloud_provider (Claude, or OpenRouter's Messages route).
 */
llm_stream_context_t *llm_stream_create_messages(cloud_provider_t cloud_provider,
                                                 text_chunk_callback callback,
                                                 void *userdata);

/**
 * @brief Free an LLM stream context
 *
 * @param ctx Stream context to free
 */
void llm_stream_free(llm_stream_context_t *ctx);

/**
 * @brief Handle an SSE event from the stream
 *
 * Parses the event data (JSON) and extracts text chunks based on
 * provider-specific format. Calls the text callback for each chunk.
 *
 * @param ctx Stream context
 * @param event_data Event data (JSON string)
 */
void llm_stream_handle_event(llm_stream_context_t *ctx, const char *event_data);

/**
 * @brief Append text to a stream context's accumulated response buffer.
 *
 * Public wrapper around the internal accumulator. Used by provider-specific
 * SSE handlers (e.g. the OpenAI Responses path) that emit text outside of the
 * built-in chat-completions/Claude dispatchers but still want their output to
 * surface through llm_stream_get_response().
 */
void llm_stream_append_text(llm_stream_context_t *ctx, const char *text);

/**
 * @brief Append text to a stream context's accumulated thinking buffer.
 */
void llm_stream_append_thinking(llm_stream_context_t *ctx, const char *text);

/**
 * @brief Mark a reasoning block's start or end, where thinking_start / thinking_end
 * are sent to a client, so the saved duration is the span a live client times.
 * A start while a block is open, or an end with none open, is ignored.
 */
void llm_stream_thinking_began(llm_stream_context_t *ctx);
void llm_stream_thinking_ended(llm_stream_context_t *ctx);

/**
 * @brief The call's reasoning time in milliseconds: the summed length of its closed
 * reasoning blocks (a block a stop or error cut is not counted), clamped to INT_MAX.
 * 0 when there is nothing to report: no reasoning text, or no block closed.
 */
int llm_stream_get_thinking_ms(llm_stream_context_t *ctx);

/**
 * @brief Get the complete accumulated response
 *
 * Returns the full text response accumulated from all chunks.
 * This should be called after the stream is complete.
 *
 * @param ctx Stream context
 * @return Complete response string (caller must free), or NULL on error
 */
char *llm_stream_get_response(llm_stream_context_t *ctx);

/**
 * @brief Check if stream is complete
 *
 * @param ctx Stream context
 * @return 1 if stream has completed, 0 otherwise
 */
int llm_stream_is_complete(llm_stream_context_t *ctx);

/**
 * @brief Whether a stream that returned 200 actually finished
 *
 * A stream that reported an error, or ended without its end marker, was cut
 * off: logged (as @p api), worth a retry if nothing was shown yet
 * (LLM_ERR_TRANSIENT_NETWORK), and told to a WebUI session if something was.
 *
 * @return 0 when it finished, 1 when it was cut off
 */
int llm_stream_check_finished(llm_stream_context_t *ctx, const char *api);

/**
 * @brief Check if stream contains tool calls instead of text
 *
 * @param ctx Stream context
 * @return 1 if tool calls were detected, 0 otherwise
 */
int llm_stream_has_tool_calls(llm_stream_context_t *ctx);

/**
 * @brief Get the tool calls from the stream
 *
 * @param ctx Stream context
 * @return Pointer to tool_call_list_t (do not free), or NULL if no tool calls
 */
const tool_call_list_t *llm_stream_get_tool_calls(llm_stream_context_t *ctx);

/**
 * @brief A chat-completions stream's turn as blocks (llm_turn_blocks.h)
 *
 * OpenRouter reasoning_details (in order), the text, and the tool calls, each
 * with the Gemini signature it came with.  Reasoning and signatures are bound
 * to @p carrier and @p model, so they only ever go back there.
 *
 * @return New blocks (caller owns them), or NULL
 */
struct json_object *llm_stream_chat_blocks(llm_stream_context_t *ctx,
                                           const char *carrier,
                                           const char *model);

/**
 * @brief Create stream context with extended thinking callback
 *
 * Like llm_stream_create() but adds a chunk callback that receives
 * typed chunks (text vs thinking) for extended thinking support.
 *
 * @param llm_type LLM type (LLM_LOCAL or LLM_CLOUD)
 * @param cloud_provider Cloud provider (if LLM_CLOUD)
 * @param callback Function to call for each text chunk (for TTS)
 * @param chunk_callback Function to call with typed chunks (for UI)
 * @param userdata User context pointer passed to callbacks
 * @return Newly allocated stream context, or NULL on error
 */
llm_stream_context_t *llm_stream_create_extended(llm_type_t llm_type,
                                                 cloud_provider_t cloud_provider,
                                                 text_chunk_callback callback,
                                                 llm_chunk_callback chunk_callback,
                                                 void *userdata);

/**
 * @brief Check if stream contains thinking content
 *
 * @param ctx Stream context
 * @return 1 if thinking content was received, 0 otherwise
 */
int llm_stream_has_thinking(llm_stream_context_t *ctx);

/**
 * @brief Get the accumulated thinking content
 *
 * Returns the full thinking content accumulated from all thinking chunks.
 * This should be called after the stream is complete.
 *
 * @param ctx Stream context
 * @return Complete thinking string (caller must free), or NULL if no thinking
 */
char *llm_stream_get_thinking(llm_stream_context_t *ctx);

/**
 * @brief Take a Claude stream's content blocks (in order, exactly as sent)
 *
 * The response as the model produced it: thinking blocks with their own
 * signatures, redacted thinking, text, tool_use.  NULL for non-Claude streams
 * or an empty response.  Caller owns the array.
 */
struct json_object *llm_stream_take_claude_content(llm_stream_context_t *ctx);

/**
 * @brief Get response without allocation (reference to internal buffer)
 *
 * Returns a pointer to the internal response buffer. Caller must NOT free.
 * Valid only while stream context exists.
 *
 * @param ctx Stream context
 * @return Response string (do NOT free), or NULL on error
 */
const char *llm_stream_get_response_ref(llm_stream_context_t *ctx);

/**
 * @brief Get thinking content without allocation (reference to internal buffer)
 *
 * Returns a pointer to the internal thinking buffer. Caller must NOT free.
 * Valid only while stream context exists.
 *
 * @param ctx Stream context
 * @return Thinking string (do NOT free), or NULL if no thinking
 */
const char *llm_stream_get_thinking_ref(llm_stream_context_t *ctx);

/**
 * @brief What a stream had produced when a stop cut it, into @p result
 *
 * Marks @p result stopped, with the reply text streamed so far (never the
 * thinking in its place) and the thinking.  No tool calls: none of them ran.
 * The provider adds the turn's finished blocks.  The call still fails.
 */
void llm_stream_fill_stopped(llm_stream_context_t *ctx, llm_tool_response_t *result);


#endif  // LLM_STREAMING_H
