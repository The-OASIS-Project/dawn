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

#ifndef LLM_CLAUDE_H
#define LLM_CLAUDE_H

#include <json-c/json.h>
#include <stdbool.h>
#include <stddef.h>

#include "llm/llm_cache_monitor.h"
#include "llm/llm_claude_betas.h"

/* Forward declaration for single-shot result type (defined in llm_tools.h) */
struct llm_tool_response;

/*
 * Anthropic Claude API constants.  The default model is LLM_DEFAULT_CLAUDE_MODEL
 * (config/dawn_config.h); what each model can do is in models.toml.
 */

/* Claude API version header value.  OpenRouter's Messages endpoint accepts it but
 * does not pass it to Anthropic (verified 2026-10-22), so behavior new in this
 * version can't be counted on there. */
#define CLAUDE_API_VERSION "2026-10-21"

/* API endpoint path */
#define CLAUDE_MESSAGES_ENDPOINT "/v1/messages"

/**
 * @brief Callback function type for streaming text chunks
 */
typedef void (*llm_claude_text_chunk_callback)(const char *chunk, void *userdata);

/**
 * @brief Claude chat completion (non-streaming)
 *
 * Handles Anthropic Claude API calls with automatic format conversion.
 * Conversation history is provided in OpenAI format and converted internally
 * to Claude's format (images included). Supports prompt caching.
 *
 * @param conversation_history JSON array of messages (OpenAI format - will be converted)
 * @param input_text User input text
 * @param base_url Base URL (should be https://api.anthropic.com)
 * @param api_key Anthropic API key (required)
 * @param model Model name (NULL to use config default)
 * @return Response text (caller must free), or NULL on error
 */
char *llm_claude_chat_completion(struct json_object *conversation_history,
                                 const char *input_text,
                                 const char *base_url,
                                 const char *api_key,
                                 const char *model);

/**
 * @brief Single-shot Claude streaming call (no tool execution or recursion)
 *
 * Makes exactly one HTTP call and returns structured results. Does NOT execute
 * tools, append to history, or recurse. Used by the central tool iteration loop.
 *
 * @param conversation_history JSON array of messages (OpenAI format - converted internally)
 * @param input_text User input text (empty string for follow-up calls)
 * @param base_url API base URL
 * @param api_key Anthropic API key (required)
 * @param model Model name (NULL = use config default)
 * @param chunk_callback Streaming text callback
 * @param callback_userdata User context for callback
 * @param iteration Current iteration (controls tool inclusion and format conversion)
 * @param result Output: structured response (see llm_tools.h llm_tool_response_t)
 * @return 0 on success, non-zero on error (result not populated)
 */
int llm_claude_streaming_single_shot(struct json_object *conversation_history,
                                     const char *input_text,
                                     const char *base_url,
                                     const char *api_key,
                                     const char *model,
                                     llm_claude_text_chunk_callback chunk_callback,
                                     void *callback_userdata,
                                     int iteration,
                                     struct llm_tool_response *result);

/**
 * @brief A request built on one thread and sent from another: its bytes, so
 *        the history it was built from is never touched off its own thread
 */
typedef struct llm_claude_prebuilt {
   char *body;             /**< The serialized request (heap; NULL: none) */
   claude_betas_t betas;   /**< The betas it carries, for its header */
   llm_cache_note_t noted; /**< It as the cache monitor notes it */
} llm_claude_prebuilt_t;

/**
 * @brief The conversation's next request with @p message as its next user
 *        message (llm_claude_next_request, @p effort for its reply), its reply
 *        held to @p max_tokens
 *
 * Built on the calling thread's state (a turn's: its tools, reasoning
 * settings and command context), with the betas and diagnostics the turn's
 * requests carry.
 *
 * @param effort NULL: the conversation's; else the reply's (per-message effort)
 * @param max_tokens The reply's limit, thinking included (0: the turn's)
 * @param out Filled when it returns true (free out->body)
 * @return false on error, or when the request can't take @p effort
 */
bool llm_claude_prebuild(struct json_object *history,
                         const char *message,
                         const char *effort,
                         int max_tokens,
                         const char *base_url,
                         const char *api_key,
                         const char *model,
                         llm_claude_prebuilt_t *out);

/**
 * @brief Send @p request (not streamed) and take its reply's text
 *
 * Its usage is recorded on the calling thread's tag; its output and thinking
 * tokens are logged.  Sent once: a beta the API rejects is not retried.
 *
 * @param timeout_ms The transfer's limit (0: the call's effective timeout)
 * @return The text (caller frees), or NULL when the call failed or the reply
 *         was refused, called a tool, stopped short or said nothing
 */
char *llm_claude_send_prebuilt(const llm_claude_prebuilt_t *request,
                               const char *base_url,
                               const char *api_key,
                               int timeout_ms);

#endif  // LLM_CLAUDE_H
