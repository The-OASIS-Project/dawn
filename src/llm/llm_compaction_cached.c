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
 * A compaction's leaf summary made on the conversation's own cached prompt
 * (llm_compaction_cached.h).
 */

#include "llm/llm_compaction_cached.h"

#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#include "config/dawn_config.h"
#include "llm/llm_cache_monitor.h"
#include "llm/llm_capabilities.h"
#include "llm/llm_claude_route.h"
#include "llm/llm_context.h"
#include "llm/llm_interface.h"
#include "llm/llm_rate_limit.h"
#include "llm/llm_selection.h"
#include "llm/llm_tools.h"
#include "logging.h"
#include "prompts.h"

/* The summary's reply: at low effort (the conversation's own, xhigh say, would
 * think at length for what is bookkeeping), held to the summary's words in
 * tokens (LLM_COMPACTION_CHARS_PER_WORD chars a word, 4 a token, as the
 * mechanical summary counts them) plus room for the thinking low effort does.
 * A reply that runs out of room stops short and the summary is made apart.
 * Sent within [network] summarization_timeout_ms, as every summary is: a few
 * thousand tokens take well under its 3 minutes. */
#define CACHED_EFFORT "low"
#define CACHED_THINKING_HEADROOM_TOKENS 4096

static const char *endpoint_of(const llm_resolved_config_t *r) {
   return r->endpoint && r->endpoint[0] ? r->endpoint : llm_cloud_url(r->cloud_provider);
}

/* @p config resolved, when a leaf may be made on its conversation's cached prompt. */
static bool applies_resolved(const session_llm_config_t *config, llm_resolved_config_t *out) {
   return g_config.llm.compact_use_session && config && llm_resolve_config(config, out) == 0 &&
          out->type == LLM_CLOUD && out->cloud_provider == CLOUD_PROVIDER_CLAUDE &&
          llm_claude_route(endpoint_of(out)).first_party &&
          llm_model_effort_per_message(
              out->model && out->model[0] ? out->model : llm_get_default_claude_model());
}

bool llm_compaction_cached_applies(const session_llm_config_t *config) {
   llm_resolved_config_t resolved;
   return applies_resolved(config, &resolved);
}

bool llm_compaction_cached_request(session_t *session,
                                   struct json_object *hist,
                                   int kept_at,
                                   struct json_object *range,
                                   const session_llm_config_t *config,
                                   bool on_turn,
                                   llm_claude_prebuilt_t *out) {
   memset(out, 0, sizeof(*out));
   llm_resolved_config_t resolved;
   char quote[LLM_COMPACTION_QUOTE_MAX];
   if (!session || !applies_resolved(config, &resolved) ||
       !llm_compaction_kept_quote(hist, kept_at, quote, sizeof(quote))) {
      return false;
   }
   /* The cheap check first: a conversation whose last call is past the cache's
    * life (or rewrote its history) builds nothing. */
   const uint32_t session_id = session->session_id;
   const int64_t conv = atomic_load(&session->stream_conversation_id);
   if (!llm_cache_monitor_warm(session_id, conv, NULL)) {
      OLOG_INFO("llm_compaction: the conversation's cache isn't warm; its summary is made apart");
      return false;
   }
   const int words = llm_compaction_leaf_words(range);
   char instruction[sizeof(COMPACTION_PROMPT_CACHED) + LLM_COMPACTION_QUOTE_MAX + 16];
   snprintf(instruction, sizeof(instruction), COMPACTION_PROMPT_CACHED, words, quote);
   const int max_tokens = words * LLM_COMPACTION_CHARS_PER_WORD / 4 +
                          CACHED_THINKING_HEADROOM_TOKENS;

   /* At a turn's seam, before its tool loop: the state its calls will run on.
    * Cleared after, as the tool loop leaves it (nothing was set before it). */
   session_t *outer = session_get_command_context();
   if (!on_turn) {
      llm_tools_set_current_config(&resolved);
      session_set_command_context(session);
   }
   bool built = llm_claude_prebuild(hist, instruction, CACHED_EFFORT, max_tokens,
                                    endpoint_of(&resolved), resolved.api_key, resolved.model, out);
   if (!on_turn) {
      llm_tools_set_current_config(NULL);
      session_set_command_context(outer);
   }
   /* Then the request itself: the same model, tools, system text and thinking
    * as the conversation's last call. */
   if (built && !llm_cache_monitor_warm(session_id, conv, &out->noted)) {
      OLOG_INFO("llm_compaction: the summary's request wouldn't read the conversation's cache "
                "(its tools, system or thinking changed); made apart");
      free(out->body);
      out->body = NULL;
      built = false;
   }
   return built;
}

char *llm_compaction_cached_summary(const llm_claude_prebuilt_t *request,
                                    int kept_tokens,
                                    int window_tokens,
                                    const llm_compaction_calibration_t *cal,
                                    const char *tag,
                                    const session_llm_config_t *config,
                                    bool *over) {
   *over = false;
   llm_resolved_config_t resolved;
   if (!request || !request->body || !config || llm_resolve_config(config, &resolved) != 0 ||
       llm_rate_limit_wait()) {
      return NULL;
   }
   /* On no session's behalf, as every summary is (llm_context.c). */
   session_t *outer = session_get_command_context();
   session_set_command_context(NULL);
   const int kind_prev = llm_cache_monitor_push_kind(LLM_CALL_COMPACTION_CACHED);
   char *reply = llm_claude_send_prebuilt(request, endpoint_of(&resolved), resolved.api_key,
                                          g_config.network.summarization_timeout_ms);
   llm_cache_monitor_pop_kind(kind_prev);
   session_set_command_context(outer);
   const int target = llm_compaction_estimate_budget(
       cal, llm_compaction_target_tokens(window_tokens, llm_context_hard_threshold()));
   char *summary = llm_compaction_leaf_taken(reply, kept_tokens, target, tag, over);
   if (!summary) {
      OLOG_INFO("llm_compaction: no summary on the conversation's request; made apart%s",
                *over ? " from L2" : "");
   }
   return summary;
}
