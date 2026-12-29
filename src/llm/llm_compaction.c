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
 * The compaction core (llm_compaction.h): sizes, the mechanical summary, and
 * the escalation from an LLM summary to a mechanical one.
 */

#include "llm/llm_compaction.h"

#include <ctype.h>
#include <json-c/json.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/random.h>
#include <sys/types.h>

#include "llm/llm_context_text.h"
#include "llm/llm_history_kind.h"
#include "llm/llm_turn_blocks.h"
#include "logging.h"
#include "prompts.h"
#include "utils/string_utils.h"

int llm_compaction_summary_words(int input_tokens) {
   const int words = input_tokens / LLM_COMPACTION_TOKENS_PER_WORD;
   if (words < LLM_COMPACTION_SUMMARY_WORDS_MIN) {
      return LLM_COMPACTION_SUMMARY_WORDS_MIN;
   }
   return words > LLM_COMPACTION_SUMMARY_WORDS_MAX ? LLM_COMPACTION_SUMMARY_WORDS_MAX : words;
}

int llm_compaction_condensed_words(int input_tokens) {
   const int words = (int)((int64_t)input_tokens * LLM_COMPACTION_CHARS_PER_TOKEN /
                           LLM_COMPACTION_CHARS_PER_WORD / LLM_SUMMARY_CONDENSE_DIVISOR);
   if (words < LLM_COMPACTION_SUMMARY_WORDS_MIN) {
      return LLM_COMPACTION_SUMMARY_WORDS_MIN;
   }
   return words > LLM_COMPACTION_SUMMARY_WORDS_MAX ? LLM_COMPACTION_SUMMARY_WORDS_MAX : words;
}

int llm_compaction_level_words(llm_compaction_level_t level, int input_tokens) {
   const int words = llm_compaction_summary_words(input_tokens);
   return level == LLM_COMPACT_NORMAL ? words : words / 2;
}

int llm_compaction_target_tokens(int context_size, float threshold) {
   if (threshold < 0.25f)
      threshold = 0.25f;
   float target_ratio = threshold - 0.20f;
   float floor_ratio = 0.30f;
   if (target_ratio < floor_ratio)
      target_ratio = floor_ratio;
   return (int)(context_size * target_ratio);
}

/* A string's length, as json-c keeps it (no scan); 0 for anything else. */
static size_t str_len(struct json_object *obj) {
   return json_object_is_type(obj, json_type_string) ? (size_t)json_object_get_string_len(obj) : 0;
}

/* An image part ("image_url", or a Claude "image"). */
static bool is_image_part(struct json_object *part) {
   struct json_object *type_obj = NULL;
   if (!json_object_object_get_ex(part, "type", &type_obj)) {
      return false;
   }
   const char *type = json_object_get_string(type_obj);
   return type && (strcmp(type, "image_url") == 0 || strcmp(type, "image") == 0);
}

/* llm_compaction_estimate_range(), with or without the reasoning turns replay. */
static int estimate_range(struct json_object *history,
                          int start_idx,
                          int end_idx,
                          bool with_reasoning) {
   if (!history || !json_object_is_type(history, json_type_array))
      return 0;

   if (start_idx < 0)
      start_idx = 0;
   int len = json_object_array_length(history);
   if (end_idx > len)
      end_idx = len;
   if (start_idx >= end_idx)
      return 0;

   size_t total_chars = 0;

   for (int i = start_idx; i < end_idx; i++) {
      struct json_object *msg = json_object_array_get_idx(history, i);
      struct json_object *content_obj = NULL;

      /* Reasoning a turn replays (a Claude answer's thinking) counts toward
       * the next request's context too. */
      if (with_reasoning) {
         total_chars += llm_turn_message_reasoning_chars(msg);
      }

      if (json_object_object_get_ex(msg, "content", &content_obj)) {
         if (json_object_is_type(content_obj, json_type_string)) {
            total_chars += str_len(content_obj);
         } else if (json_object_is_type(content_obj, json_type_array)) {
            int content_len = json_object_array_length(content_obj);
            for (int j = 0; j < content_len; j++) {
               struct json_object *part = json_object_array_get_idx(content_obj, j);
               struct json_object *text_obj = NULL;
               if (json_object_object_get_ex(part, "text", &text_obj)) {
                  total_chars += str_len(text_obj);
               }
               /* Claude tool_result blocks carry their (often huge) payload in
                * "content", not "text".  Without this, a large tool result reads
                * as ~0 tokens, slips past the compaction guard, and the next
                * request overflows the model window -> provider HTTP 400.  The
                * payload is a plain string or a nested block array. */
               struct json_object *pcontent = NULL;
               if (json_object_object_get_ex(part, "content", &pcontent)) {
                  if (json_object_is_type(pcontent, json_type_string)) {
                     total_chars += str_len(pcontent);
                  } else if (json_object_is_type(pcontent, json_type_array)) {
                     int pclen = json_object_array_length(pcontent);
                     for (int k = 0; k < pclen; k++) {
                        struct json_object *blk = json_object_array_get_idx(pcontent, k);
                        struct json_object *btext = NULL;
                        if (json_object_object_get_ex(blk, "text", &btext)) {
                           total_chars += str_len(btext);
                        }
                        /* An image a tool returned, inside its result. */
                        if (is_image_part(blk)) {
                           total_chars += LLM_COMPACTION_IMAGE_ESTIMATE_CHARS;
                        }
                     }
                  }
               }
               if (is_image_part(part)) {
                  total_chars += LLM_COMPACTION_IMAGE_ESTIMATE_CHARS;
               }
            }
         }
      }
      total_chars += LLM_COMPACTION_MESSAGE_CHARS;
   }

   size_t tokens = total_chars / LLM_COMPACTION_CHARS_PER_TOKEN;
   return (tokens > (size_t)INT_MAX) ? INT_MAX : (int)tokens;
}

int llm_compaction_estimate_range(struct json_object *history, int start_idx, int end_idx) {
   return estimate_range(history, start_idx, end_idx, true);
}


#define COMPACT_DET_MAX_MSGS 200
#define COMPACT_DET_SNIPPET 80

char *llm_compaction_deterministic(struct json_object *to_summarize, int token_budget) {
   const int buf_size = (token_budget > 0 ? token_budget : 0) * LLM_COMPACTION_CHARS_PER_TOKEN +
                        128;
   char *buf = malloc((size_t)buf_size);
   if (!buf)
      return NULL;

   int offset = 0;
   int written = snprintf(buf, buf_size, "[Conversation summary (truncated)]\n");
   if (written > 0)
      offset = written;

   int msg_count = json_object_array_length(to_summarize);
   int processed = 0;

   for (int i = 0; i < msg_count && processed < COMPACT_DET_MAX_MSGS; i++) {
      int remaining = buf_size - offset - 1;
      if (remaining < 40)
         break;

      struct json_object *msg = json_object_array_get_idx(to_summarize, i);
      struct json_object *role_obj = NULL;
      const char *role = "unknown";
      if (json_object_object_get_ex(msg, "role", &role_obj))
         role = json_object_get_string(role_obj);

      struct json_object *content_obj = NULL;
      const char *content = NULL;
      char array_content_buf[COMPACT_DET_SNIPPET + 32];
      if (json_object_object_get_ex(msg, "content", &content_obj)) {
         if (json_object_is_type(content_obj, json_type_string)) {
            content = json_object_get_string(content_obj);
         } else if (json_object_is_type(content_obj, json_type_array)) {
            /* Multi-part content (tool_result / vision) — pull a short text
             * snippet if present and note when an image was attached, so the
             * summary doesn't silently drop all trace of what happened here
             * (e.g. a persisted `viewing` tool capture, see
             * llm_tools_add_results_openai/claude). */
            const char *text_part = NULL;
            bool has_image = false;
            int clen = json_object_array_length(content_obj);
            for (int j = 0; j < clen; j++) {
               struct json_object *part = json_object_array_get_idx(content_obj, j);
               struct json_object *type_obj = NULL;
               /* DAWN's request context (its frames) isn't what was said:
                * the question's own words are. */
               if (!part || llm_history_kind_of(part) != MESSAGE_KIND_NONE ||
                   !json_object_object_get_ex(part, "type", &type_obj))
                  continue;
               const char *ptype = json_object_get_string(type_obj);
               if (!text_part && ptype && strcmp(ptype, "text") == 0) {
                  struct json_object *text_obj = NULL;
                  if (json_object_object_get_ex(part, "text", &text_obj))
                     text_part = json_object_get_string(text_obj);
               } else if (ptype &&
                          (strcmp(ptype, "image_url") == 0 || strcmp(ptype, "image") == 0)) {
                  has_image = true;
               }
            }
            if (has_image || text_part) {
               snprintf(array_content_buf, sizeof(array_content_buf), "%s%s",
                        has_image ? "[image] " : "", text_part ? text_part : "");
               content = array_content_buf;
            }
         }
      }
      if (!content || content[0] == '\0')
         continue;

      int snippet_len = COMPACT_DET_SNIPPET;
      int content_len = (int)strlen(content);
      if (snippet_len > content_len)
         snippet_len = content_len;
      /* Never inside a UTF-8 character: a provider refuses a request that has half of one. */
      while (snippet_len > 0 && snippet_len < content_len &&
             ((unsigned char)content[snippet_len] & 0xC0) == 0x80)
         snippet_len--;

      /* A stop is said on the role: the snippet is cut long before a note at the
       * reply's end.  A question that got no reply has its note after the snippet. */
      const char *failed = llm_history_failed_note(llm_history_failed_reason(msg), false);
      written = snprintf(buf + offset, remaining, "- %s%s: %.*s%s%s%s\n", role,
                         llm_history_is_stopped(msg) ? " (stopped by the user)" : "", snippet_len,
                         content, (content_len > snippet_len) ? "..." : "", failed ? " " : "",
                         failed ? failed : "");
      if (written >= remaining) {
         buf[offset] = '\0';
         break;
      }
      offset += written;
      processed++;
   }

   return buf;
}

/* The prompt's fenced blocks: an earlier-summaries pair and a conversation
 * pair of delimiter lines, each its words and nonce. */
#define COMPACTION_DELIMITERS 4
#define COMPACTION_DELIMITER_CHARS 40

char *llm_compaction_prompt(struct json_object *clean,
                            const char *context,
                            llm_compaction_level_t level,
                            int words) {
   const char *json_str = json_object_to_json_string(clean);
   unsigned char nonce_bytes[8];
   char nonce[2 * sizeof(nonce_bytes) + 1];
   if (!json_str ||
       getrandom(nonce_bytes, sizeof(nonce_bytes), 0) != (ssize_t)sizeof(nonce_bytes)) {
      return NULL;
   }
   for (size_t i = 0; i < sizeof(nonce_bytes); i++) {
      snprintf(nonce + 2 * i, 3, "%02x", nonce_bytes[i]);
   }
   /* In the words the core gave it (an aggressive one has half a normal's). */
   char prefix[sizeof(COMPACTION_PROMPT_L1) + sizeof(COMPACTION_PROMPT_L2) + 16];
   if (level == LLM_COMPACT_AGGRESSIVE) {
      snprintf(prefix, sizeof(prefix), COMPACTION_PROMPT_L2, words);
   } else {
      snprintf(prefix, sizeof(prefix), COMPACTION_PROMPT_L1, words);
   }
   const bool earlier = context && *context;
   const size_t len = strlen(prefix) + (earlier ? strlen(context) : 0) + strlen(json_str) +
                      COMPACTION_DELIMITERS * (sizeof(nonce) + COMPACTION_DELIMITER_CHARS) + 1;
   char *prompt = malloc(len);
   if (!prompt) {
      return NULL;
   }
   int off = snprintf(prompt, len, "%s", prefix);
   if (earlier) {
      off += snprintf(prompt + off, len - (size_t)off,
                      "---BEGIN-EARLIER-SUMMARIES-%s---\n%s\n---END-EARLIER-SUMMARIES-%s---\n\n",
                      nonce, context, nonce);
   }
   snprintf(prompt + off, len - (size_t)off,
            "---BEGIN-CONVERSATION-%s---\n%s\n---END-CONVERSATION-%s---", nonce, json_str, nonce);
   return prompt;
}

/* A summary just made, taken: written from history that holds untrusted text,
 * so what imitates DAWN's framing or carries @p tag doesn't pass into the
 * summary it replays; capped here, once (what is stored is what was sent). */
static char *made_safe(char *summary, const char *tag) {
   summary = llm_context_mask_tag(llm_context_neutralize_owned(summary), tag);
   if (summary && strlen(summary) > LLM_COMPACTION_SUMMARY_MAX) {
      summary[LLM_COMPACTION_SUMMARY_MAX] = '\0';
      utf8_trim_incomplete(summary);
   }
   return summary;
}

/* A summary's tokens in the history: its text, the CONVERSATION SUMMARY
 * framing around it and its message. */
static int summary_estimate(const char *summary) {
   return ((int)strlen(summary) + LLM_COMPACTION_SUMMARY_FRAME_CHARS +
           LLM_COMPACTION_MESSAGE_CHARS) /
          LLM_COMPACTION_CHARS_PER_TOKEN;
}

int llm_compaction_leaf_words(struct json_object *range) {
   const int len = json_object_is_type(range, json_type_array)
                       ? (int)json_object_array_length(range)
                       : 0;
   return llm_compaction_level_words(LLM_COMPACT_NORMAL, estimate_range(range, 0, len, false));
}

char *llm_compaction_leaf_taken(char *reply,
                                int kept_tokens,
                                int target_tokens,
                                const char *tag,
                                bool *over) {
   *over = false;
   char *summary = reply ? made_safe(reply, tag) : NULL;
   if (!summary) {
      return NULL;
   }
   const int total = kept_tokens + summary_estimate(summary);
   OLOG_INFO("llm_compaction: L1 summary (cached): ~%d tokens, total ~%d (target %d)",
             summary_estimate(summary), total, target_tokens);
   if (total <= target_tokens || kept_tokens >= target_tokens) {
      return summary;
   }
   free(summary);
   *over = true;
   return NULL;
}

/* How much of a message the instruction quotes. */
#define QUOTE_WORDS 12

/* The opening words of @p text into @p out: up to QUOTE_WORDS, white space
 * as single spaces, "..." when cut ("" when none fit). */
static void opening_words(const char *text, char *out, size_t out_len) {
   size_t off = 0;
   out[0] = '\0';
   const char *p = text;
   for (int n = 0; n < QUOTE_WORDS; n++) {
      while (*p && isspace((unsigned char)*p)) {
         p++;
      }
      const char *word = p;
      while (*p && !isspace((unsigned char)*p)) {
         p++;
      }
      const size_t len = (size_t)(p - word);
      /* Room for a space before it and "..." after. */
      if (len == 0 || off + len + 5 > out_len) {
         break;
      }
      if (off > 0) {
         out[off++] = ' ';
      }
      memcpy(out + off, word, len);
      off += len;
      out[off] = '\0';
   }
   while (*p && isspace((unsigned char)*p)) {
      p++;
   }
   if (off > 0 && *p) {
      memcpy(out + off, "...", 4);
   }
}

/* Whether @p c continues a word: an ASCII letter or digit, or any byte of a
 * UTF-8 sequence. */
static bool word_byte(char c) {
   const unsigned char u = (unsigned char)c;
   return u >= 0x80 || isalnum(u);
}

bool llm_compaction_kept_quote(struct json_object *hist, int kept_at, char *out, size_t out_len) {
   out[0] = '\0';
   const int len = json_object_is_type(hist, json_type_array) ? (int)json_object_array_length(hist)
                                                              : 0;
   struct json_object *kept = kept_at >= 0 && kept_at < len
                                  ? json_object_array_get_idx(hist, (size_t)kept_at)
                                  : NULL;
   /* The user's own words: an envelope's are someone else's, and outside text
    * never shares a message with DAWN's. */
   const char *words = kept && llm_history_is_question(kept) &&
                               llm_history_kind_of(kept) == MESSAGE_KIND_NONE
                           ? llm_history_question_text(kept)
                           : NULL;
   opening_words(words ? words : "", out, out_len);
   if (!out[0]) {
      return false;
   }
   /* The words without the "..." of a cut: another question that opens with
    * them (a repeated "Thanks") would leave the model two places to stop. */
   size_t stem = strlen(out);
   if (stem > 3 && strcmp(out + stem - 3, "...") == 0) {
      stem -= 3;
   }
   /* Compared as words: trailing punctuation off ("Yes!" is "Yes"), and a
    * match ends where a word does (any byte not a letter or digit; a UTF-8
    * byte counts as part of a word). */
   while (stem > 0 && !word_byte(out[stem - 1])) {
      stem--;
   }
   if (stem == 0) {
      out[0] = '\0';
      return false;
   }
   char other[LLM_COMPACTION_QUOTE_MAX];
   for (int i = 0; i < len; i++) {
      struct json_object *msg = json_object_array_get_idx(hist, (size_t)i);
      const char *text = i != kept_at && llm_history_is_question(msg)
                             ? llm_history_question_text(msg)
                             : NULL;
      if (!text) {
         continue;
      }
      opening_words(text, other, sizeof(other));
      if (strncasecmp(other, out, stem) == 0 && !word_byte(other[stem])) {
         OLOG_INFO("llm_compaction: the first kept question opens as another does; not quoted");
         out[0] = '\0';
         return false;
      }
   }
   return true;
}

char *llm_compaction_summarize(struct json_object *to_summarize,
                               const char *context,
                               int kept_tokens,
                               int target_tokens,
                               const char *tag,
                               llm_compaction_summarize_fn summarize,
                               void *ctx,
                               const atomic_bool *cancel,
                               llm_compaction_level_t *level_out) {
   /* A reply the user stopped reads as cut off, not as a whole answer, and a
    * question that got no reply as unanswered, at every level. */
   struct json_object *marked = llm_history_stopped_marked(to_summarize);
   if (!marked) {
      OLOG_ERROR("llm_compaction: out of memory marking stopped and failed turns; not "
                 "summarizing");
      return NULL;
   }
   to_summarize = marked;

   /* The range's own size, for the size gate below and the word budget. */
   const int len = (int)json_object_array_length(to_summarize);
   const int input_tokens = llm_compaction_estimate_range(to_summarize, 0, len);
   const int text_tokens = estimate_range(to_summarize, 0, len, false);

   char *summary = NULL;
   llm_compaction_level_t level = level_out ? *level_out : LLM_COMPACT_NORMAL;
   for (; level <= LLM_COMPACT_MAX_LEVEL; level++) {
      free(summary);
      summary = NULL;

      /* Sized to the range's text: reasoning never reaches the summarizer. */
      const int words = llm_compaction_level_words(level, text_tokens);
      if (level == LLM_COMPACT_DETERMINISTIC) {
         summary = llm_compaction_deterministic(
             to_summarize, words * LLM_COMPACTION_CHARS_PER_WORD / LLM_COMPACTION_CHARS_PER_TOKEN);
      } else if (summarize) {
         summary = summarize(to_summarize, context, level, words, ctx);
      }
      summary = summary ? made_safe(summary, tag) : NULL;

      if (!summary && cancel && atomic_load(cancel)) {
         OLOG_INFO("llm_compaction: summary cancelled");
         json_object_put(marked);
         return NULL;
      }
      if (!summary) {
         if (level < LLM_COMPACT_MAX_LEVEL) {
            OLOG_WARNING("llm_compaction: L%d summary failed, escalating to L%d", level + 1,
                         level + 2);
            continue;
         }
         OLOG_ERROR("llm_compaction: All compaction levels failed");
         json_object_put(marked);
         return NULL;
      }

      const int summary_tokens = summary_estimate(summary);
      int estimated_total = kept_tokens + summary_tokens;

      OLOG_INFO("llm_compaction: L%d summary: ~%d tokens, total ~%d (target %d)", level + 1,
                summary_tokens, estimated_total, target_tokens);

      if (estimated_total <= target_tokens)
         break;

      /* What is kept is past the target on its own: no shorter summary fits. */
      if (kept_tokens >= target_tokens) {
         OLOG_WARNING("llm_compaction: what is kept (%d tokens) exceeds the target (%d) on its "
                      "own; the L%d summary is kept",
                      kept_tokens, target_tokens, level + 1);
         break;
      }

      /* L3 is the guaranteed floor — always accept its result */
      if (level == LLM_COMPACT_DETERMINISTIC) {
         OLOG_WARNING("llm_compaction: L3 result (%d tokens) still exceeds target (%d), "
                      "accepting as best effort",
                      estimated_total, target_tokens);
         break;
      }

      /* Size-gate: if summary is longer than the input, LLM isn't cooperating */
      if (level == LLM_COMPACT_NORMAL && summary_tokens > input_tokens) {
         OLOG_WARNING("llm_compaction: L1 summary (%d tokens) exceeds input (%d tokens), "
                      "skipping L2 — model not following instructions",
                      summary_tokens, input_tokens);
         level = LLM_COMPACT_AGGRESSIVE; /* Loop increment brings us to DETERMINISTIC */
         continue;
      }

      OLOG_WARNING("llm_compaction: L%d result (%d tokens) exceeds target (%d), escalating",
                   level + 1, estimated_total, target_tokens);
   }
   if (level_out) {
      *level_out = level;
   }
   json_object_put(marked);
   return summary;
}

char *llm_compaction_summarize_texts(struct json_object *texts,
                                     const char *context,
                                     const char *tag,
                                     llm_compaction_summarize_fn summarize,
                                     void *ctx) {
   const int len = texts ? (int)json_object_array_length(texts) : 0;
   const int words = llm_compaction_condensed_words(estimate_range(texts, 0, len, false));
   char *summary = summarize && len > 0 ? summarize(texts, context, LLM_COMPACT_NORMAL, words, ctx)
                                        : NULL;
   return summary ? made_safe(summary, tag) : NULL;
}

int llm_compaction_stack_budget(int window) {
   const int floor = LLM_SUMMARY_STACK_MIN_LEAVES * LLM_COMPACTION_SUMMARY_WORDS_MAX *
                     LLM_COMPACTION_CHARS_PER_WORD / LLM_COMPACTION_CHARS_PER_TOKEN;
   const int share = window > 0 ? (int)((float)window * LLM_SUMMARY_STACK_FRACTION) : 0;
   return share > floor ? share : floor;
}

int llm_compaction_stack_tokens(const llm_summary_entry_t *stack, int n) {
   int tokens = 0;
   for (int i = 0; i < n; i++) {
      tokens += (int)((strlen(stack[i].text ? stack[i].text : "") + LLM_COMPACTION_MESSAGE_CHARS) /
                      LLM_COMPACTION_CHARS_PER_TOKEN);
   }
   return tokens;
}

int llm_compaction_fanin_at(const llm_summary_entry_t *stack, int n) {
   int best = -1;
   for (int i = 0; i + LLM_SUMMARY_FANIN <= n; i++) {
      bool run = true;
      for (int j = 1; j < LLM_SUMMARY_FANIN && run; j++) {
         run = stack[i + j].depth == stack[i].depth;
      }
      if (run && (best < 0 || stack[i].depth < stack[best].depth)) {
         best = i;
      }
   }
   return best;
}

void llm_condensed_free(llm_condensed_t *nodes, int n) {
   for (int i = 0; nodes && i < n; i++) {
      free(nodes[i].text);
   }
   free(nodes);
}

/* What condensing entries [@p at, @p at + LLM_SUMMARY_FANIN) of @p stack
 * reads: their texts, one per message (NULL when out of memory), and the
 * entries before them joined as its context (NULL: none, or out of memory,
 * *@p ok false). */
static struct json_object *fanin_input(const llm_summary_entry_t *stack,
                                       int at,
                                       char **context_out,
                                       bool *ok) {
   struct json_object *texts = json_object_new_array();
   for (int i = at; texts && i < at + LLM_SUMMARY_FANIN; i++) {
      struct json_object *msg = json_object_new_object();
      if (!msg || json_object_array_add(texts, msg) != 0) {
         json_object_put(msg);
         json_object_put(texts);
         texts = NULL;
         break;
      }
      json_object_object_add(msg, "role", json_object_new_string("summary"));
      json_object_object_add(msg, "content", json_object_new_string(stack[i].text));
   }
   const char **before = at > 0 ? calloc((size_t)at, sizeof(*before)) : NULL;
   for (int i = 0; before && i < at; i++) {
      before[i] = stack[i].text;
   }
   *context_out = before ? llm_history_summary_stack(before, at) : NULL;
   free(before);
   *ok = texts && (at == 0 || *context_out);
   return texts;
}

int llm_compaction_condense(llm_summary_entry_t *stack,
                            int *n,
                            int window,
                            llm_condense_fn fn,
                            void *ctx,
                            llm_condensed_t *out) {
   const int budget = llm_compaction_stack_budget(window);
   int made = 0;
   while (llm_compaction_stack_tokens(stack, *n) > budget) {
      const int at = llm_compaction_fanin_at(stack, *n);
      if (at < 0) {
         break;
      }
      const llm_summary_entry_t *last = &stack[at + LLM_SUMMARY_FANIN - 1];
      llm_condensed_t node = { .at = at,
                               .first = stack[at].first,
                               .last = last->last,
                               .from = stack[at].from,
                               .until = last->until };
      for (int i = at; i < at + LLM_SUMMARY_FANIN; i++) {
         node.depth = stack[i].depth + 1 > node.depth ? stack[i].depth + 1 : node.depth;
      }
      char *context = NULL;
      bool ok = false;
      struct json_object *texts = fanin_input(stack, at, &context, &ok);
      node.text = ok ? fn(texts, context, &node, ctx) : NULL;
      json_object_put(texts);
      free(context);
      if (!node.text) {
         OLOG_WARNING("llm_compaction: condensing %d summaries failed; the stack stays over its "
                      "budget (%d tokens) until the next compaction",
                      LLM_SUMMARY_FANIN, budget);
         break;
      }
      OLOG_INFO("llm_compaction: %d summaries condensed into one at depth %d", LLM_SUMMARY_FANIN,
                node.depth);
      out[made++] = node;
      stack[at] = (llm_summary_entry_t){ .text = node.text,
                                         .depth = node.depth,
                                         .first = node.first,
                                         .last = node.last,
                                         .from = node.from,
                                         .until = node.until };
      memmove(&stack[at + 1], &stack[at + LLM_SUMMARY_FANIN],
              (size_t)(*n - at - LLM_SUMMARY_FANIN) * sizeof(*stack));
      *n -= LLM_SUMMARY_FANIN - 1;
   }
   return made;
}

float llm_compaction_factor_update(float factor, int samples, int d_prompt, int d_estimate) {
   if (d_estimate < LLM_COMPACTION_FACTOR_MIN_GROWTH || d_prompt <= 0) {
      return factor;
   }
   float sample = (float)d_prompt / (float)d_estimate;
   if (sample < LLM_COMPACTION_FACTOR_MIN) {
      sample = LLM_COMPACTION_FACTOR_MIN;
   } else if (sample > LLM_COMPACTION_FACTOR_MAX) {
      sample = LLM_COMPACTION_FACTOR_MAX;
   }
   if (samples <= 0) {
      return sample;
   }
   return factor + LLM_COMPACTION_FACTOR_WEIGHT * (sample - factor);
}

static bool usable(const llm_compaction_calibration_t *cal) {
   return cal && cal->known && cal->last_prompt > 0 && cal->last_factor > 0.0f &&
          cal->factor > 0.0f;
}

/* The line a request's size is read on (usable @p cal): through the last
 * measured request, rescaled to this model.  Its fixed part is what that
 * request held beyond its history at the density.  The density is a rate of
 * growth and can run above the history's average reading; then that request's
 * history alone would outweigh it (a fixed part below zero), and the line runs
 * through no history at no tokens and the measured request instead, so it still
 * meets the one count that is known. */
static void calibration_line(const llm_compaction_calibration_t *cal, float *fixed, float *slope) {
   const float rescale = cal->factor / cal->last_factor;
   const float measured_fixed = (float)cal->last_prompt -
                                cal->last_factor * (float)cal->last_estimate;
   if (measured_fixed >= 0.0f) {
      *fixed = measured_fixed * rescale;
      *slope = cal->factor;
   } else {
      /* Below zero only with a history: last_estimate > 0. */
      *fixed = 0.0f;
      *slope = (float)cal->last_prompt / (float)cal->last_estimate * rescale;
   }
}

int llm_compaction_calibrated_tokens(const llm_compaction_calibration_t *cal, int estimate) {
   if (!usable(cal)) {
      return estimate;
   }
   float fixed = 0.0f;
   float slope = 0.0f;
   calibration_line(cal, &fixed, &slope);
   const float tokens = fixed + slope * (float)estimate;
   return tokens > (float)INT_MAX ? INT_MAX : (int)tokens;
}

int llm_compaction_question_tokens(struct json_object *history, const char *input_text) {
   if (!input_text) {
      return 0;
   }
   const size_t n = history && json_object_is_type(history, json_type_array)
                        ? json_object_array_length(history)
                        : 0;
   struct json_object *role = NULL;
   if (n > 0 &&
       json_object_object_get_ex(json_object_array_get_idx(history, n - 1), "role", &role) &&
       strcmp(json_object_get_string(role), "user") == 0) {
      return 0;
   }
   return (int)(strlen(input_text) / LLM_COMPACTION_CHARS_PER_TOKEN);
}

int llm_compaction_request_estimate(struct json_object *history, const char *input_text) {
   const int n = history && json_object_is_type(history, json_type_array)
                     ? (int)json_object_array_length(history)
                     : 0;
   return (n > 0 ? llm_compaction_estimate_range(history, 0, n) : 0) +
          llm_compaction_question_tokens(history, input_text);
}

int llm_compaction_reply_input(const llm_compaction_calibration_t *cal,
                               int estimate,
                               int tool_tokens) {
   if (usable(cal)) {
      return llm_compaction_calibrated_tokens(cal, estimate);
   }
   const int input = estimate + tool_tokens;
   return cal && cal->last_prompt > input ? cal->last_prompt : input;
}

int llm_compaction_reply_room(int max_tokens, int window, int input_tokens) {
   if (window <= 0 || max_tokens <= LLM_REPLY_ROOM_MIN) {
      return max_tokens;
   }
   const int64_t left = (int64_t)window - input_tokens -
                        input_tokens / LLM_WINDOW_INPUT_MARGIN_DIV - window / LLM_WINDOW_MARGIN_DIV;
   if (left >= max_tokens) {
      return max_tokens;
   }
   return left > LLM_REPLY_ROOM_MIN ? (int)left : LLM_REPLY_ROOM_MIN;
}

bool llm_compaction_fits_window(int input_tokens, int window) {
   if (window <= 0) {
      return true;
   }
   const int64_t need = (int64_t)input_tokens + input_tokens / LLM_WINDOW_INPUT_MARGIN_DIV +
                        window / LLM_WINDOW_MARGIN_DIV + LLM_COMPACTION_SUMMARY_MAX;
   return need <= window;
}

float llm_compaction_density(const llm_compaction_calibration_t *cal) {
   if (!usable(cal) || cal->last_estimate <= 0) {
      return LLM_COMPACTION_FACTOR_MAX;
   }
   /* Never below the line's slope: the average carries the fixed part too.
    * A short last request (a new chat's first exchange) makes that part most
    * of it: never above the densest reading either. */
   const float avg = (float)cal->last_prompt / (float)cal->last_estimate * cal->factor /
                     cal->last_factor;
   return avg < LLM_COMPACTION_FACTOR_MAX ? avg : LLM_COMPACTION_FACTOR_MAX;
}

int llm_compaction_estimate_budget(const llm_compaction_calibration_t *cal, int tokens) {
   if (!usable(cal)) {
      return tokens;
   }
   float fixed = 0.0f;
   float slope = 0.0f;
   calibration_line(cal, &fixed, &slope);
   const float room = ((float)tokens - fixed) / slope;
   return room > 0.0f ? (int)room : 0;
}
