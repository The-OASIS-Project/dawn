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
 * Unit tests for the compaction core (llm_compaction.c, linked as is): the
 * mechanical summary, the target, the range estimate and the escalation, plus
 * the compaction range (llm_compaction_range.c).
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dawn_error.h"
#include "llm/llm_compaction.h"
#include "llm/llm_compaction_range.h"
#include "llm/llm_context.h"
#include "llm/llm_history_kind.h"
#include "llm/llm_turn_blocks.h"
#include "prompts.h"
#include "unity.h"

void setUp(void) {
}
void tearDown(void) {
}

/* =============================================================================
 * Helper: build a simple conversation message
 * ============================================================================= */

static struct json_object *make_msg(const char *role, const char *content) {
   struct json_object *msg = json_object_new_object();
   json_object_object_add(msg, "role", json_object_new_string(role));
   json_object_object_add(msg, "content", json_object_new_string(content));
   return msg;
}

/* =============================================================================
 * compact_deterministic tests
 * ============================================================================= */

static void test_compact_deterministic_basic(void) {
   struct json_object *arr = json_object_new_array();
   for (int i = 0; i < 10; i++) {
      const char *role = (i % 2 == 0) ? "user" : "assistant";
      json_object_array_add(arr, make_msg(role, "This is a test message for compaction."));
   }

   char *result = llm_compaction_deterministic(arr, 150);
   TEST_ASSERT_NOT_NULL_MESSAGE(result, "deterministic returns non-NULL");
   TEST_ASSERT_NOT_NULL_MESSAGE(strstr(result, "truncated"), "output contains 'truncated' header");
   TEST_ASSERT_NOT_NULL_MESSAGE(strstr(result, "user:"), "output contains user role");
   TEST_ASSERT_NOT_NULL_MESSAGE(strstr(result, "assistant:"), "output contains assistant role");

   free(result);
   json_object_put(arr);
}

static void test_compact_deterministic_budget(void) {
   struct json_object *arr = json_object_new_array();
   char long_content[2000];
   memset(long_content, 'A', sizeof(long_content) - 1);
   long_content[sizeof(long_content) - 1] = '\0';

   for (int i = 0; i < 20; i++) {
      json_object_array_add(arr, make_msg("user", long_content));
   }

   int budget = 150;
   int max_bytes = budget * 4 + 128;
   char *result = llm_compaction_deterministic(arr, budget);
   TEST_ASSERT_NOT_NULL_MESSAGE(result, "deterministic with long content returns non-NULL");
   TEST_ASSERT_TRUE_MESSAGE((int)strlen(result) < max_bytes, "output stays within budget");

   free(result);
   json_object_put(arr);
}

static void test_compact_deterministic_empty(void) {
   struct json_object *arr = json_object_new_array();
   json_object_array_add(arr, make_msg("user", ""));
   json_object_array_add(arr, make_msg("assistant", ""));

   char *result = llm_compaction_deterministic(arr, 150);
   TEST_ASSERT_NOT_NULL_MESSAGE(result, "empty content messages don't crash");
   TEST_ASSERT_NOT_NULL_MESSAGE(strstr(result, "truncated"), "still has header");

   free(result);
   json_object_put(arr);
}

static void test_compact_deterministic_single(void) {
   struct json_object *arr = json_object_new_array();
   json_object_array_add(arr, make_msg("user", "Hello, how are you today?"));

   char *result = llm_compaction_deterministic(arr, 150);
   TEST_ASSERT_NOT_NULL_MESSAGE(result, "single message returns non-NULL");
   TEST_ASSERT_NOT_NULL_MESSAGE(strstr(result, "Hello"), "contains message content");

   free(result);
   json_object_put(arr);
}

static void test_compact_deterministic_many_messages(void) {
   struct json_object *arr = json_object_new_array();
   for (int i = 0; i < 500; i++) {
      json_object_array_add(arr, make_msg("user", "Short msg."));
   }

   int budget = 150;
   int max_bytes = budget * 4 + 128;
   char *result = llm_compaction_deterministic(arr, budget);
   TEST_ASSERT_NOT_NULL_MESSAGE(result, "500 messages returns non-NULL");
   TEST_ASSERT_TRUE_MESSAGE((int)strlen(result) < max_bytes,
                            "output stays within budget with many messages");

   free(result);
   json_object_put(arr);
}

/* =============================================================================
 * calculate_compaction_target tests
 * ============================================================================= */

static void test_calculate_target_normal(void) {
   int target = llm_compaction_target_tokens(8192, 0.80f);
   TEST_ASSERT_TRUE_MESSAGE(target > 4000, "8192 * 0.60 > 4000");
   TEST_ASSERT_TRUE_MESSAGE(target < 5500, "8192 * 0.60 < 5500");
   TEST_ASSERT_EQUAL_INT_MESSAGE((int)(8192 * 0.60f), target, "exact value matches 8192 * 0.60");
}

static void test_calculate_target_low_threshold(void) {
   int target = llm_compaction_target_tokens(4096, 0.40f);
   int floor_val = (int)(4096 * 0.30f);
   TEST_ASSERT_EQUAL_INT_MESSAGE(floor_val, target, "low threshold hits floor at 0.30");
}

static void test_calculate_target_high_threshold(void) {
   int target = llm_compaction_target_tokens(128000, 0.85f);
   int expected = (int)(128000 * 0.65f);
   TEST_ASSERT_EQUAL_INT_MESSAGE(expected, target, "128K context * 0.65 = ~83200");
}

static void test_calculate_target_below_clamp(void) {
   int target = llm_compaction_target_tokens(4096, 0.15f);
   int floor_val = (int)(4096 * 0.30f);
   TEST_ASSERT_EQUAL_INT_MESSAGE(floor_val, target, "threshold < 0.25 clamped, hits floor at 0.30");
}

/* =============================================================================
 * estimate_tokens_range tests
 * ============================================================================= */

static void test_estimate_tokens_range(void) {
   struct json_object *arr = json_object_new_array();
   json_object_array_add(arr, make_msg("system", "You are a helpful assistant."));
   json_object_array_add(arr, make_msg("user", "Hello there, how are you doing today?"));
   json_object_array_add(arr, make_msg("assistant", "I am doing well, thank you for asking!"));

   int full = llm_compaction_estimate_range(arr, 0, 3);
   TEST_ASSERT_TRUE_MESSAGE(full > 0, "full range estimate is positive");

   int partial = llm_compaction_estimate_range(arr, 1, 3);
   TEST_ASSERT_TRUE_MESSAGE(partial > 0, "partial range estimate is positive");
   TEST_ASSERT_TRUE_MESSAGE(partial < full, "partial range is less than full");

   int single = llm_compaction_estimate_range(arr, 0, 1);
   TEST_ASSERT_TRUE_MESSAGE(single > 0, "single message estimate is positive");

   int empty = llm_compaction_estimate_range(arr, 2, 2);
   TEST_ASSERT_EQUAL_INT_MESSAGE(0, empty, "empty range returns 0");

   json_object_put(arr);
}

/* Regression: a large Claude tool_result payload lives in each block's "content"
 * (not "text").  The estimator must count it, or a huge result reads as ~0 tokens,
 * the compaction guard never fires, and the next request overflows the model window
 * -> provider HTTP 400 (observed 2026-07-07 with a 316 KB cbm_get_code_snippet). */
static void test_estimate_counts_claude_tool_result(void) {
   /* Build a Claude tool_result message: {role:user, content:[{type:tool_result,
    * tool_use_id, content:<big string>}]}. */
   char big[4001];
   memset(big, 'x', sizeof(big) - 1);
   big[sizeof(big) - 1] = '\0';

   struct json_object *block = json_object_new_object();
   json_object_object_add(block, "type", json_object_new_string("tool_result"));
   json_object_object_add(block, "tool_use_id", json_object_new_string("toolu_1"));
   json_object_object_add(block, "content", json_object_new_string(big));
   struct json_object *content_arr = json_object_new_array();
   json_object_array_add(content_arr, block);
   struct json_object *msg = json_object_new_object();
   json_object_object_add(msg, "role", json_object_new_string("user"));
   json_object_object_add(msg, "content", content_arr);

   struct json_object *arr = json_object_new_array();
   json_object_array_add(arr, msg);

   /* 4000 chars / 4 = ~1000 tokens; before the fix this returned ~5 (the flat +20). */
   int est = llm_compaction_estimate_range(arr, 0, 1);
   TEST_ASSERT_TRUE_MESSAGE(est > 900, "Claude tool_result content is counted (~1000 tokens)");

   json_object_put(arr);
}

/* =============================================================================
 * Level ordering test
 * ============================================================================= */

static void test_level_ordering(void) {
   TEST_ASSERT_TRUE_MESSAGE(LLM_COMPACT_NORMAL < LLM_COMPACT_AGGRESSIVE, "NORMAL < AGGRESSIVE");
   TEST_ASSERT_TRUE_MESSAGE(LLM_COMPACT_AGGRESSIVE < LLM_COMPACT_DETERMINISTIC,
                            "AGGRESSIVE < DETERMINISTIC");
   TEST_ASSERT_EQUAL_INT_MESSAGE(LLM_COMPACT_MAX_LEVEL, LLM_COMPACT_DETERMINISTIC,
                                 "DETERMINISTIC == MAX_LEVEL");
}

/* =============================================================================
 * Main
 * ============================================================================= */


/* =============================================================================
 * Compaction range: where the kept part starts, and which rows it summarizes
 * ============================================================================= */

static struct json_object *with_id(struct json_object *msg, int64_t id) {
   json_object_object_add(msg, "id", json_object_new_int64(id));
   return msg;
}

/* A Claude-shaped assistant tool call, or its results message (no row ids:
 * a live session doesn't stamp them). */
static struct json_object *claude_call(const char *id) {
   struct json_object *m = json_object_new_object(), *c = json_object_new_array(),
                      *b = json_object_new_object();
   json_object_object_add(m, "role", json_object_new_string("assistant"));
   json_object_object_add(b, "type", json_object_new_string("tool_use"));
   json_object_object_add(b, "id", json_object_new_string(id));
   json_object_array_add(c, b);
   json_object_object_add(m, "content", c);
   return m;
}

static struct json_object *claude_results(const char *id, int n) {
   struct json_object *m = json_object_new_object(), *c = json_object_new_array();
   json_object_object_add(m, "role", json_object_new_string("user"));
   for (int i = 0; i < n; i++) {
      struct json_object *b = json_object_new_object();
      json_object_object_add(b, "type", json_object_new_string("tool_result"));
      json_object_object_add(b, "tool_use_id", json_object_new_string(id));
      json_object_array_add(c, b);
   }
   json_object_object_add(m, "content", c);
   return m;
}

/* A directive or loop note between a turn's question and reply belongs to that
 * turn: the cut never falls after it. */
static void test_compaction_range_keeps_context_with_its_turn(void) {
   struct json_object *h = json_object_new_array();
   json_object_array_add(h, make_msg("system", "s"));
   json_object_array_add(h, make_msg("user", "q1"));
   json_object_array_add(h, make_msg("assistant", "a1"));
   json_object_array_add(h, make_msg("user", "q2")); /* 3 */
   struct json_object *directive = make_msg("system", "d");
   json_object_object_add(directive, "_kind", json_object_new_string("directive"));
   json_object_array_add(h, directive);
   struct json_object *note = make_msg("user", "n");
   json_object_object_add(note, "_kind", json_object_new_string("loop_note"));
   json_object_array_add(h, note);
   json_object_array_add(h, make_msg("assistant", "a2"));

   /* Keeping 1 would start at a2, after q2's directive and note: back to q2. */
   TEST_ASSERT_EQUAL_INT(3, llm_compaction_keep_start(h, 1, 1));
   json_object_put(h);
}

/* A question DAWN asked (a job's continuation, an envelope) starts a turn: the
 * cut lands on it, not past it into the turn before. */
static void test_compaction_range_cuts_at_an_envelope_question(void) {
   struct json_object *h = json_object_new_array();
   json_object_array_add(h, make_msg("system", "s"));
   json_object_array_add(h, make_msg("user", "q1"));
   json_object_array_add(h, claude_call("toolu_1"));
   json_object_array_add(h, claude_results("toolu_1", 1));
   struct json_object *go_on = make_msg("user", "Continue the task.");
   json_object_object_add(go_on, "_kind", json_object_new_string("envelope"));
   json_object_array_add(h, go_on); /* 4 */
   json_object_array_add(h, claude_call("toolu_2"));
   json_object_array_add(h, claude_results("toolu_2", 1));

   /* Keeping 2 would start inside the continuation's exchange: back to it. */
   TEST_ASSERT_EQUAL_INT(4, llm_compaction_keep_start(h, 1, 2));
   json_object_put(h);
}

/* A turn with parallel Claude results: the kept part starts at its question,
 * and the summarized rows end right before that question's row, past the
 * turn's unstamped calls and results (rows 101-107). */
static void test_compaction_range_claude_tool_turn(void) {
   struct json_object *h = json_object_new_array();
   json_object_array_add(h, make_msg("system", "s"));
   json_object_array_add(h, with_id(make_msg("user", "q1"), 90));
   json_object_array_add(h, with_id(make_msg("assistant", "a1"), 91));
   json_object_array_add(h, with_id(make_msg("user", "q2"), 100));
   json_object_array_add(h, claude_call("toolu_1"));
   json_object_array_add(h, claude_results("toolu_1", 7));
   json_object_array_add(h, with_id(make_msg("user", "q3"), 110)); /* 6 */
   json_object_array_add(h, claude_call("toolu_2"));
   json_object_array_add(h, claude_results("toolu_2", 1));
   json_object_array_add(h, make_msg("assistant", "a3"));

   /* Keeping 3 would start inside q3's tool exchange: it moves back to q3. */
   const int kept = llm_compaction_keep_start(h, 1, 3);
   TEST_ASSERT_EQUAL_INT(6, kept);

   int64_t first = 0, last = 0;
   llm_compaction_summary_ids(h, 1, kept, &first, &last);
   TEST_ASSERT_EQUAL_INT64(90, first);
   TEST_ASSERT_EQUAL_INT64(100, last); /* q2's call and results carry no id */

   /* Those are found by call id: q2's exchange, not q3's (kept). */
   struct json_object *ids = llm_compaction_tail_call_ids(h, 1, kept);
   TEST_ASSERT_NOT_NULL(ids);
   TEST_ASSERT_TRUE(json_object_array_length(ids) > 0);
   TEST_ASSERT_TRUE(llm_compaction_row_in_calls("tool", NULL, "toolu_1", ids));
   TEST_ASSERT_TRUE(llm_compaction_row_in_calls(
       "assistant", "[{\"id\":\"toolu_1\",\"type\":\"function\"}]", NULL, ids));
   /* A row written outside the session (a research result) isn't one of them. */
   TEST_ASSERT_FALSE(llm_compaction_row_in_calls("assistant", NULL, NULL, ids));
   TEST_ASSERT_FALSE(llm_compaction_row_in_calls("tool", NULL, "toolu_9", ids));
   /* An id that is only part of another's doesn't match. */
   TEST_ASSERT_FALSE(llm_compaction_row_in_calls(
       "assistant", "[{\"id\":\"toolu_10\",\"type\":\"function\"}]", NULL, ids));
   json_object_put(ids);

   /* The kept part starts at row 110: a raise over tail rows stops below it. */
   TEST_ASSERT_EQUAL_INT64(110, llm_compaction_kept_first_id(h, kept));

   /* The kept turn reusing the id (per-response numbering) can't tell the rows
    * apart, so it's left out. */
   json_object_array_add(h, claude_call("toolu_1"));
   json_object_array_add(h, claude_results("toolu_1", 1));
   ids = llm_compaction_tail_call_ids(h, 1, kept);
   TEST_ASSERT_EQUAL_INT(0, json_object_array_length(ids));
   json_object_put(ids);
   json_object_put(h);
}

/* Messages loaded after a compaction point that begin with results whose
 * call is in the summary lose those results, and only those. */
static void test_drop_leading_results(void) {
   struct json_object *h = json_object_new_array();
   struct json_object *summary = json_object_new_object();
   json_object_object_add(summary, "role", json_object_new_string("assistant"));
   json_object_object_add(summary, "content", json_object_new_string("summary"));
   json_object_array_add(h, summary);
   for (int i = 0; i < 2; i++) {
      struct json_object *t = json_object_new_object();
      json_object_object_add(t, "role", json_object_new_string("tool"));
      json_object_object_add(t, "tool_call_id", json_object_new_string("c"));
      json_object_object_add(t, "content", json_object_new_string("r"));
      json_object_array_add(h, t);
   }
   struct json_object *claude = json_object_new_object(), *parts = json_object_new_array(),
                      *part = json_object_new_object();
   json_object_object_add(claude, "role", json_object_new_string("user"));
   json_object_object_add(part, "type", json_object_new_string("tool_result"));
   json_object_array_add(parts, part);
   json_object_object_add(claude, "content", parts);
   json_object_array_add(h, claude);
   struct json_object *q = json_object_new_object();
   json_object_object_add(q, "role", json_object_new_string("user"));
   json_object_object_add(q, "content", json_object_new_string("next question"));
   json_object_array_add(h, q);
   struct json_object *later = json_object_new_object();
   json_object_object_add(later, "role", json_object_new_string("tool"));
   json_object_array_add(h, later);

   TEST_ASSERT_EQUAL_INT(3, llm_history_drop_leading_results(h, 1, NULL));
   TEST_ASSERT_EQUAL_INT(3, json_object_array_length(h)); /* summary, question, later */
   TEST_ASSERT_EQUAL_INT(0, llm_history_drop_leading_results(h, 1, NULL));
   json_object_put(h);
}

/* The escalation: an L1 summary that fits is used; a failing summarizer falls
 * through to the mechanical L3; the text is neutralized either way. */
typedef struct {
   const char *reply[2]; /* per level; NULL = the call fails */
   int calls;
   int words[2];        /* the word budget each level was given */
   const char *context; /* the summaries it was given */
} fake_summarizer_t;

static char *fake_summarize(struct json_object *in,
                            const char *context,
                            llm_compaction_level_t level,
                            int words,
                            void *ctx) {
   (void)in;
   fake_summarizer_t *f = ctx;
   f->calls++;
   f->context = context;
   f->words[level] = words;
   return f->reply[level] ? strdup(f->reply[level]) : NULL;
}

static struct json_object *two_messages(void) {
   struct json_object *h = json_object_new_array();
   for (int i = 0; i < 2; i++) {
      struct json_object *m = json_object_new_object();
      json_object_object_add(m, "role", json_object_new_string(i ? "assistant" : "user"));
      json_object_object_add(m, "content",
                             json_object_new_string("a long enough message about the garage"));
      json_object_array_add(h, m);
   }
   return h;
}

static void test_summarize_uses_a_fitting_l1(void) {
   struct json_object *h = two_messages();
   fake_summarizer_t f = { .reply = { "short summary", "bullets" } };
   llm_compaction_level_t level = LLM_COMPACT_NORMAL;
   char *s = llm_compaction_summarize(h, NULL, 0, 10000, NULL, fake_summarize, &f, NULL, &level);
   TEST_ASSERT_EQUAL_STRING("short summary", s);
   TEST_ASSERT_EQUAL_INT(LLM_COMPACT_NORMAL, level);
   TEST_ASSERT_EQUAL_INT(1, f.calls);
   free(s);
   json_object_put(h);
}

static void test_summarize_falls_through_to_l3(void) {
   struct json_object *h = two_messages();
   fake_summarizer_t f = { .reply = { NULL, NULL } };
   llm_compaction_level_t level = LLM_COMPACT_NORMAL;
   char *s = llm_compaction_summarize(h, NULL, 0, 10000, NULL, fake_summarize, &f, NULL, &level);
   TEST_ASSERT_NOT_NULL(s);
   TEST_ASSERT_EQUAL_INT(LLM_COMPACT_DETERMINISTIC, level);
   TEST_ASSERT_EQUAL_INT(2, f.calls);
   /* The normal summary is given its word budget, the aggressive one half. */
   TEST_ASSERT_EQUAL_INT(LLM_COMPACTION_SUMMARY_WORDS_MIN, f.words[LLM_COMPACT_NORMAL]);
   TEST_ASSERT_EQUAL_INT(LLM_COMPACTION_SUMMARY_WORDS_MIN / 2, f.words[LLM_COMPACT_AGGRESSIVE]);
   TEST_ASSERT_NOT_NULL(strstr(s, "garage"));
   free(s);
   json_object_put(h);
}

static int count_words(const char *s) {
   int words = 0;
   for (const char *p = s; *p; p++) {
      words += (*p != ' ' && *p != '\n') && (p == s || p[-1] == ' ' || p[-1] == '\n');
   }
   return words;
}

/* A range of about 300k estimated tokens never comes out under a normal
 * summary's least words: the aggressive one has half the most, and the
 * mechanical one as many words as that. */
static void test_a_large_range_keeps_its_words_at_every_level(void) {
   char text[4001];
   for (int i = 0; i < 800; i++) {
      memcpy(text + 5 * i, "word ", 5);
   }
   text[4000] = '\0';
   struct json_object *h = json_object_new_array();
   for (int i = 0; i < 300; i++) {
      json_object_array_add(h, make_msg(i % 2 ? "assistant" : "user", text));
   }
   TEST_ASSERT_TRUE(llm_compaction_estimate_range(h, 0, 300) >= 300000);
   /* Every LLM result is over the target: each level is tried. */
   fake_summarizer_t f = { .reply = { "too long", "too long" } };
   llm_compaction_level_t level = LLM_COMPACT_NORMAL;
   char *s = llm_compaction_summarize(h, NULL, 0, 1, NULL, fake_summarize, &f, NULL, &level);
   TEST_ASSERT_EQUAL_INT(LLM_COMPACT_DETERMINISTIC, level);
   TEST_ASSERT_EQUAL_INT(LLM_COMPACTION_SUMMARY_WORDS_MAX, f.words[LLM_COMPACT_NORMAL]);
   TEST_ASSERT_EQUAL_INT(LLM_COMPACTION_SUMMARY_WORDS_MAX / 2, f.words[LLM_COMPACT_AGGRESSIVE]);
   TEST_ASSERT_TRUE(f.words[LLM_COMPACT_AGGRESSIVE] >= LLM_COMPACTION_SUMMARY_WORDS_MIN);
   TEST_ASSERT_NOT_NULL(s);
   TEST_ASSERT_TRUE(count_words(s) >= LLM_COMPACTION_SUMMARY_WORDS_MIN);
   free(s);
   json_object_put(h);
}

/* The summaries so far go to the summarizer on their own, as context: they
 * don't size the new one, and the mechanical one leaves them out. */
static void test_the_summaries_so_far_are_context(void) {
   struct json_object *h = two_messages();
   char big[40001];
   memset(big, 'z', sizeof(big) - 1);
   big[sizeof(big) - 1] = '\0';
   fake_summarizer_t f = { .reply = { NULL, NULL } };
   llm_compaction_level_t level = LLM_COMPACT_NORMAL;
   char *s = llm_compaction_summarize(h, big, 0, 100000, NULL, fake_summarize, &f, NULL, &level);
   TEST_ASSERT_EQUAL_PTR(big, f.context);
   TEST_ASSERT_EQUAL_INT(LLM_COMPACTION_SUMMARY_WORDS_MIN, f.words[LLM_COMPACT_NORMAL]);
   TEST_ASSERT_EQUAL_INT(LLM_COMPACT_DETERMINISTIC, level);
   TEST_ASSERT_NULL(strstr(s, "zzz"));
   TEST_ASSERT_NOT_NULL(strstr(s, "garage"));
   free(s);
   json_object_put(h);
}

/* What is kept is over the target on its own: no shorter summary would fit,
 * so the first one is taken. */
static void test_a_kept_part_over_the_target_takes_the_first_summary(void) {
   struct json_object *h = two_messages();
   fake_summarizer_t f = { .reply = { "a summary", "bullets" } };
   llm_compaction_level_t level = LLM_COMPACT_NORMAL;
   char *s = llm_compaction_summarize(h, NULL, 20000, 10000, NULL, fake_summarize, &f, NULL,
                                      &level);
   TEST_ASSERT_EQUAL_STRING("a summary", s);
   TEST_ASSERT_EQUAL_INT(LLM_COMPACT_NORMAL, level);
   TEST_ASSERT_EQUAL_INT(1, f.calls);
   free(s);
   json_object_put(h);
}

/* A reply the user stopped reads as cut off at every level: the note after its
 * text for the summarizer, and on its role in the mechanical L3, whose snippet
 * is cut before a long reply's end. */
static char *seen_input(struct json_object *in,
                        const char *context,
                        llm_compaction_level_t level,
                        int words,
                        void *ctx) {
   (void)context;
   (void)level;
   (void)words;
   free(*(char **)ctx);
   *(char **)ctx = strdup(json_object_to_json_string(in));
   return NULL;
}

static void test_summary_input_marks_a_stopped_reply(void) {
   struct json_object *h = two_messages();
   json_object_object_add(json_object_array_get_idx(h, 1), LLM_HISTORY_STOPPED_KEY,
                          json_object_new_boolean(1));
   char *in = NULL;
   llm_compaction_level_t level = LLM_COMPACT_NORMAL;
   char *s = llm_compaction_summarize(h, NULL, 0, 10000, NULL, seen_input, &in, NULL, &level);
   TEST_ASSERT_NOT_NULL(in);
   TEST_ASSERT_NOT_NULL(strstr(in, STOPPED_REPLY_NOTE));
   TEST_ASSERT_EQUAL_INT(LLM_COMPACT_DETERMINISTIC, level);
   TEST_ASSERT_NOT_NULL(strstr(s, " (stopped by the user): "));
   free(in);
   free(s);
   json_object_put(h);
}

static void test_summarize_stops_when_cancelled(void) {
   struct json_object *h = two_messages();
   fake_summarizer_t f = { .reply = { NULL, NULL } };
   atomic_bool cancel = true;
   llm_compaction_level_t level = LLM_COMPACT_NORMAL;
   TEST_ASSERT_NULL(llm_compaction_summarize(h, NULL, 0, 10000, NULL, fake_summarize, &f, &cancel,
                                             &level)); /* no mechanical fallback */
   TEST_ASSERT_EQUAL_INT(1, f.calls);
   json_object_put(h);
}

/* A model's density comes from how two requests grew: the fixed part cancels.
 * (The numbers are a real session's: two tool results added 76,109 tokens that
 * the estimate put at ~51,400.) */
static void test_the_density_is_learned_from_growth(void) {
   float f = llm_compaction_factor_update(1.0f, 0, 170545 - 94436, 51400);
   TEST_ASSERT_FLOAT_WITHIN(0.01f, 1.48f, f); /* the first sample, whole */
   /* Growth too small to tell anything: no change. */
   TEST_ASSERT_EQUAL_FLOAT(f, llm_compaction_factor_update(f, 1, 900, 500));
   /* A later sample moves it part of the way; an absurd one is clamped. */
   const float g = llm_compaction_factor_update(f, 1, 2000, 2000);
   TEST_ASSERT_TRUE(g < f && g > 1.0f);
   TEST_ASSERT_TRUE(llm_compaction_factor_update(1.0f, 0, 100000, 1000) <=
                    LLM_COMPACTION_FACTOR_MAX);
}

/* A request's size is the fixed part (tools, system prompt: never in the
 * estimate) plus the history at the model's density; the inverse gives the
 * room a token budget leaves the history. */
static void test_a_request_is_fixed_part_plus_density(void) {
   const llm_compaction_calibration_t cal = {
      .known = true,
      .last_prompt = 170545,
      .last_estimate = 94000,
      .last_factor = 1.5f,
      .factor = 1.5f,
   };
   /* fixed = 170545 - 1.5 * 94000 = 29545 */
   TEST_ASSERT_INT_WITHIN(2, 29545 + 60000, llm_compaction_calibrated_tokens(&cal, 40000));
   TEST_ASSERT_INT_WITHIN(2, 40000, llm_compaction_estimate_budget(&cal, 29545 + 60000));
   TEST_ASSERT_EQUAL_INT(0, llm_compaction_estimate_budget(&cal, 1000)); /* no room */

   /* Another model reads the same text at its own density: the fixed part too. */
   llm_compaction_calibration_t other = cal;
   other.factor = 3.0f;
   TEST_ASSERT_INT_WITHIN(2, 2 * 29545 + 3 * 40000,
                          llm_compaction_calibrated_tokens(&other, 40000));

   /* Nothing measured: the estimate as it is. */
   const llm_compaction_calibration_t none = { 0 };
   TEST_ASSERT_EQUAL_INT(40000, llm_compaction_calibrated_tokens(&none, 40000));
   TEST_ASSERT_EQUAL_INT(40000, llm_compaction_estimate_budget(&none, 40000));
   TEST_ASSERT_EQUAL_INT(40000, llm_compaction_calibrated_tokens(NULL, 40000));
}

/* A density above the history's average (it is a rate of growth) would put the
 * fixed part below zero.  The line then meets the measured request through no
 * history at no tokens, not the density times the whole estimate.  (The numbers
 * are a real conversation's: 543,803 tokens measured, then read as 953,344 by
 * the density alone, which started a compaction at 54% of a 1M window.) */
static void test_a_density_above_average_still_meets_the_measured_count(void) {
   const llm_compaction_calibration_t cal = {
      .known = true,
      .last_prompt = 543803,
      .last_estimate = 236000,
      .last_factor = 4.0f,
      .factor = 4.0f,
   };
   const int expect = (int)(543803.0 * 238336.0 / 236000.0); /* ~549,186 */
   const int tokens = llm_compaction_calibrated_tokens(&cal, 238336);
   TEST_ASSERT_INT_WITHIN(2, expect, tokens);
   TEST_ASSERT_TRUE(tokens < 600000); /* under a 60% threshold of 1M */
   TEST_ASSERT_INT_WITHIN(2, 236000, llm_compaction_estimate_budget(&cal, 543803));
   TEST_ASSERT_INT_WITHIN(2, 238336, llm_compaction_estimate_budget(&cal, tokens));

   /* Right after a compaction the history estimates far lower: read in
    * proportion, never below zero. */
   const int after = llm_compaction_calibrated_tokens(&cal, 14000);
   TEST_ASSERT_INT_WITHIN(2, (int)(543803.0 * 14000.0 / 236000.0), after);

   /* Where the two readings meet (a fixed part of exactly zero) they agree. */
   llm_compaction_calibration_t edge = cal;
   edge.last_prompt = 4 * 236000;
   TEST_ASSERT_INT_WITHIN(2, 4 * 238336, llm_compaction_calibrated_tokens(&edge, 238336));
   edge.last_prompt = 4 * 236000 - 4; /* just below: the average reading */
   TEST_ASSERT_INT_WITHIN(8, 4 * 238336, llm_compaction_calibrated_tokens(&edge, 238336));

   /* Another model: the same reading, rescaled to its density. */
   llm_compaction_calibration_t other = cal;
   other.factor = 2.0f;
   TEST_ASSERT_INT_WITHIN(2, expect / 2, llm_compaction_calibrated_tokens(&other, 238336));

   /* A measured count of zero says nothing: the estimate as it is. */
   llm_compaction_calibration_t zero = cal;
   zero.last_prompt = 0;
   TEST_ASSERT_EQUAL_INT(238336, llm_compaction_calibrated_tokens(&zero, 238336));
   TEST_ASSERT_EQUAL_INT(500000, llm_compaction_estimate_budget(&zero, 500000));
}

/* A summarizer request fits a window with a reply's margins and room for the
 * longest summary; an unknown window is taken to fit. */
static void test_a_summary_input_fits_a_window(void) {
   TEST_ASSERT_TRUE(llm_compaction_fits_window(100000, 1000000));
   /* 340,000 tokens: in a 1M window, not in a 200K one. */
   TEST_ASSERT_TRUE(llm_compaction_fits_window(340000, 1000000));
   TEST_ASSERT_FALSE(llm_compaction_fits_window(340000, 200000));
   /* Just under a 200K window is still too close: the margins and the summary. */
   TEST_ASSERT_FALSE(llm_compaction_fits_window(195000, 200000));
   TEST_ASSERT_TRUE(llm_compaction_fits_window(150000, 200000));
   TEST_ASSERT_TRUE(llm_compaction_fits_window(5000000, 0));
}

/* A summarizer input's density: the measured average (never the fixed part on
 * top), the densest reading when nothing is measured. */
static void test_a_summary_input_reads_at_the_average_density(void) {
   const llm_compaction_calibration_t cal = {
      .known = true,
      .last_prompt = 543803,
      .last_estimate = 236000,
      .last_factor = 4.0f,
      .factor = 4.0f,
   };
   TEST_ASSERT_FLOAT_WITHIN(0.01f, 543803.0f / 236000.0f, llm_compaction_density(&cal));
   const llm_compaction_calibration_t none = { 0 };
   TEST_ASSERT_EQUAL_FLOAT(LLM_COMPACTION_FACTOR_MAX, llm_compaction_density(&none));
   TEST_ASSERT_EQUAL_FLOAT(LLM_COMPACTION_FACTOR_MAX, llm_compaction_density(NULL));
   /* A short last request: its tools and system prompt dominate; capped. */
   const llm_compaction_calibration_t short_one = { .known = true,
                                                    .last_prompt = 25000,
                                                    .last_estimate = 500,
                                                    .last_factor = 1.0f,
                                                    .factor = 1.0f };
   TEST_ASSERT_EQUAL_FLOAT(LLM_COMPACTION_FACTOR_MAX, llm_compaction_density(&short_one));
   /* A 345K-token range at that density fits a 1M compaction model. */
   TEST_ASSERT_TRUE(
       llm_compaction_fits_window((int)(150000 * llm_compaction_density(&cal)), 1000000));
}

/* A summary is sized to what it replaces, within bounds. */
static void test_summary_words_follow_the_input(void) {
   TEST_ASSERT_EQUAL_INT(LLM_COMPACTION_SUMMARY_WORDS_MIN, llm_compaction_summary_words(0));
   TEST_ASSERT_EQUAL_INT(LLM_COMPACTION_SUMMARY_WORDS_MIN, llm_compaction_summary_words(2000));
   TEST_ASSERT_EQUAL_INT(500, llm_compaction_summary_words(500 * LLM_COMPACTION_TOKENS_PER_WORD));
   /* A 1M-window conversation's range (~224k estimated): the most. */
   TEST_ASSERT_EQUAL_INT(LLM_COMPACTION_SUMMARY_WORDS_MAX, llm_compaction_summary_words(224000));
   /* The most, in characters, is far under what a summary may hold. */
   TEST_ASSERT_TRUE(LLM_COMPACTION_SUMMARY_WORDS_MAX * 8 < LLM_COMPACTION_SUMMARY_MAX);
}

/* The question beside the history counts once: not when the history already
 * ends with it (every bare completion passes it both ways). */
static void test_reply_input_counts_the_question_once(void) {
   struct json_object *hist = json_object_new_array();
   json_object_array_add(hist, make_msg("system", "You are DAWN."));
   TEST_ASSERT_EQUAL_INT(2, llm_compaction_question_tokens(hist, "12345678"));
   json_object_array_add(hist, make_msg("user", "12345678"));
   TEST_ASSERT_EQUAL_INT(0, llm_compaction_question_tokens(hist, "12345678"));
   TEST_ASSERT_EQUAL_INT(0, llm_compaction_question_tokens(hist, NULL));
   TEST_ASSERT_EQUAL_INT(2, llm_compaction_question_tokens(NULL, "12345678"));
   json_object_put(hist);
}

/* A large question, then a tool iteration: both requests count the question
 * once, so the samples that calibrate the density agree with each other (a
 * first request that counted it twice taught the density too low). */
static void test_request_estimate_counts_a_large_question_once(void) {
   static char question[40001];
   memset(question, 'q', sizeof(question) - 1);
   question[sizeof(question) - 1] = '\0';
   struct json_object *hist = json_object_new_array();
   json_object_array_add(hist, make_msg("system", "You are DAWN."));
   json_object_array_add(hist, make_msg("user", question)); /* the turn appended it */
   const int in_history = llm_compaction_estimate_range(hist, 0, 2);
   /* The first request also passes the question as input_text. */
   const int first = llm_compaction_request_estimate(hist, question);
   TEST_ASSERT_EQUAL_INT(in_history, first);
   /* The tool iteration: the call and its result appended, no input_text. */
   json_object_array_add(hist, make_msg("assistant", "Looking that up."));
   json_object_array_add(hist, make_msg("tool", "The result."));
   const int second = llm_compaction_request_estimate(hist, "");
   TEST_ASSERT_EQUAL_INT(llm_compaction_estimate_range(hist, 0, 4), second);
   /* It grew by the tool exchange alone (the range estimate rounds once over
    * its whole span, so allow a token), not by the 10,000-token question. */
   TEST_ASSERT_INT_WITHIN(1, llm_compaction_estimate_range(hist, 2, 4), second - first);
   /* A call whose history doesn't hold the question counts it beside it. */
   struct json_object *bare = json_object_new_array();
   json_object_array_add(bare, make_msg("system", "You are DAWN."));
   TEST_ASSERT_EQUAL_INT(llm_compaction_estimate_range(bare, 0, 1) + 10000,
                         llm_compaction_request_estimate(bare, question));
   json_object_put(bare);
   json_object_put(hist);
}

/* Tool definitions count until a measured request (which carried them) says
 * what the conversation weighs. */
static void test_reply_input_adds_the_tools_until_measured(void) {
   /* No conversation of its own: the estimate and the tools. */
   TEST_ASSERT_EQUAL_INT(155000, llm_compaction_reply_input(NULL, 130000, 25000));
   /* A conversation not yet measured: the same, or its last prompt if larger. */
   llm_compaction_calibration_t cal = { 0 };
   TEST_ASSERT_EQUAL_INT(155000, llm_compaction_reply_input(&cal, 130000, 25000));
   cal.last_prompt = 170000;
   TEST_ASSERT_EQUAL_INT(170000, llm_compaction_reply_input(&cal, 130000, 25000));
   /* Measured: the calibrated count, which has the tools already. */
   cal.known = true;
   cal.last_prompt = 150000;
   cal.last_estimate = 120000;
   cal.last_factor = 1.0f;
   cal.factor = 1.0f;
   TEST_ASSERT_EQUAL_INT(llm_compaction_calibrated_tokens(&cal, 130000),
                         llm_compaction_reply_input(&cal, 130000, 25000));
   TEST_ASSERT_EQUAL_INT(160000, llm_compaction_reply_input(&cal, 130000, 25000));
}

static void test_reply_room_holds_the_ceiling_to_the_window(void) {
   /* Room enough: unchanged. */
   TEST_ASSERT_EQUAL_INT(65536, llm_compaction_reply_room(65536, 1000000, 500000));
   /* 200K window, 100K in: less a 10% margin on the input (10000) and 2% of
    * the window (4000), 86000 left. */
   TEST_ASSERT_EQUAL_INT(86000, llm_compaction_reply_room(128000, 200000, 100000));
   /* 170K in: 200000 - 170000 - 17000 - 4000 = 9000. */
   TEST_ASSERT_EQUAL_INT(9000, llm_compaction_reply_room(64000, 200000, 170000));
   /* Without the 10% margin this would leave 4000; with it, under the floor. */
   TEST_ASSERT_EQUAL_INT(LLM_REPLY_ROOM_MIN, llm_compaction_reply_room(16384, 200000, 192000));
   /* Over the window already: the floor, not zero or negative. */
   TEST_ASSERT_EQUAL_INT(LLM_REPLY_ROOM_MIN, llm_compaction_reply_room(64000, 200000, 250000));
   /* A ceiling at or under the floor, or an unknown window: unchanged. */
   TEST_ASSERT_EQUAL_INT(512, llm_compaction_reply_room(512, 200000, 250000));
   TEST_ASSERT_EQUAL_INT(128000, llm_compaction_reply_room(128000, 0, 900000));
}

/* Whether @p msg has a summary part. */
static bool has_summary_part(struct json_object *msg) {
   struct json_object *content = NULL;
   if (!json_object_object_get_ex(msg, "content", &content) ||
       !json_object_is_type(content, json_type_array)) {
      return false;
   }
   for (size_t i = 0; i < json_object_array_length(content); i++) {
      if (llm_history_kind_of(json_object_array_get_idx(content, i)) == MESSAGE_KIND_SUMMARY) {
         return true;
      }
   }
   return false;
}

/* The summarizer's input: the summaries so far once, first, as context (of
 * kind summary); the range's messages without their own summary part or a
 * tool change; the history as it was. */
static void test_compaction_input_gives_the_earlier_summary_first(void) {
   struct json_object *h = json_object_new_array();
   json_object_array_add(h, make_msg("system", "s"));
   json_object_array_add(h, with_id(make_msg("user", "q1"), 10));
   json_object_array_add(h, with_id(make_msg("assistant", "a1"), 11));
   struct json_object *change = with_id(make_msg("system", "tools"), 12);
   json_object_object_add(change, "_kind", json_object_new_string("tool_change"));
   json_object_array_add(h, change);
   json_object_array_add(h, with_id(make_msg("user", "q2"), 13));
   json_object_array_add(h, with_id(make_msg("assistant", "a2"), 14));
   const llm_summary_entry_t old[] = { { .text = "old one", .depth = 1, .first = 2, .last = 5 },
                                       { .text = "old two", .first = 6, .last = 9 } };
   TEST_ASSERT_EQUAL_INT(1, llm_history_attach_summary(h, 1, old, 2, NULL));
   /* The part keeps its stack's entries, for the next compaction's leaf. */
   int holder = -1;
   TEST_ASSERT_TRUE(llm_history_summary_holder(h, 0, 6, &holder));
   TEST_ASSERT_EQUAL_INT(1, holder);
   TEST_ASSERT_FALSE(llm_history_summary_holder(h, 2, 6, &holder));
   llm_summary_entry_t *entries = NULL;
   int n_entries = 0;
   TEST_ASSERT_EQUAL_INT(SUCCESS, llm_history_summary_entries(json_object_array_get_idx(h, 1),
                                                              &entries, &n_entries));
   TEST_ASSERT_EQUAL_INT(2, n_entries);
   TEST_ASSERT_EQUAL_STRING("old one", entries[0].text);
   TEST_ASSERT_EQUAL_INT(1, entries[0].depth);
   TEST_ASSERT_EQUAL_INT64(2, entries[0].first);
   TEST_ASSERT_EQUAL_INT64(5, entries[0].last);
   TEST_ASSERT_EQUAL_STRING("old two", entries[1].text);
   TEST_ASSERT_EQUAL_INT(0, entries[1].depth);
   TEST_ASSERT_EQUAL_INT64(9, entries[1].last);
   free(entries);
   /* What it renders is the texts alone. */
   struct json_object *part = json_object_array_get_idx(
       json_object_object_get(json_object_array_get_idx(h, 1), "content"), 0);
   TEST_ASSERT_NOT_NULL(
       strstr(json_object_get_string(json_object_object_get(part, "text")), "old one\n\nold two"));

   struct json_object *in = llm_compaction_input(h, 1, 5);
   TEST_ASSERT_NOT_NULL(in);
   TEST_ASSERT_EQUAL_INT(3, (int)json_object_array_length(in));
   TEST_ASSERT_FALSE(has_summary_part(json_object_array_get_idx(in, 0)));
   TEST_ASSERT_EQUAL_INT64(10, llm_compaction_row_id(json_object_array_get_idx(in, 0)));
   TEST_ASSERT_EQUAL_INT64(13, llm_compaction_row_id(json_object_array_get_idx(in, 2)));
   TEST_ASSERT_TRUE(has_summary_part(json_object_array_get_idx(h, 1)));

   /* The summarizer's prompt: the summaries in their own block, then the
    * range from its first message on. */
   struct json_object *clean = llm_history_strip_internal(in);
   TEST_ASSERT_NOT_NULL(clean);
   char *prompt = llm_compaction_prompt(clean, "EARLIER", LLM_COMPACT_NORMAL, 200);
   TEST_ASSERT_NOT_NULL(prompt);
   const char *open = strstr(prompt, "---BEGIN-EARLIER-SUMMARIES-");
   const char *earlier = strstr(prompt, "EARLIER\n---END-EARLIER-SUMMARIES-");
   const char *conv = strstr(prompt, "---BEGIN-CONVERSATION-");
   TEST_ASSERT_NOT_NULL(open);
   TEST_ASSERT_NOT_NULL(earlier);
   TEST_ASSERT_NOT_NULL(conv);
   TEST_ASSERT_TRUE(open < earlier && earlier < conv);
   TEST_ASSERT_NOT_NULL(strstr(conv, "\"q1\""));
   TEST_ASSERT_NOT_NULL(strstr(conv, "\"a1\""));
   TEST_ASSERT_NOT_NULL(strstr(conv, "\"q2\""));
   TEST_ASSERT_NULL(strstr(prompt, "old one"));
   free(prompt);
   /* None: no block for them. */
   prompt = llm_compaction_prompt(clean, NULL, LLM_COMPACT_NORMAL, 200);
   TEST_ASSERT_NULL(strstr(prompt, "EARLIER-SUMMARIES"));
   TEST_ASSERT_NOT_NULL(strstr(prompt, "\"q1\""));
   free(prompt);
   json_object_put(clean);
   json_object_put(in);

   in = llm_compaction_input(h, 4, 6);
   TEST_ASSERT_EQUAL_INT(2, (int)json_object_array_length(in));
   TEST_ASSERT_EQUAL_INT64(13, llm_compaction_row_id(json_object_array_get_idx(in, 0)));
   json_object_put(in);
   json_object_put(h);
}

/* A stored node's rows found in a reloaded history, by id. */
static void test_rows_span_finds_a_nodes_rows(void) {
   struct json_object *h = json_object_new_array();
   json_object_array_add(h, make_msg("system", "s"));
   json_object_array_add(h, with_id(make_msg("user", "q1"), 10));
   json_object_array_add(h, with_id(make_msg("assistant", "a1"), 11));
   json_object_array_add(h, with_id(make_msg("user", "q2"), 13));
   json_object_array_add(h, with_id(make_msg("assistant", "a2"), 14));
   int start = 0;
   int end = 0;
   TEST_ASSERT_TRUE(llm_compaction_rows_span(h, 10, 11, &start, &end));
   TEST_ASSERT_EQUAL_INT(1, start);
   TEST_ASSERT_EQUAL_INT(3, end);
   /* A range whose ends were folded away still finds what is in it. */
   TEST_ASSERT_TRUE(llm_compaction_rows_span(h, 12, 20, &start, &end));
   TEST_ASSERT_EQUAL_INT(3, start);
   TEST_ASSERT_EQUAL_INT(5, end);
   TEST_ASSERT_FALSE(llm_compaction_rows_span(h, 20, 30, &start, &end));
   json_object_put(h);
}

/* =============================================================================
 * Condensing the summary stack (fan-in)
 * ============================================================================= */

/* A stack's entry of @p depth over rows @p first..@p last, @p chars long. */
static llm_summary_entry_t entry_of(char *buf, int chars, int depth, int64_t first, int64_t last) {
   memset(buf, 'x', (size_t)chars);
   buf[chars] = '\0';
   return (llm_summary_entry_t){ .text = buf, .depth = depth, .first = first, .last = last };
}

/* The budget: 3% of the window, never under eight full summaries. */
static void test_stack_budget_is_a_share_of_the_window_with_a_floor(void) {
   const int floor = LLM_SUMMARY_STACK_MIN_LEAVES * LLM_COMPACTION_SUMMARY_WORDS_MAX *
                     LLM_COMPACTION_CHARS_PER_WORD / 4;
   TEST_ASSERT_EQUAL_INT(18000, floor);
   TEST_ASSERT_EQUAL_INT(30000, llm_compaction_stack_budget(1000000));
   TEST_ASSERT_EQUAL_INT(floor, llm_compaction_stack_budget(128000));
   TEST_ASSERT_EQUAL_INT(floor, llm_compaction_stack_budget(0));
}

/* The oldest run of four at the lowest depth that has one. */
static void test_fanin_picks_the_oldest_at_the_lowest_depth(void) {
   static char b[8][4];
   llm_summary_entry_t s[8];
   const int depths[] = { 2, 1, 1, 1, 1, 0, 0, 0 };
   for (int i = 0; i < 8; i++) {
      s[i] = entry_of(b[i], 1, depths[i], i, i);
   }
   TEST_ASSERT_EQUAL_INT(1, llm_compaction_fanin_at(s, 8)); /* depth 0 has three */
   s[7].depth = 0;
   llm_summary_entry_t more[9];
   memcpy(more, s, sizeof(s));
   more[8] = entry_of(b[0], 1, 0, 8, 8);
   TEST_ASSERT_EQUAL_INT(5, llm_compaction_fanin_at(more, 9)); /* now depth 0 has four */
   const int leaves[] = { 1, 0, 0, 0, 0, 0 };
   for (int i = 0; i < 6; i++) {
      s[i].depth = leaves[i];
   }
   TEST_ASSERT_EQUAL_INT(1, llm_compaction_fanin_at(s, 6)); /* the oldest four leaves */
   TEST_ASSERT_EQUAL_INT(-1, llm_compaction_fanin_at(s, 3));
}

static int s_condense_calls;
static char *condense_stub(struct json_object *texts,
                           const char *context,
                           const llm_condensed_t *node,
                           void *ctx) {
   (void)context;
   s_condense_calls++;
   TEST_ASSERT_EQUAL_INT(LLM_SUMMARY_FANIN, (int)json_object_array_length(texts));
   char out[64];
   snprintf(out, sizeof(out), "[Summary %lld-%lld]\nC", (long long)node->first,
            (long long)node->last);
   return ctx ? NULL : strdup(out);
}

/* Over its budget: the oldest four leaves become one node a depth above, over
 * their span, again while it is still over; a failed call stops it. */
static void test_condense_repeats_while_over_budget(void) {
   static char b[21][6001];
   llm_summary_entry_t s[21];
   for (int i = 0; i < 21; i++) {
      s[i] = entry_of(b[i], 6000, 0, 10 * i + 1, 10 * i + 9); /* 1505 tokens each */
   }
   int n = 21;
   llm_condensed_t out[21];
   s_condense_calls = 0;
   /* 21 x 1505 is over a 1M window's 30000; one condensing brings it under. */
   const int made = llm_compaction_condense(s, &n, 1000000, condense_stub, NULL, out);
   TEST_ASSERT_EQUAL_INT(1, made);
   TEST_ASSERT_EQUAL_INT(1, s_condense_calls);
   TEST_ASSERT_EQUAL_INT(18, n);
   TEST_ASSERT_EQUAL_INT(0, out[0].at);
   TEST_ASSERT_EQUAL_INT(1, out[0].depth);
   TEST_ASSERT_EQUAL_INT64(1, out[0].first);
   TEST_ASSERT_EQUAL_INT64(39, out[0].last);
   TEST_ASSERT_EQUAL_STRING(out[0].text, s[0].text);
   TEST_ASSERT_EQUAL_INT(1, s[0].depth);
   TEST_ASSERT_EQUAL_INT64(41, s[1].first);
   free(out[0].text);

   /* 16 on a 128K window (the 18000 floor): twice, the second over the next
    * four leaves (the condensed node stays as it is). */
   for (int i = 0; i < 16; i++) {
      s[i] = entry_of(b[i], 6000, 0, 10 * i + 1, 10 * i + 9);
   }
   n = 16;
   const int again = llm_compaction_condense(s, &n, 128000, condense_stub, NULL, out);
   TEST_ASSERT_EQUAL_INT(2, again);
   TEST_ASSERT_EQUAL_INT(10, n);
   TEST_ASSERT_EQUAL_INT(1, out[1].at);
   TEST_ASSERT_EQUAL_INT64(41, out[1].first);
   TEST_ASSERT_EQUAL_INT64(79, out[1].last);
   TEST_ASSERT_TRUE(llm_compaction_stack_tokens(s, n) <= llm_compaction_stack_budget(128000));
   free(out[0].text);
   free(out[1].text);

   /* Under budget: none; a failed call: none, the stack as it was. */
   n = 4;
   TEST_ASSERT_EQUAL_INT(0, llm_compaction_condense(s + 6, &n, 128000, condense_stub, NULL, out));
   for (int i = 0; i < 16; i++) {
      s[i] = entry_of(b[i], 6000, 0, 10 * i + 1, 10 * i + 9);
   }
   n = 16;
   TEST_ASSERT_EQUAL_INT(0, llm_compaction_condense(s, &n, 128000, condense_stub, (void *)1, out));
   TEST_ASSERT_EQUAL_INT(16, n);
   TEST_ASSERT_EQUAL_INT(0, s[0].depth);
}

/* A summary of summaries: one normal call in the words their size gives, made
 * safe as any summary; a failed call is no summary (no shorter one). */
static int s_texts_words;
static char *texts_stub(struct json_object *to_summarize,
                        const char *context,
                        llm_compaction_level_t level,
                        int words,
                        void *ctx) {
   (void)to_summarize, (void)context;
   TEST_ASSERT_EQUAL_INT(LLM_COMPACT_NORMAL, level);
   s_texts_words = words;
   return ctx ? NULL : strdup("Condensed.");
}

static void test_summarize_texts_is_one_normal_summary(void) {
   struct json_object *texts = json_object_new_array();
   static char big[40001];
   memset(big, 'x', 40000);
   json_object_array_add(texts, make_msg("summary", big));
   char *out = llm_compaction_summarize_texts(texts, NULL, NULL, texts_stub, NULL);
   TEST_ASSERT_EQUAL_STRING("Condensed.", out);
   TEST_ASSERT_EQUAL_INT(llm_compaction_condensed_words(10005), s_texts_words);
   free(out);
   TEST_ASSERT_NULL(llm_compaction_summarize_texts(texts, NULL, NULL, texts_stub, (void *)1));
   json_object_put(texts);
}

/* A summary that is a message of its own (no question after it) leaves
 * nothing to summarize: the input skips it rather than send an empty one. */
static void test_compaction_input_skips_a_summary_alone(void) {
   struct json_object *h = json_object_new_array();
   json_object_array_add(h, make_msg("system", "prompt"));
   json_object_array_add(h, make_msg("assistant", "A0"));
   const llm_summary_entry_t e = { .text = "[Summary]\nS." };
   TEST_ASSERT_TRUE(llm_history_attach_summary(h, 1, &e, 1, NULL) >= 0);
   struct json_object *input = llm_compaction_input(h, 1, (int)json_object_array_length(h));
   TEST_ASSERT_EQUAL_INT(1, (int)json_object_array_length(input));
   TEST_ASSERT_NULL(strstr(json_object_to_json_string(input), "Summary"));
   json_object_put(input);
   json_object_put(h);
}

/* A condensed summary keeps half the words it replaces, within the L1 bounds:
 * four full leaves come out as one full summary, never a sliver. */
/* A leaf made on the cached prompt is kept as the ladder would keep its L1:
 * fitting the target with what is kept, or what is kept past it alone;
 * neutralized as every summary is. */
static void test_a_cached_leaf_is_kept_as_l1_would_be(void) {
   bool over = true;
   char *kept = llm_compaction_leaf_taken(strdup("Short."), 100, 1000, NULL, &over);
   TEST_ASSERT_EQUAL_STRING("Short.", kept);
   TEST_ASSERT_FALSE(over);
   free(kept);
   char *long_text = malloc(8001);
   TEST_ASSERT_NOT_NULL(long_text);
   memset(long_text, 'a', 8000);
   long_text[8000] = '\0';
   TEST_ASSERT_NULL(llm_compaction_leaf_taken(strdup(long_text), 100, 1000, NULL, &over));
   TEST_ASSERT_TRUE(over); /* the ladder goes on from L2 */
   char *past = llm_compaction_leaf_taken(long_text, 1000, 1000, NULL,
                                          &over); /* the kept part is past it */
   TEST_ASSERT_NOT_NULL(past);
   TEST_ASSERT_FALSE(over);
   free(past);
   TEST_ASSERT_NULL(llm_compaction_leaf_taken(NULL, 0, 1000, NULL, &over));
   TEST_ASSERT_FALSE(over); /* no summary at all: the ladder from L1 */
}

/* The ladder starts where it is told: after an L1 made elsewhere was too
 * long, at L2. */
static void test_summarize_starts_at_the_level_given(void) {
   struct json_object *h = two_messages();
   fake_summarizer_t f = { .reply = { "short summary", "bullets" } };
   llm_compaction_level_t level = LLM_COMPACT_AGGRESSIVE;
   char *s = llm_compaction_summarize(h, NULL, 0, 10000, NULL, fake_summarize, &f, NULL, &level);
   TEST_ASSERT_EQUAL_STRING("bullets", s);
   TEST_ASSERT_EQUAL_INT(LLM_COMPACT_AGGRESSIVE, level);
   TEST_ASSERT_EQUAL_INT(1, f.calls);
   free(s);
   json_object_put(h);
}

/* The instruction names the first kept question by its opening words, the
 * user's own only, and only when no other question opens with them. */
static void test_the_kept_question_is_quoted_when_it_is_one_place(void) {
   struct json_object *h = json_object_new_array();
   json_object_array_add(h, make_msg("user", "Thanks"));
   json_object_array_add(h, make_msg("assistant", "Any time."));
   json_object_array_add(h, make_msg("user", "What's   the weather\nin Atlanta tomorrow?"));
   json_object_array_add(h, make_msg("assistant", "Rain."));
   json_object_array_add(h, make_msg("user", "Thanks"));
   char quote[LLM_COMPACTION_QUOTE_MAX];
   TEST_ASSERT_TRUE(llm_compaction_kept_quote(h, 2, quote, sizeof(quote)));
   TEST_ASSERT_EQUAL_STRING("What's the weather in Atlanta tomorrow?", quote);
   /* A repeated short question: two places it could stop. */
   TEST_ASSERT_FALSE(llm_compaction_kept_quote(h, 4, quote, sizeof(quote)));
   TEST_ASSERT_EQUAL_STRING("", quote);
   TEST_ASSERT_FALSE(llm_compaction_kept_quote(h, 0, quote, sizeof(quote)));
   /* Another that opens with the same words, any case, reads the same. */
   json_object_array_add(h,
                         make_msg("user", "what's the weather in Atlanta tomorrow? And Friday?"));
   TEST_ASSERT_FALSE(llm_compaction_kept_quote(h, 2, quote, sizeof(quote)));
   /* Punctuation doesn't hide a match: "Yes" against "Yes, please" or "Yes!". */
   struct json_object *y = json_object_new_array();
   json_object_array_add(y, make_msg("user", "Yes, please"));
   json_object_array_add(y, make_msg("user", "Yes!"));
   json_object_array_add(y, make_msg("user", "Yesterday was fine"));
   TEST_ASSERT_FALSE(llm_compaction_kept_quote(y, 1, quote, sizeof(quote)));
   /* ...but a longer word that starts the same isn't one. */
   struct json_object *z = json_object_new_array();
   json_object_array_add(z, make_msg("user", "Yesterday was fine"));
   json_object_array_add(z, make_msg("user", "Yes"));
   TEST_ASSERT_TRUE(llm_compaction_kept_quote(z, 1, quote, sizeof(quote)));
   json_object_put(y);
   json_object_put(z);
   /* A reply is no question; past the end is none. */
   TEST_ASSERT_FALSE(llm_compaction_kept_quote(h, 3, quote, sizeof(quote)));
   TEST_ASSERT_FALSE(llm_compaction_kept_quote(h, 9, quote, sizeof(quote)));
   /* A long one is cut; one that shares only its first words doesn't count. */
   struct json_object *g = json_object_new_array();
   json_object_array_add(g, make_msg("user", "one two three four five six seven eight nine ten "
                                             "eleven twelve thirteen"));
   json_object_array_add(g, make_msg("user", "one two three"));
   TEST_ASSERT_TRUE(llm_compaction_kept_quote(g, 0, quote, sizeof(quote)));
   TEST_ASSERT_EQUAL_STRING("one two three four five six seven eight nine ten eleven twelve...",
                            quote);
   json_object_put(g);
   json_object_put(h);
}

static void test_condensed_words_keep_half(void) {
   const int full_leaf_tokens = LLM_COMPACTION_SUMMARY_WORDS_MAX * LLM_COMPACTION_CHARS_PER_WORD /
                                4;
   TEST_ASSERT_EQUAL_INT(LLM_COMPACTION_SUMMARY_WORDS_MAX,
                         llm_compaction_condensed_words(LLM_SUMMARY_FANIN * full_leaf_tokens));
   TEST_ASSERT_EQUAL_INT(LLM_COMPACTION_SUMMARY_WORDS_MAX / 2,
                         llm_compaction_condensed_words(full_leaf_tokens));
   TEST_ASSERT_EQUAL_INT(LLM_COMPACTION_SUMMARY_WORDS_MIN, llm_compaction_condensed_words(10));
}

int main(void) {
   UNITY_BEGIN();
   RUN_TEST(test_condensed_words_keep_half);
   RUN_TEST(test_compaction_input_gives_the_earlier_summary_first);
   RUN_TEST(test_rows_span_finds_a_nodes_rows);
   RUN_TEST(test_compact_deterministic_basic);
   RUN_TEST(test_reply_room_holds_the_ceiling_to_the_window);
   RUN_TEST(test_reply_input_counts_the_question_once);
   RUN_TEST(test_request_estimate_counts_a_large_question_once);
   RUN_TEST(test_reply_input_adds_the_tools_until_measured);
   RUN_TEST(test_compact_deterministic_budget);
   RUN_TEST(test_compact_deterministic_empty);
   RUN_TEST(test_compact_deterministic_single);
   RUN_TEST(test_compact_deterministic_many_messages);
   RUN_TEST(test_calculate_target_normal);
   RUN_TEST(test_calculate_target_low_threshold);
   RUN_TEST(test_calculate_target_high_threshold);
   RUN_TEST(test_calculate_target_below_clamp);
   RUN_TEST(test_estimate_tokens_range);
   RUN_TEST(test_estimate_counts_claude_tool_result);
   RUN_TEST(test_level_ordering);
   RUN_TEST(test_compaction_range_claude_tool_turn);
   RUN_TEST(test_compaction_range_keeps_context_with_its_turn);
   RUN_TEST(test_compaction_range_cuts_at_an_envelope_question);
   RUN_TEST(test_the_density_is_learned_from_growth);
   RUN_TEST(test_a_request_is_fixed_part_plus_density);
   RUN_TEST(test_a_density_above_average_still_meets_the_measured_count);
   RUN_TEST(test_summary_words_follow_the_input);
   RUN_TEST(test_a_summary_input_fits_a_window);
   RUN_TEST(test_a_summary_input_reads_at_the_average_density);
   RUN_TEST(test_drop_leading_results);
   RUN_TEST(test_summarize_uses_a_fitting_l1);
   RUN_TEST(test_summarize_falls_through_to_l3);
   RUN_TEST(test_a_large_range_keeps_its_words_at_every_level);
   RUN_TEST(test_the_summaries_so_far_are_context);
   RUN_TEST(test_a_kept_part_over_the_target_takes_the_first_summary);
   RUN_TEST(test_summary_input_marks_a_stopped_reply);
   RUN_TEST(test_summarize_stops_when_cancelled);
   RUN_TEST(test_stack_budget_is_a_share_of_the_window_with_a_floor);
   RUN_TEST(test_fanin_picks_the_oldest_at_the_lowest_depth);
   RUN_TEST(test_condense_repeats_while_over_budget);
   RUN_TEST(test_summarize_texts_is_one_normal_summary);
   RUN_TEST(test_a_cached_leaf_is_kept_as_l1_would_be);
   RUN_TEST(test_summarize_starts_at_the_level_given);
   RUN_TEST(test_the_kept_question_is_quoted_when_it_is_one_place);
   RUN_TEST(test_compaction_input_skips_a_summary_alone);
   return UNITY_END();
}
