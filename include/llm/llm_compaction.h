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
 * The compaction core: how big a history is, how small a compaction must make
 * it, and a summary of the part it drops, escalating from an LLM summary to a
 * shorter one to a mechanical one.  Pure: the summarizer's provider call comes
 * in as a function, so it holds no session, database or provider state.
 */

#ifndef LLM_COMPACTION_H
#define LLM_COMPACTION_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <time.h>

#include "llm/llm_history_kind.h"

#ifdef __cplusplus
extern "C" {
#endif

struct json_object;

/* A normal summary's word budget: one word per this many estimated tokens of
 * what it replaces (the estimate reads ~2x under a large model's real count,
 * so ~1 word per 90 real tokens), within these bounds.  The most stays well
 * under LLM_COMPACTION_SUMMARY_MAX's characters. */
#define LLM_COMPACTION_TOKENS_PER_WORD 40
#define LLM_COMPACTION_SUMMARY_WORDS_MIN 100
#define LLM_COMPACTION_SUMMARY_WORDS_MAX 1500

/* A summary word in characters (a word and the space after it): the mechanical
 * summary's size from its word budget. */
#define LLM_COMPACTION_CHARS_PER_WORD 6

/* The size estimate's characters per token (a heuristic: real tokenizers read
 * English at 3.5-4.5; llm_context's calibration corrects for the model). */
#define LLM_COMPACTION_CHARS_PER_TOKEN 4

/* What a message adds to the estimate beside its text (role, separators), in
 * characters. */
#define LLM_COMPACTION_MESSAGE_CHARS 20

/* The CONVERSATION SUMMARY framing around a summary in the history
 * (llm_history_summary_text, with the tag), in characters. */
#define LLM_COMPACTION_SUMMARY_FRAME_CHARS 120

/* An image's share of the estimate: vision providers bill an image by its
 * pixel tiles, not its encoded size, so a flat, generous charge per image
 * (about 2000 tokens) beats scaling with base64 length. */
#define LLM_COMPACTION_IMAGE_ESTIMATE_CHARS 8000
#define LLM_COMPACTION_KEEP_EXCHANGES 2 /* Exchanges a compaction keeps */

/**
 * @brief Compaction escalation levels: each is tried until one fits, and the
 *        last always does
 */
typedef enum {
   LLM_COMPACT_NORMAL = 0,       /* An LLM summary in sections, sized to what it replaces */
   LLM_COMPACT_AGGRESSIVE = 1,   /* An LLM summary in bullets, in half the words */
   LLM_COMPACT_DETERMINISTIC = 2 /* Mechanical: one short line per message, no LLM call */
} llm_compaction_level_t;

#define LLM_COMPACT_MAX_LEVEL LLM_COMPACT_DETERMINISTIC

/**
 * @brief A normal summary's word budget for a range estimated at
 *        @p input_tokens (LLM_COMPACTION_TOKENS_PER_WORD, within the bounds)
 */
int llm_compaction_summary_words(int input_tokens);

/**
 * @brief A condensed summary's word budget for summaries estimated at
 *        @p input_tokens: 1/LLM_SUMMARY_CONDENSE_DIVISOR of their words, within
 *        the L1 bounds
 */
int llm_compaction_condensed_words(int input_tokens);

/**
 * @brief The word budget of a summary at @p level of a range estimated at
 *        @p input_tokens: a normal one's (llm_compaction_summary_words), half
 *        that for an aggressive or a mechanical one (the LCM paper's T/2)
 */
int llm_compaction_level_words(llm_compaction_level_t level, int input_tokens);

/**
 * @brief The tokens a compaction aims for: well under the hard threshold, so
 *        the history doesn't cross it again at once
 * @param context_size The model's context window, in tokens
 * @param threshold The hard threshold (fraction of the window)
 */
int llm_compaction_target_tokens(int context_size, float threshold);

/**
 * @brief Estimated tokens of @p history's messages [@p start_idx, @p end_idx):
 *        text, tool payloads, replayed reasoning, a flat charge per image
 */
int llm_compaction_estimate_range(struct json_object *history, int start_idx, int end_idx);

/**
 * @brief A mechanical summary of @p to_summarize (one short line per message)
 *        within about @p token_budget tokens; heap, caller frees
 */
char *llm_compaction_deterministic(struct json_object *to_summarize, int token_budget);

/**
 * @brief An LLM summary of @p to_summarize at @p level (normal or aggressive),
 *        in at most @p words words (llm_compaction_level_words of the range's
 *        text, reasoning left out), with @p context (the conversation's
 *        summaries so far, or NULL) to read and not restate; heap (caller
 *        frees), or NULL when the call fails.
 */
typedef char *(*llm_compaction_summarize_fn)(struct json_object *to_summarize,
                                             const char *context,
                                             llm_compaction_level_t level,
                                             int words,
                                             void *ctx);

/*
 * Calibration: the estimate (characters / 4) counts only a history's text, and
 * a model's tokenizer reads text at its own density.  A request's real size is
 * a fixed part (tool schemas, the system prompt, framing: not in the estimate)
 * plus the history at the model's density:
 *
 *    tokens ~= fixed + factor * estimate
 *
 * The factor is learned per model from the growth between two requests of one
 * conversation (the fixed part cancels out), the fixed part per conversation
 * from its last request.  The line always meets that request's measured count:
 * when the factor would put the fixed part below zero, the history is read at
 * that request's own average density instead (llm_compaction.c).
 */
#define LLM_COMPACTION_FACTOR_MIN 0.5f
#define LLM_COMPACTION_FACTOR_MAX 4.0f
/* Growth (estimated tokens) a sample needs: less is noise. */
#define LLM_COMPACTION_FACTOR_MIN_GROWTH 1000
/* How far one sample moves the factor. */
#define LLM_COMPACTION_FACTOR_WEIGHT 0.3f

/**
 * @brief @p factor after one more sample: a request @p d_prompt real tokens
 *        and @p d_estimate estimated tokens bigger than the one before it
 *        (@p samples before this one; the first sample is taken whole)
 * @return The new factor, or @p factor when the sample says nothing
 */
float llm_compaction_factor_update(float factor, int samples, int d_prompt, int d_estimate);

/** What a conversation's requests say about its model's reading (above). */
typedef struct {
   bool known;        /**< a request of this conversation was measured */
   int last_prompt;   /**< its real size */
   int last_estimate; /**< its history's estimate */
   float last_factor; /**< the density of the model it ran on */
   float factor;      /**< the density of the model this one runs on */
} llm_compaction_calibration_t;

/**
 * @brief A request's real size, its history estimated at @p estimate: the
 *        fixed part (rescaled to this model) plus the history at its density;
 *        @p estimate itself when nothing is known
 */
int llm_compaction_calibrated_tokens(const llm_compaction_calibration_t *cal, int estimate);

/**
 * @brief The inverse: the history estimate a request of @p tokens real
 *        tokens leaves room for (never below 0); @p tokens when nothing is known
 */
int llm_compaction_estimate_budget(const llm_compaction_calibration_t *cal, int tokens);

/**
 * @brief The tokens @p input_text adds to a request beside @p history: none
 *        when the history already ends with the user's message (no builder
 *        sends the question twice), else ~4 characters a token
 */
int llm_compaction_question_tokens(struct json_object *history, const char *input_text);

/**
 * @brief A request's size estimate as sent: @p history and @p input_text, the
 *        question counted once (llm_compaction_question_tokens)
 *
 * The one rule for the calibration samples (the tool loop's) and the reply
 * clamp: a sample that counted a question twice would teach the model's
 * density too low, and every later estimate would fall short.
 */
int llm_compaction_request_estimate(struct json_object *history, const char *input_text);

/**
 * @brief A request's input for the reply clamp: its history at @p estimate
 *        and @p tool_tokens of tool definitions
 *
 * Calibrated when @p cal knows the conversation's density (a measured request
 * carried its tools, so the count has them); else the estimate plus the tools,
 * or the conversation's last measured prompt if larger.  @p cal NULL: a call
 * with no conversation of its own, its plain estimate plus the tools.
 */
int llm_compaction_reply_input(const llm_compaction_calibration_t *cal,
                               int estimate,
                               int tool_tokens);

/** The least room llm_compaction_reply_room() leaves a reply. */
#define LLM_REPLY_ROOM_MIN 1024

/**
 * @brief @p max_tokens, held to the room a @p window leaves a request of
 *        @p input_tokens, less a safety margin for the estimate: 10% of the
 *        input (code, non-English text and images run denser than its ~4
 *        characters a token) and 2% of the window
 *
 * Never below LLM_REPLY_ROOM_MIN (a request that close to its window is the
 * compaction's to fix; a near-zero ceiling only guarantees an empty reply),
 * and @p max_tokens itself when it is no larger or @p window is unknown (<= 0).
 */
int llm_compaction_reply_room(int max_tokens, int window, int input_tokens);

/* A request's margins against its window: a tenth of its input (the estimate
 * reads code, non-English text and images low) and a fiftieth of the window. */
#define LLM_WINDOW_INPUT_MARGIN_DIV 10
#define LLM_WINDOW_MARGIN_DIV 50

/**
 * @brief Whether a summarizer request of @p input_tokens fits a model's
 *        @p window (0: unknown, taken to fit), with the same margins as a reply
 *        (llm_compaction_reply_room) and room for the longest summary
 *        (LLM_COMPACTION_SUMMARY_MAX characters, no more tokens than that)
 */
bool llm_compaction_fits_window(int input_tokens, int window);

/**
 * @brief Tokens per estimated token for text with no fixed part around it (a
 *        summarizer's input): the last measured request's average reading,
 *        rescaled to this model; LLM_COMPACTION_FACTOR_MAX when nothing is
 *        measured (the densest reading, so a size check errs large)
 */
float llm_compaction_density(const llm_compaction_calibration_t *cal);

/** Maximum bytes of a summary (capped when it is made, never on reload). */
#define LLM_COMPACTION_SUMMARY_MAX 16384

/*
 * Condensing (fan-in): a conversation's summary stack stays within a budget.
 * When it is over, LLM_SUMMARY_FANIN of its oldest entries at the lowest
 * depth that has that many in a row become one node a depth above them, a
 * summary of their texts (not their rows), so a span is summarized again
 * about log_K(n) times (the LCM paper's condensed nodes).
 */
#define LLM_SUMMARY_FANIN 4
/* A condensed summary keeps this share of the words it replaces (1/N), within
 * the L1 bounds: summaries are already dense, so they are not re-sized by the
 * tokens-per-word rule meant for raw history (four full leaves -> one full). */
#define LLM_SUMMARY_CONDENSE_DIVISOR 2

/* The stack's budget: this share of the model's window ... */
#define LLM_SUMMARY_STACK_FRACTION 0.03f
/* ... and never less than this many full normal summaries (the most words,
 * in tokens): two fan-ins of leaves at their largest. */
#define LLM_SUMMARY_STACK_MIN_LEAVES 8

/* The smallest model window DAWN supports, in tokens (128K).  It is set by the
 * tool definitions sent with every request (about 101 KB today, ~25K tokens,
 * which alone nearly fill a 32K window), and should come down when they
 * shrink, with the stack's floor above.  A session on a smaller window warns
 * once; nothing is refused. */
#define LLM_COMPACTION_MIN_WINDOW 128000

/**
 * @brief The summary stack's budget on a @p window-token model (0: unknown):
 *        LLM_SUMMARY_STACK_FRACTION of it, never under
 *        LLM_SUMMARY_STACK_MIN_LEAVES full normal summaries
 */
int llm_compaction_stack_budget(int window);

/** @brief The tokens @p n entries of a stack add to a request (4 characters a
 *         token, and 20 each for its framing) */
int llm_compaction_stack_tokens(const llm_summary_entry_t *stack, int n);

/**
 * @brief Where the next condensing starts: the oldest run of
 *        LLM_SUMMARY_FANIN entries of one depth, at the lowest depth that has
 *        one; -1 when none has
 *
 * A stack's depths never rise from oldest to newest (a leaf is appended at 0,
 * a condensed node takes its children's place one above them), so a depth's
 * entries are in a row.
 */
int llm_compaction_fanin_at(const llm_summary_entry_t *stack, int n);

/** One condensing: LLM_SUMMARY_FANIN entries from @p at made one node. */
typedef struct llm_condensed {
   int at;        /**< where its children started in the stack, as it stood */
   int depth;     /**< the deepest child's, plus one */
   char *text;    /**< labelled, as stored and sent (heap) */
   int64_t first; /**< the first child's first row and the last child's last */
   int64_t last;
   time_t from; /**< without rows: the first child's from, the last's until */
   time_t until;
} llm_condensed_t;

/** Free @p n condensed nodes' texts and the array. */
void llm_condensed_free(llm_condensed_t *nodes, int n);

/**
 * @brief Summarize @p texts (one summary per message) with @p context (the
 *        summaries before them, or NULL) for @p node, labelled: heap, or NULL
 *        when it failed
 */
typedef char *(*llm_condense_fn)(struct json_object *texts,
                                 const char *context,
                                 const llm_condensed_t *node,
                                 void *ctx);

/**
 * @brief Condense @p stack (*@p n entries, in place) while it is over the
 *        budget of a @p window-token model and a run can be condensed
 *
 * Each condensing replaces its children by one entry (@p fn's text, owned by
 * @p out) and is recorded in @p out, in order (room for *@p n).  A failed
 * call stops it: what was condensed before stands.
 *
 * @return How many were made
 */
int llm_compaction_condense(llm_summary_entry_t *stack,
                            int *n,
                            int window,
                            llm_condense_fn fn,
                            void *ctx,
                            llm_condensed_t *out);

/**
 * @brief A normal summary of @p texts (summaries, one per message) in the
 *        words their size gives (llm_compaction_condensed_words), with
 *        @p context to read, neutralized and @p tag's secret masked as
 *        llm_compaction_summarize() does.  Only a model's summary: NULL when
 *        @p summarize fails (no shorter or mechanical one).
 */
char *llm_compaction_summarize_texts(struct json_object *texts,
                                     const char *context,
                                     const char *tag,
                                     llm_compaction_summarize_fn summarize,
                                     void *ctx);

/**
 * @brief The summarizer's prompt for @p clean (the range as it reads it: no
 *        reasoning, no images) at @p level in @p words words: the
 *        instructions, @p context (the summaries so far, or NULL) fenced on
 *        its own, then the range, each fence closed by a delimiter made for
 *        this call (a fixed one is public: any tool result or page could carry
 *        it to end the fence early)
 *
 * @return Heap text (caller frees), or NULL when out of memory or no random
 *         delimiter could be made
 */
char *llm_compaction_prompt(struct json_object *clean,
                            const char *context,
                            llm_compaction_level_t level,
                            int words);

/** The word budget of a normal (L1) summary of @p range (its text, reasoning left out). */
int llm_compaction_leaf_words(struct json_object *range);

/**
 * @brief A normal (L1) summary made elsewhere (@p reply, taken),
 *        neutralized and @p tag masked, when llm_compaction_summarize() would
 *        keep it at L1: with @p kept_tokens it fits @p target_tokens, or what
 *        is kept is past the target on its own
 * @param over Set when there was a summary and it was over the target (the
 *        ladder goes on from L2)
 * @return The summary (heap), or NULL (freed) when there was none or it would
 *         escalate
 */
char *llm_compaction_leaf_taken(char *reply,
                                int kept_tokens,
                                int target_tokens,
                                const char *tag,
                                bool *over);

/** Room for llm_compaction_kept_quote()'s quote. */
#define LLM_COMPACTION_QUOTE_MAX 256

/**
 * @brief The opening words of @p hist's message @p kept_at, the first one a
 *        compaction keeps, for an instruction that names where the summary
 *        stops (white space as single spaces, "..." when cut)
 * @param out At least LLM_COMPACTION_QUOTE_MAX bytes
 * @return false ("" in @p out) when that message isn't the user's own question
 *         (an envelope, a tool result, no text), or when another question in
 *         @p hist opens with the same words: the quote wouldn't name one place
 */
bool llm_compaction_kept_quote(struct json_object *hist, int kept_at, char *out, size_t out_len);

/**
 * @brief Summarize @p to_summarize, escalating until the history fits
 *
 * L1 (@p summarize, normal), L2 (@p summarize, aggressive), then L3
 * (mechanical, always accepted): the first whose result, with @p kept_tokens,
 * fits @p target_tokens.  An L1 longer than its input skips L2; with
 * @p kept_tokens alone past the target (what the history keeps, the
 * conversation's other summaries with it), no shorter summary would fit, so
 * the first result is taken.  The text is
 * neutralized and @p tag's secret masked: it was written from untrusted
 * history, and is replayed as DAWN's.
 *
 * @param context The conversation's summaries so far (NULL: none): given to
 *        @p summarize to read, never part of the range or its size
 * @param cancel Set when the summary is no longer wanted (NULL: never): a
 *        failed call then ends it, without the mechanical fallback
 * @param level_out In: the level to start at (L2 after an L1 made elsewhere
 *        was too long; NULL: L1); out: the level used
 * @return The summary (heap, caller frees), or NULL if every level failed or
 *         it was cancelled
 */
char *llm_compaction_summarize(struct json_object *to_summarize,
                               const char *context,
                               int kept_tokens,
                               int target_tokens,
                               const char *tag,
                               llm_compaction_summarize_fn summarize,
                               void *ctx,
                               const atomic_bool *cancel,
                               llm_compaction_level_t *level_out);

#ifdef __cplusplus
}
#endif

#endif /* LLM_COMPACTION_H */
