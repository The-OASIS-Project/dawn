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
 * Conversation links: the parse, the rewrite and the title clean (no database).
 */

#include <stdlib.h>
#include <string.h>

#include "core/conv_refs.h"
#include "unity.h"

void setUp(void) {
}
void tearDown(void) {
}

#define MAX_LINKS 16

static int parse(const char *text, conv_ref_link_t *out) {
   conv_ref_scan_t scan;
   conv_refs_scan_init(&scan);
   int n = 0;
   while (n < MAX_LINKS && conv_refs_next(text, &scan, &out[n])) {
      n++;
   }
   return n;
}

static void expect_words(const char *text, const conv_ref_link_t *l, const char *words) {
   TEST_ASSERT_EQUAL_size_t(strlen(words), l->words_len);
   TEST_ASSERT_EQUAL_MEMORY(words, text + l->words, l->words_len);
}

/* Rewrites every link to its words. */
static conv_ref_action_t all_words(const conv_ref_link_t *l, void *ctx) {
   (void)l;
   (void)ctx;
   return CONV_REF_WORDS;
}

static conv_ref_action_t drop_msgs(const conv_ref_link_t *l, void *ctx) {
   (void)l;
   (void)ctx;
   return CONV_REF_DROP_MSG;
}

static void expect_rewrite(const char *in, conv_ref_decide_fn fn, const char *expected) {
   char *out = conv_refs_rewrite(in, fn, NULL);
   TEST_ASSERT_NOT_NULL(out);
   TEST_ASSERT_EQUAL_STRING(expected, out);
   free(out);
}

static void test_plain_link(void) {
   const char *t = "See [the reactor chat](conversation:1234) for that.";
   conv_ref_link_t l[MAX_LINKS];
   TEST_ASSERT_EQUAL_INT(1, parse(t, l));
   TEST_ASSERT_EQUAL_INT64(1234, l[0].conv_id);
   TEST_ASSERT_EQUAL_INT64(0, l[0].msg_id);
   TEST_ASSERT_EQUAL_size_t(0, l[0].msg_at);
   expect_words(t, &l[0], "the reactor chat");
   TEST_ASSERT_EQUAL_size_t(4, l[0].start);
   TEST_ASSERT_EQUAL_CHAR(')', t[l[0].end - 1]);
}

static void test_link_with_message(void) {
   const char *t = "[there](conversation:12#5012)";
   conv_ref_link_t l[MAX_LINKS];
   TEST_ASSERT_EQUAL_INT(1, parse(t, l));
   TEST_ASSERT_EQUAL_INT64(12, l[0].conv_id);
   TEST_ASSERT_EQUAL_INT64(5012, l[0].msg_id);
   TEST_ASSERT_EQUAL_CHAR('#', t[l[0].msg_at]);
   TEST_ASSERT_EQUAL_size_t(strlen(t), l[0].end);
}

static void test_several_links_and_repeats(void) {
   const char *t = "[a](conversation:1), [b](conversation:2#3) and [a again](conversation:1).";
   conv_ref_link_t l[MAX_LINKS];
   TEST_ASSERT_EQUAL_INT(3, parse(t, l));
   TEST_ASSERT_EQUAL_INT64(1, l[0].conv_id);
   TEST_ASSERT_EQUAL_INT64(2, l[1].conv_id);
   TEST_ASSERT_EQUAL_INT64(3, l[1].msg_id);
   TEST_ASSERT_EQUAL_INT64(1, l[2].conv_id);
   expect_words(t, &l[2], "a again");
}

static void test_nested_brackets_in_words(void) {
   const char *t = "Open [the [old] chat](conversation:5).";
   conv_ref_link_t l[MAX_LINKS];
   TEST_ASSERT_EQUAL_INT(1, parse(t, l));
   expect_words(t, &l[0], "the [old] chat");
   expect_rewrite(t, all_words, "Open the [old] chat.");
}

/* A bracket after an odd run of backslashes is literal text to a Markdown
 * renderer: it opens no link (nor closes one); after an even run it does. */
static void test_escaped_bracket_is_no_link(void) {
   conv_ref_link_t l[MAX_LINKS];
   TEST_ASSERT_EQUAL_INT(0, parse("\\[x](conversation:5)", l));
   TEST_ASSERT_EQUAL_INT(0, parse("[x\\](conversation:5)", l));
   expect_rewrite("a \\[x](conversation:5) b", all_words, "a \\[x](conversation:5) b");
   const char *t = "\\\\[x](conversation:5)";
   TEST_ASSERT_EQUAL_INT(1, parse(t, l));
   expect_words(t, &l[0], "x");
   /* An escaped "[" inside the words is not their opener. */
   t = "[a \\[b](conversation:5)";
   TEST_ASSERT_EQUAL_INT(1, parse(t, l));
   expect_words(t, &l[0], "a \\[b");
}

/* Every malformed target is no link: left as written. */
static void test_malformed_targets(void) {
   static const char *const bad[] = {
      "[x](conversation:abc)",
      "[x](conversation:-5)",
      "[x](conversation:+5)",
      "[x](conversation:)",
      "[x](conversation:0)",
      "[x](conversation:05)",
      "[x](conversation:1234567890123456789)", /* 19 digits */
      "[x](conversation:5x)",
      "[x](conversation:5 \"title\")",
      "[x](conversation:5?a=1)",
      "[x](conversation%3A5)",
      "[x](conversation:5#)",
      "[x](conversation:5#a)",
      "[x](conversation:5#05)",
      "[x](Conversation:5)",
      "[x](CONVERSATION:5)",
      "[x](conversation:5",
      "[](conversation:5)",
      "![x](conversation:5)",
      "<conversation:5>",
      "[x](<conversation:5>)",
      "x](conversation:5)",
      "[x\ny](conversation:5)",
   };
   for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
      conv_ref_link_t l[MAX_LINKS];
      TEST_ASSERT_EQUAL_INT_MESSAGE(0, parse(bad[i], l), bad[i]);
      expect_rewrite(bad[i], all_words, bad[i]);
   }
}

static void test_eighteen_digits_is_the_limit(void) {
   const char *t = "[x](conversation:123456789012345678)";
   conv_ref_link_t l[MAX_LINKS];
   TEST_ASSERT_EQUAL_INT(1, parse(t, l));
   TEST_ASSERT_EQUAL_INT64(123456789012345678LL, l[0].conv_id);
}

static void test_code_span_and_fence_left_alone(void) {
   const char *span = "Write `[x](conversation:5)` to link, like [this](conversation:6).";
   conv_ref_link_t l[MAX_LINKS];
   TEST_ASSERT_EQUAL_INT(1, parse(span, l));
   TEST_ASSERT_EQUAL_INT64(6, l[0].conv_id);
   expect_rewrite(span, all_words, "Write `[x](conversation:5)` to link, like this.");

   const char *fence = "Example:\n```\n[x](conversation:5)\n```\nand [y](conversation:7)";
   TEST_ASSERT_EQUAL_INT(1, parse(fence, l));
   TEST_ASSERT_EQUAL_INT64(7, l[0].conv_id);

   const char *tilde = "  ~~~md\n[x](conversation:5)\n```\n[z](conversation:8)\n~~~\n";
   TEST_ASSERT_EQUAL_INT(0, parse(tilde, l));

   /* A double-backtick span holds a single backtick. */
   const char *dbl = "``a ` [x](conversation:5)`` [y](conversation:9)";
   TEST_ASSERT_EQUAL_INT(1, parse(dbl, l));
   TEST_ASSERT_EQUAL_INT64(9, l[0].conv_id);
}

/* A backtick run with no closing run of its length before its paragraph ends
 * is literal text: what follows it is read, links included. */
static void test_unmatched_backtick_is_literal(void) {
   conv_ref_link_t l[MAX_LINKS];
   TEST_ASSERT_EQUAL_INT(1, parse("it`s [a](conversation:5)", l));
   TEST_ASSERT_EQUAL_INT64(5, l[0].conv_id);

   const char *para = "a ` stray [x](conversation:5)\n\n[y](conversation:6) `";
   TEST_ASSERT_EQUAL_INT(2, parse(para, l));
   TEST_ASSERT_EQUAL_INT64(5, l[0].conv_id);
   TEST_ASSERT_EQUAL_INT64(6, l[1].conv_id);

   /* A closer of another length doesn't close it, nor one past a blank line. */
   TEST_ASSERT_EQUAL_INT(1, parse("`` a ` [x](conversation:5)", l));
   TEST_ASSERT_EQUAL_INT(2, parse("` [x](conversation:5)\n\n` [y](conversation:6)", l));
   TEST_ASSERT_EQUAL_INT64(5, l[0].conv_id);

   /* A matched pair after an unmatched run is still code. */
   TEST_ASSERT_EQUAL_INT(1, parse("x`` y `[a](conversation:5)` [b](conversation:6)", l));
   TEST_ASSERT_EQUAL_INT64(6, l[0].conv_id);
}

/* The words don't reach back into a code span or an earlier link. */
static void test_words_stop_at_code_and_links(void) {
   const char *t = "[a](conversation:1)b](conversation:2)";
   conv_ref_link_t l[MAX_LINKS];
   TEST_ASSERT_EQUAL_INT(1, parse(t, l));
   TEST_ASSERT_EQUAL_INT64(1, l[0].conv_id);
}

static void test_words_length_bounded(void) {
   char t[600];
   memset(t, 'w', sizeof(t));
   t[0] = '[';
   const char tail[] = "](conversation:5)";
   /* 200 bytes of words: a link. */
   memcpy(t + 1 + CONV_REFS_WORDS_MAX, tail, sizeof(tail));
   conv_ref_link_t l[MAX_LINKS];
   TEST_ASSERT_EQUAL_INT(1, parse(t, l));
   /* 201: none. */
   memset(t, 'w', sizeof(t));
   t[0] = '[';
   memcpy(t + 2 + CONV_REFS_WORDS_MAX, tail, sizeof(tail));
   TEST_ASSERT_EQUAL_INT(0, parse(t, l));
}

/* A long text of near-links parses in one pass and finds them all. */
static void test_long_text_bounded(void) {
   const char unit[] = "[[[[ ](conversation:x) `c` [w](conversation:3) ";
   const size_t reps = 20000;
   const size_t ulen = sizeof(unit) - 1;
   char *t = malloc(reps * ulen + 1);
   TEST_ASSERT_NOT_NULL(t);
   for (size_t i = 0; i < reps; i++) {
      memcpy(t + i * ulen, unit, ulen);
   }
   t[reps * ulen] = '\0';
   conv_ref_scan_t scan;
   conv_refs_scan_init(&scan);
   conv_ref_link_t l;
   size_t n = 0;
   while (conv_refs_next(t, &scan, &l)) {
      n++;
   }
   TEST_ASSERT_EQUAL_size_t(reps, n);
   free(t);
}

static void test_rewrite_drop_message(void) {
   expect_rewrite("go [there](conversation:12#5012) now", drop_msgs,
                  "go [there](conversation:12) now");
   expect_rewrite("go [there](conversation:12) now", drop_msgs, "go [there](conversation:12) now");
   expect_rewrite("[a](conversation:1) and [b](conversation:2#3).", all_words, "a and b.");
}

/* Only a text holding the link's target can hold a link. */
static void test_gate_needs_the_target(void) {
   TEST_ASSERT_FALSE(conv_refs_gate(NULL));
   TEST_ASSERT_FALSE(conv_refs_gate("plain text (conversation:5)"));
   TEST_ASSERT_TRUE(conv_refs_gate("[a](conversation:5)"));
}

/* Controls and invisible formatting go, a line break becomes a space, the cut
 * falls on a character. */
static void test_title_clean_strips_controls_and_caps(void) {
   char out[CONV_REFS_LABEL_SIZE];
   conv_refs_title_clean("Reactor\tnotes\r\nday\x01 two\x7f", out, sizeof(out));
   TEST_ASSERT_EQUAL_STRING("Reactor notes day two", out);
   /* C1, bidi override and isolate, zero-width space, word joiner, BOM go;
    * a zero-width joiner (emoji) stays. */
   conv_refs_title_clean("a\xc2\x85"
                         "b\xe2\x80\xae"
                         "c\xe2\x81\xa6"
                         "d\xe2\x80\x8b"
                         "e\xe2\x81\xa0"
                         "f\xef\xbb\xbf"
                         "g\xe2\x80\x8d"
                         "h",
                         out, sizeof(out));
   TEST_ASSERT_EQUAL_STRING("abcdefg\xe2\x80\x8dh", out);
   conv_refs_title_clean("", out, sizeof(out));
   TEST_ASSERT_EQUAL_STRING("", out);

   /* Capped on a character: 60 two-byte characters fit exactly; one more is cut. */
   char long_title[200] = { 0 };
   for (int i = 0; i < 61; i++) {
      memcpy(long_title + i * 2, "\xc3\xa9", 2);
   }
   conv_refs_title_clean(long_title, out, sizeof(out));
   TEST_ASSERT_EQUAL_size_t(CONV_REFS_TITLE_MAX + 3, strlen(out));
   TEST_ASSERT_EQUAL_STRING("...", out + CONV_REFS_TITLE_MAX);
   long_title[120] = '\0';
   conv_refs_title_clean(long_title, out, sizeof(out));
   TEST_ASSERT_EQUAL_STRING(long_title, out);
}

static void expect_clean_words(const char *in, const char *want) {
   char out[CONV_REFS_WORDS_SIZE];
   conv_refs_words_clean(in, strlen(in), out, sizeof(out));
   TEST_ASSERT_EQUAL_STRING(want, out);
}

/* Link words as a plain label: cleaned as a title is, every "*" and backtick
 * out, a "_" out only at a word's ends, white space collapsed and trimmed. */
static void test_words_clean(void) {
   expect_clean_words("the **reactor** plan", "the reactor plan");
   expect_clean_words("`config_env.c` split", "config_env.c split");
   expect_clean_words("_notes_ on __snake_case__", "notes on snake_case");
   expect_clean_words("  a\t*b*\xe2\x80\xae  c  ", "a b c");
   expect_clean_words("** ` __", "");

   /* Only the given bytes are read: the words of a link inside a longer text. */
   char out[CONV_REFS_WORDS_SIZE];
   conv_refs_words_clean("abc](conversation:5)", 3, out, sizeof(out));
   TEST_ASSERT_EQUAL_STRING("abc", out);

   /* Capped on a character: CONV_REFS_WORDS_MAX bytes fit; more is cut. */
   char long_words[CONV_REFS_WORDS_MAX + 3];
   for (int i = 0; i < (CONV_REFS_WORDS_MAX + 2) / 2; i++) {
      memcpy(long_words + i * 2, "\xc3\xa9", 2);
   }
   conv_refs_words_clean(long_words, CONV_REFS_WORDS_MAX, out, sizeof(out));
   TEST_ASSERT_EQUAL_size_t(CONV_REFS_WORDS_MAX, strlen(out));
   conv_refs_words_clean(long_words, CONV_REFS_WORDS_MAX + 2, out, sizeof(out));
   TEST_ASSERT_EQUAL_STRING("...", out + CONV_REFS_WORDS_MAX);
}

/* A shorter run inside a longer fence is code, not its end. */
static void test_longer_fence_not_closed_by_shorter(void) {
   const char *t = "````\n```\n[a](conversation:5)\n```\n````\n[b](conversation:6)";
   conv_ref_link_t l[MAX_LINKS];
   TEST_ASSERT_EQUAL_INT(1, parse(t, l));
   TEST_ASSERT_EQUAL_INT64(6, l[0].conv_id);
}

/* A fence line with text after its run opens a block; it never closes one. */
static void test_fence_with_text_after_does_not_close(void) {
   const char *t = "```\n``` c\n[a](conversation:5)\n```\n[b](conversation:6)";
   conv_ref_link_t l[MAX_LINKS];
   TEST_ASSERT_EQUAL_INT(1, parse(t, l));
   TEST_ASSERT_EQUAL_INT64(6, l[0].conv_id);
}

int main(void) {
   UNITY_BEGIN();
   RUN_TEST(test_plain_link);
   RUN_TEST(test_link_with_message);
   RUN_TEST(test_several_links_and_repeats);
   RUN_TEST(test_nested_brackets_in_words);
   RUN_TEST(test_escaped_bracket_is_no_link);
   RUN_TEST(test_malformed_targets);
   RUN_TEST(test_eighteen_digits_is_the_limit);
   RUN_TEST(test_code_span_and_fence_left_alone);
   RUN_TEST(test_unmatched_backtick_is_literal);
   RUN_TEST(test_words_stop_at_code_and_links);
   RUN_TEST(test_words_length_bounded);
   RUN_TEST(test_long_text_bounded);
   RUN_TEST(test_rewrite_drop_message);
   RUN_TEST(test_gate_needs_the_target);
   RUN_TEST(test_title_clean_strips_controls_and_caps);
   RUN_TEST(test_words_clean);
   RUN_TEST(test_longer_fence_not_closed_by_shorter);
   RUN_TEST(test_fence_with_text_after_does_not_close);
   return UNITY_END();
}
