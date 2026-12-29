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
 * A compaction's leaf summary made on the conversation's own cached prompt.
 *
 * On Claude's own API, with compact_use_session, on a model that takes a
 * per-message effort change, the summary request is the conversation's next
 * request, as the next turn would send it up to the conversation breakpoint,
 * then an effort-only system message lowering the reply's effort to low, then
 * the summarize instruction as its next user message: the same tools, system,
 * tool_choice, thinking and top-level effort (changing any of them misses
 * Anthropic's message cache; messages added at the end keep it), its reply
 * held to the summary's size.  It is built on the turn's thread, where the
 * thread's state is the turn's, and sent from the compaction worker as bytes.
 * Used only while the cache is warm; anything else, or any failure, and the
 * summary is made the usual way (llm_context_summarize).
 */

#ifndef LLM_COMPACTION_CACHED_H
#define LLM_COMPACTION_CACHED_H

#include <json-c/json.h>
#include <stdbool.h>

#include "core/session_manager.h"
#include "llm/llm_claude.h"
#include "llm/llm_compaction.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Whether a leaf may be made on the conversation's cached prompt with
 *        @p config's model: compact_use_session, Claude's own API (its explicit
 *        cache and the effort beta), and a model that takes a per-message
 *        effort change (models.toml [effort_per_message])
 */
bool llm_compaction_cached_applies(const session_llm_config_t *config);

/**
 * @brief On the turn's thread, no lock held: the request a leaf summary of
 *        @p range is made with on the conversation's cached prompt
 *
 * Only while the conversation's cache is warm (llm_cache_monitor_warm: by
 * its last call's time first, then by the request built): the next request
 * of @p hist (llm_claude_prebuild) at low effort, its instruction
 * (COMPACTION_PROMPT_CACHED) naming the first kept message, @p hist's
 * message @p kept_at, by its opening words (llm_compaction_kept_quote), and
 * L1's word budget for @p range, its reply held to that budget and room for
 * low-effort thinking.
 *
 * @param config The summarizer's model (the session's, or the one it switched from)
 * @param on_turn The calling thread is in the state the turn ran on (at its
 *        end, llm_turn_compaction_run); false at a turn's seam, where
 *        @p config's is set for the build
 * @param out Filled when it returns true (free out->body)
 * @return false when it doesn't apply (llm_compaction_cached_applies), the
 *         kept message can't be quoted, the cache is cold, the request's
 *         thinking isn't adaptive, or on error
 */
bool llm_compaction_cached_request(session_t *session,
                                   struct json_object *hist,
                                   int kept_at,
                                   struct json_object *range,
                                   const session_llm_config_t *config,
                                   bool on_turn,
                                   llm_claude_prebuilt_t *out);

/**
 * @brief Send @p request (llm_compaction_cached_request) on no session's
 *        behalf and take its reply as an L1 summary
 *        (llm_compaction_leaf_taken: neutralized, @p tag masked, kept only if
 *        it fits as llm_context_summarize's L1 would)
 * @param kept_tokens What the history keeps beside the summary
 * @param window_tokens The window the compacted history must fit
 * @param cal How that model reads the conversation (NULL: the plain estimate)
 * @param over Set when it made a summary that wouldn't fit (the ladder goes on
 *        from L2)
 * @return The summary (heap), or NULL: the call failed, was refused, called a
 *         tool, said nothing, or wouldn't fit
 */
char *llm_compaction_cached_summary(const llm_claude_prebuilt_t *request,
                                    int kept_tokens,
                                    int window_tokens,
                                    const llm_compaction_calibration_t *cal,
                                    const char *tag,
                                    const session_llm_config_t *config,
                                    bool *over);

#ifdef __cplusplus
}
#endif

#endif /* LLM_COMPACTION_CACHED_H */
