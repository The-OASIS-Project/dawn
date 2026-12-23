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
 * Unit tests for request context on a history: loaded rows fold into their
 * question, the rows a question with context saves as, the predicate every
 * counter uses, and the copies that must never carry context (extraction,
 * summaries) or DAWN's own keys (the wire).
 */

#include <json-c/json.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "llm/llm_history_kind.h"
#include "llm/llm_history_rows.h"
#include "llm/llm_turn_blocks.h"
#include "prompts.h"
#include "unity.h"

void setUp(void) {
}
void tearDown(void) {
}

#define FLAGS (JSON_C_TO_STRING_PLAIN | JSON_C_TO_STRING_NOSLASHESCAPE)

static struct json_object *parse(const char *json) {
   struct json_object *obj = json_tokener_parse(json);
   TEST_ASSERT_NOT_NULL_MESSAGE(obj, json);
   return obj;
}

static void assert_json(const char *expected, struct json_object *obj) {
   TEST_ASSERT_EQUAL_STRING(expected, json_object_to_json_string_ext(obj, FLAGS));
}

/* Loaded rows: a turn's context rows (saved after its question) become the
 * question's leading parts, in row order. */
static void test_fold_puts_context_in_front_of_the_question(void) {
   struct json_object *h = parse(
       "[{\"role\":\"system\",\"content\":\"P\"},"
       "{\"role\":\"user\",\"content\":\"Hi\",\"id\":1},"
       "{\"role\":\"user\",\"content\":\"MEM\",\"_kind\":\"memory\",\"id\":2},"
       "{\"role\":\"user\",\"content\":\"CTX\",\"_kind\":\"turn_context\",\"id\":3},"
       "{\"role\":\"system\",\"content\":\"D\",\"_kind\":\"directive\",\"id\":4},"
       "{\"role\":\"assistant\",\"content\":\"Hello\",\"id\":5}]");
   TEST_ASSERT_EQUAL_INT(0, llm_history_fold_context(h, 0));
   assert_json("[{\"role\":\"system\",\"content\":\"P\"},"
               "{\"role\":\"user\",\"id\":1,\"content\":["
               "{\"type\":\"text\",\"text\":\"MEM\",\"_kind\":\"memory\"},"
               "{\"type\":\"text\",\"text\":\"CTX\",\"_kind\":\"turn_context\"},"
               "{\"type\":\"text\",\"text\":\"Hi\"}]},"
               "{\"role\":\"system\",\"content\":\"D\",\"_kind\":\"directive\",\"id\":4},"
               "{\"role\":\"assistant\",\"content\":\"Hello\",\"id\":5}]",
               h);
   TEST_ASSERT_FALSE(llm_history_is_context(json_object_array_get_idx(h, 1)));
   TEST_ASSERT_TRUE(llm_history_is_context(json_object_array_get_idx(h, 2)));
   json_object_put(h);
}

/* An image question keeps its parts after the context. */
static void test_fold_keeps_a_content_array_question(void) {
   struct json_object *h = parse(
       "[{\"role\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"what?\"},"
       "{\"type\":\"image_url\",\"image_url\":{\"url\":\"data:x\"}}]},"
       "{\"role\":\"user\",\"content\":\"CTX\",\"_kind\":\"turn_context\"}]");
   TEST_ASSERT_EQUAL_INT(0, llm_history_fold_context(h, 0));
   assert_json("[{\"role\":\"user\",\"content\":["
               "{\"type\":\"text\",\"text\":\"CTX\",\"_kind\":\"turn_context\"},"
               "{\"type\":\"text\",\"text\":\"what?\"},"
               "{\"type\":\"image_url\",\"image_url\":{\"url\":\"data:x\"}}]}]",
               h);
   json_object_put(h);
}

/* Context with no question since the last reply (the question's row wasn't
 * saved) stays a message of its own, made only of context, with its id. */
static void test_fold_leaves_orphan_context_alone(void) {
   struct json_object *h = parse(
       "[{\"role\":\"user\",\"content\":\"Q\"},"
       "{\"role\":\"assistant\",\"content\":\"A\"},"
       "{\"role\":\"user\",\"content\":\"MEM\",\"_kind\":\"memory\",\"id\":9},"
       "{\"role\":\"assistant\",\"content\":\"B\"}]");
   TEST_ASSERT_EQUAL_INT(0, llm_history_fold_context(h, 0));
   TEST_ASSERT_EQUAL_INT(4, (int)json_object_array_length(h));
   TEST_ASSERT_FALSE(llm_history_is_context(json_object_array_get_idx(h, 0)));
   TEST_ASSERT_TRUE(llm_history_is_context(json_object_array_get_idx(h, 2)));
   assert_json("{\"role\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"MEM\","
               "\"_kind\":\"memory\"}],\"id\":9}",
               json_object_array_get_idx(h, 2));
   json_object_put(h);
}

/* An envelope (a turn DAWN started) takes its context; a message of tool
 * results doesn't, and ends the turn's. */
static void test_fold_into_an_envelope_not_a_result(void) {
   struct json_object *h = parse(
       "[{\"role\":\"user\",\"content\":\"ENV\",\"_kind\":\"envelope\"},"
       "{\"role\":\"user\",\"content\":\"CTX\",\"_kind\":\"turn_context\"},"
       "{\"role\":\"user\",\"content\":[{\"type\":\"tool_result\",\"tool_use_id\":\"t\","
       "\"content\":\"r\"}]},"
       "{\"role\":\"user\",\"content\":\"CTX2\",\"_kind\":\"turn_context\"}]");
   TEST_ASSERT_EQUAL_INT(0, llm_history_fold_context(h, 0));
   TEST_ASSERT_EQUAL_INT(3, (int)json_object_array_length(h));
   TEST_ASSERT_EQUAL_INT(MESSAGE_KIND_ENVELOPE,
                         llm_history_kind_of(json_object_array_get_idx(h, 0)));
   TEST_ASSERT_TRUE(llm_history_has_context_parts(json_object_array_get_idx(h, 0)));
   TEST_ASSERT_TRUE(llm_history_is_context(json_object_array_get_idx(h, 2)));
   json_object_put(h);
}

/* A directive among a turn's context rows stays where it is; the context
 * still reaches the question. */
static void test_fold_passes_a_directive_through(void) {
   struct json_object *h = parse(
       "[{\"role\":\"user\",\"content\":\"Hi\"},"
       "{\"role\":\"system\",\"content\":\"D\",\"_kind\":\"directive\"},"
       "{\"role\":\"user\",\"content\":\"CTX\",\"_kind\":\"turn_context\"}]");
   TEST_ASSERT_EQUAL_INT(0, llm_history_fold_context(h, 0));
   TEST_ASSERT_EQUAL_INT(2, (int)json_object_array_length(h));
   TEST_ASSERT_TRUE(llm_history_has_context_parts(json_object_array_get_idx(h, 0)));
   TEST_ASSERT_EQUAL_INT(MESSAGE_KIND_DIRECTIVE,
                         llm_history_kind_of(json_object_array_get_idx(h, 1)));
   json_object_put(h);
}

/* An empty question adds no empty part. */
static void test_fold_empty_question(void) {
   struct json_object *h = parse(
       "[{\"role\":\"user\",\"content\":\"\",\"id\":6},"
       "{\"role\":\"user\",\"content\":\"CTX\",\"_kind\":\"turn_context\",\"id\":7}]");
   TEST_ASSERT_EQUAL_INT(0, llm_history_fold_context(h, 0));
   assert_json("[{\"role\":\"user\",\"id\":6,\"content\":["
               "{\"type\":\"text\",\"text\":\"CTX\",\"_kind\":\"turn_context\"}]}]",
               h);
   json_object_put(h);
}

/* Saving a folded question gives back the rows it was loaded from. */
static void test_rows_round_trip_a_question_with_context(void) {
   struct json_object *msg = parse(
       "{\"role\":\"user\",\"content\":["
       "{\"type\":\"text\",\"text\":\"MEM\",\"_kind\":\"memory\"},"
       "{\"type\":\"text\",\"text\":\"CTX\",\"_kind\":\"turn_context\"},"
       "{\"type\":\"text\",\"text\":\"Hi\"}]}");
   struct json_object *rows = json_object_new_array();
   TEST_ASSERT_EQUAL_INT(3, llm_history_rows_append(msg, rows));
   assert_json("[{\"role\":\"user\",\"content\":\"Hi\"},"
               "{\"role\":\"user\",\"content\":\"MEM\",\"_kind\":\"memory\"},"
               "{\"role\":\"user\",\"content\":\"CTX\",\"_kind\":\"turn_context\"}]",
               rows);
   /* And loading those rows folds them back. */
   TEST_ASSERT_EQUAL_INT(0, llm_history_fold_context(rows, 0));
   TEST_ASSERT_EQUAL_INT(1, (int)json_object_array_length(rows));
   assert_json(json_object_to_json_string_ext(msg, FLAGS), json_object_array_get_idx(rows, 0));
   json_object_put(rows);
   json_object_put(msg);
}

static void test_rows_carry_a_message_kind_and_skip_the_prefix(void) {
   struct json_object *directive = parse(
       "{\"role\":\"system\",\"content\":\"D\",\"_kind\":\"directive\"}");
   struct json_object *prefix = parse(
       "{\"role\":\"system\",\"content\":\"P\",\"_kind\":\"prefix\"}");
   struct json_object *rows = json_object_new_array();
   TEST_ASSERT_EQUAL_INT(1, llm_history_rows_append(directive, rows));
   TEST_ASSERT_EQUAL_INT(0, llm_history_rows_append(prefix, rows));
   assert_json("[{\"role\":\"system\",\"content\":\"D\",\"_kind\":\"directive\"}]", rows);
   json_object_put(rows);
   json_object_put(directive);
   json_object_put(prefix);
}

/* Extraction and summaries never see request context. */
static void test_strip_internal_drops_context(void) {
   struct json_object *h = parse(
       "[{\"role\":\"system\",\"content\":\"D\",\"_kind\":\"directive\"},"
       "{\"role\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"MEM\",\"_kind\":\"memory\"},"
       "{\"type\":\"text\",\"text\":\"Hi\"}]},"
       "{\"role\":\"user\",\"content\":\"ENV\",\"_kind\":\"envelope\"},"
       "{\"role\":\"assistant\",\"content\":\"Hello\"}]");
   struct json_object *clean = llm_history_strip_internal(h);
   TEST_ASSERT_NOT_NULL(clean);
   assert_json("[{\"role\":\"user\",\"content\":\"Hi\"},"
               "{\"role\":\"assistant\",\"content\":\"Hello\"}]",
               clean);
   /* The history itself is untouched. */
   TEST_ASSERT_EQUAL_INT(4, (int)json_object_array_length(h));

   json_object_put(clean);
   json_object_put(h);
}

/* The wire copy removes DAWN's keys from content parts too, without touching
 * the history's parts. */
static void test_wire_copy_strips_part_keys(void) {
   struct json_object *h = parse(
       "[{\"role\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"CTX\",\"_kind\":"
       "\"turn_context\"},{\"type\":\"text\",\"text\":\"Hi\"}]}]");
   struct json_object *wire = llm_history_wire_copy(h);
   assert_json("[{\"role\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"CTX\"},"
               "{\"type\":\"text\",\"text\":\"Hi\"}]}]",
               wire);
   TEST_ASSERT_TRUE(llm_history_has_context_parts(json_object_array_get_idx(h, 0)));
   json_object_put(wire);
   json_object_put(h);
}

/* Rows saved naming their question go with it, whatever landed between:
 * another writer's exchange, even another turn's question. */
static void test_fold_attaches_anchored_rows_by_id(void) {
   struct json_object *h = parse(
       "[{\"role\":\"user\",\"content\":\"Q\",\"id\":1},"
       "{\"role\":\"user\",\"content\":\"Other\",\"id\":2},"
       "{\"role\":\"assistant\",\"content\":\"A2\",\"id\":3},"
       "{\"role\":\"user\",\"content\":\"CTX\",\"_kind\":\"turn_context\",\"_context_of\":1,"
       "\"id\":4},"
       "{\"role\":\"system\",\"content\":\"D\",\"_kind\":\"directive\",\"_context_of\":1,"
       "\"id\":5},"
       "{\"role\":\"assistant\",\"content\":\"A\",\"id\":6}]");
   TEST_ASSERT_EQUAL_INT(0, llm_history_fold_context(h, 0));
   assert_json("[{\"role\":\"user\",\"id\":1,\"content\":["
               "{\"type\":\"text\",\"text\":\"CTX\",\"_kind\":\"turn_context\"},"
               "{\"type\":\"text\",\"text\":\"Q\"}]},"
               "{\"role\":\"system\",\"content\":\"D\",\"_kind\":\"directive\",\"_context_of\":1,"
               "\"id\":5},"
               "{\"role\":\"user\",\"content\":\"Other\",\"id\":2},"
               "{\"role\":\"assistant\",\"content\":\"A2\",\"id\":3},"
               "{\"role\":\"assistant\",\"content\":\"A\",\"id\":6}]",
               h);
   json_object_put(h);
}

/* A question left out of the load (past a compaction point) takes its rows
 * with it: they never become an orphan or another question's context. */
static void test_fold_drops_rows_of_an_unloaded_question(void) {
   struct json_object *h = parse(
       "[{\"role\":\"user\",\"content\":\"CTX\",\"_kind\":\"turn_context\",\"_context_of\":7,"
       "\"id\":9},"
       "{\"role\":\"assistant\",\"content\":\"A\",\"id\":10},"
       "{\"role\":\"user\",\"content\":\"Q\",\"id\":11}]");
   TEST_ASSERT_EQUAL_INT(0, llm_history_fold_context(h, 0));
   assert_json("[{\"role\":\"assistant\",\"content\":\"A\",\"id\":10},"
               "{\"role\":\"user\",\"content\":\"Q\",\"id\":11}]",
               h);
   json_object_put(h);
}

/* An envelope's context (untrusted text) comes back as a message of its own
 * just before it, never inside it. */
static void test_fold_keeps_an_envelopes_context_apart(void) {
   struct json_object *h = parse(
       "[{\"role\":\"user\",\"content\":\"JOB OUTPUT\",\"_kind\":\"envelope\",\"id\":5},"
       "{\"role\":\"user\",\"content\":\"CTX\",\"_kind\":\"turn_context\",\"_context_of\":5,"
       "\"id\":6},"
       "{\"role\":\"assistant\",\"content\":\"A\",\"id\":7}]");
   TEST_ASSERT_EQUAL_INT(0, llm_history_fold_context(h, 0));
   assert_json("[{\"role\":\"user\",\"content\":["
               "{\"type\":\"text\",\"text\":\"CTX\",\"_kind\":\"turn_context\"}]},"
               "{\"role\":\"user\",\"content\":\"JOB OUTPUT\",\"_kind\":\"envelope\",\"id\":5},"
               "{\"role\":\"assistant\",\"content\":\"A\",\"id\":7}]",
               h);
   json_object_put(h);
}

/* A turn's notes move into its question, after its context and before the
 * user's words; a tool change stays where it is, and the history itself is
 * untouched. */
static void test_notes_go_before_the_words(void) {
   const char *in = "[{\"role\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"CTX\","
                    "\"_kind\":\"turn_context\"},{\"type\":\"text\",\"text\":\"Hi\"}],\"id\":1},"
                    "{\"role\":\"system\",\"content\":\"I\",\"_kind\":\"instruction\"},"
                    "{\"role\":\"system\",\"content\":\"D\",\"_kind\":\"directive\"},"
                    "{\"role\":\"system\",\"content\":\"T\",\"_kind\":\"tool_change\"},"
                    "{\"role\":\"assistant\",\"content\":\"Hello\"}]";
   struct json_object *h = parse(in);
   struct json_object *out = llm_history_notes_before_words(h);
   TEST_ASSERT_NOT_NULL(out);
   assert_json("[{\"role\":\"user\",\"id\":1,\"content\":["
               "{\"type\":\"text\",\"text\":\"CTX\",\"_kind\":\"turn_context\"},"
               "{\"type\":\"text\",\"text\":\"[Operator note] I\",\"_kind\":\"instruction\"},"
               "{\"type\":\"text\",\"text\":\"[Operator note] D\",\"_kind\":\"directive\"},"
               "{\"type\":\"text\",\"text\":\"Hi\"}]},"
               "{\"role\":\"system\",\"content\":\"T\",\"_kind\":\"tool_change\"},"
               "{\"role\":\"assistant\",\"content\":\"Hello\"}]",
               out);
   struct json_object *same = parse(in);
   assert_json(json_object_to_json_string_ext(same, FLAGS), h);
   json_object_put(same);
   json_object_put(out);
   json_object_put(h);
}

/* A question that is plain text becomes parts: the note, then the words. */
static void test_notes_before_a_plain_question(void) {
   struct json_object *h = parse(
       "[{\"role\":\"user\",\"content\":\"Turn it up\"},"
       "{\"role\":\"system\",\"content\":\"D\",\"_kind\":\"directive\"}]");
   struct json_object *out = llm_history_notes_before_words(h);
   assert_json("[{\"role\":\"user\",\"content\":["
               "{\"type\":\"text\",\"text\":\"[Operator note] D\",\"_kind\":\"directive\"},"
               "{\"type\":\"text\",\"text\":\"Turn it up\"}]}]",
               out);
   json_object_put(out);
   json_object_put(h);
}

/* An envelope's notes join the context message in front of it, never the
 * envelope; a note after a reply (no question before it) stays put. */
static void test_notes_of_an_envelope_and_after_a_reply(void) {
   struct json_object *h = parse(
       "[{\"role\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"CTX\","
       "\"_kind\":\"turn_context\"}]},"
       "{\"role\":\"user\",\"content\":\"SMS TEXT\",\"_kind\":\"envelope\"},"
       "{\"role\":\"system\",\"content\":\"D\",\"_kind\":\"directive\"},"
       "{\"role\":\"assistant\",\"content\":\"A\"},"
       "{\"role\":\"system\",\"content\":\"D2\",\"_kind\":\"directive\"}]");
   struct json_object *out = llm_history_notes_before_words(h);
   assert_json("[{\"role\":\"user\",\"content\":["
               "{\"type\":\"text\",\"text\":\"CTX\",\"_kind\":\"turn_context\"},"
               "{\"type\":\"text\",\"text\":\"[Operator note] D\",\"_kind\":\"directive\"}]},"
               "{\"role\":\"user\",\"content\":\"SMS TEXT\",\"_kind\":\"envelope\"},"
               "{\"role\":\"assistant\",\"content\":\"A\"},"
               "{\"role\":\"system\",\"content\":\"D2\",\"_kind\":\"directive\"}]",
               out);
   json_object_put(out);
   json_object_put(h);
}

/* An envelope with no context message in front gets one for its notes; an
 * earlier envelope there is never taken for one. */
static void test_envelope_notes_never_join_an_envelope(void) {
   struct json_object *h = parse(
       "[{\"role\":\"user\",\"content\":\"FIRST SMS\",\"_kind\":\"envelope\"},"
       "{\"role\":\"user\",\"content\":\"SECOND SMS\",\"_kind\":\"envelope\"},"
       "{\"role\":\"system\",\"content\":\"D\",\"_kind\":\"directive\"}]");
   struct json_object *out = llm_history_notes_before_words(h);
   assert_json("[{\"role\":\"user\",\"content\":\"FIRST SMS\",\"_kind\":\"envelope\"},"
               "{\"role\":\"user\",\"content\":["
               "{\"type\":\"text\",\"text\":\"[Operator note] D\",\"_kind\":\"directive\"}]},"
               "{\"role\":\"user\",\"content\":\"SECOND SMS\",\"_kind\":\"envelope\"}]",
               out);
   json_object_put(out);
   json_object_put(h);
}

/* The user's next question after a stopped reply carries the note in front of
 * its context and words; the reply itself is left as it was saved, a later
 * finished reply ends the note, and a history with none is shared. */
static void test_stopped_note_goes_in_the_next_question(void) {
   const char *in = "[{\"role\":\"user\",\"content\":\"Q1\",\"id\":1},"
                    "{\"role\":\"assistant\",\"content\":\"Half\",\"_stopped\":true,\"id\":2},"
                    "{\"role\":\"system\",\"content\":\"D\",\"_kind\":\"directive\"},"
                    "{\"role\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"CTX\","
                    "\"_kind\":\"turn_context\"},{\"type\":\"text\",\"text\":\"Q2\"}],\"id\":3},"
                    "{\"role\":\"assistant\",\"content\":\"Whole\",\"id\":4},"
                    "{\"role\":\"user\",\"content\":\"Q3\",\"id\":5}]";
   struct json_object *h = parse(in);
   struct json_object *out = llm_history_stopped_noted(h);
   TEST_ASSERT_NOT_NULL(out);
   assert_json("[{\"role\":\"user\",\"content\":\"Q1\",\"id\":1},"
               "{\"role\":\"assistant\",\"content\":\"Half\",\"_stopped\":true,\"id\":2},"
               "{\"role\":\"system\",\"content\":\"D\",\"_kind\":\"directive\"},"
               "{\"role\":\"user\",\"id\":3,\"content\":["
               "{\"type\":\"text\",\"text\":\"[Operator note] " STOPPED_REPLY_USER_NOTE "\","
               "\"_kind\":\"turn_context\"},"
               "{\"type\":\"text\",\"text\":\"CTX\",\"_kind\":\"turn_context\"},"
               "{\"type\":\"text\",\"text\":\"Q2\"}]},"
               "{\"role\":\"assistant\",\"content\":\"Whole\",\"id\":4},"
               "{\"role\":\"user\",\"content\":\"Q3\",\"id\":5}]",
               out);
   struct json_object *same = parse(in);
   assert_json(json_object_to_json_string_ext(same, FLAGS), h); /* the history is untouched */
   json_object_put(same);
   json_object_put(out);
   json_object_put(h);

   h = parse("[{\"role\":\"user\",\"content\":\"Q\"},{\"role\":\"assistant\",\"content\":\"A\"}]");
   out = llm_history_stopped_noted(h);
   TEST_ASSERT_EQUAL_PTR(h, out);
   json_object_put(out);
   json_object_put(h);
}

/* A stopped reply that is the last message adds nothing yet; an envelope
 * after one gets the note in a message of its own before it. */
static void test_stopped_note_waits_and_never_joins_an_envelope(void) {
   struct json_object *h = parse(
       "[{\"role\":\"user\",\"content\":\"Q\"},"
       "{\"role\":\"assistant\",\"content\":\"Half\",\"_stopped\":true}]");
   struct json_object *out = llm_history_stopped_noted(h);
   assert_json(json_object_to_json_string_ext(h, FLAGS), out);
   json_object_put(out);
   json_object_put(h);

   h = parse("[{\"role\":\"assistant\",\"content\":\"Half\",\"_stopped\":true},"
             "{\"role\":\"user\",\"content\":\"SMS\",\"_kind\":\"envelope\"}]");
   out = llm_history_stopped_noted(h);
   assert_json("[{\"role\":\"assistant\",\"content\":\"Half\",\"_stopped\":true},"
               "{\"role\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"[Operator "
               "note] " STOPPED_REPLY_USER_NOTE "\",\"_kind\":\"turn_context\"}]},"
               "{\"role\":\"user\",\"content\":\"SMS\",\"_kind\":\"envelope\"}]",
               out);
   json_object_put(out);
   json_object_put(h);
}

/* A summarizer reads a stopped reply with the note after its text. */
static void test_stopped_marked_for_a_summary(void) {
   struct json_object *h = parse(
       "[{\"role\":\"user\",\"content\":\"Q\"},"
       "{\"role\":\"assistant\",\"content\":\"Half\",\"_stopped\":true}]");
   struct json_object *out = llm_history_stopped_marked(h);
   assert_json("[{\"role\":\"user\",\"content\":\"Q\"},"
               "{\"role\":\"assistant\",\"_stopped\":true,"
               "\"content\":\"Half\\n\\n" STOPPED_REPLY_NOTE "\"}]",
               out);
   json_object_put(out);
   json_object_put(h);
}

/* The notes in front of message @p i of @p h: its leading context parts'
 * texts, joined by "|" into @p buf ("" for none). */
static const char *notes_at(struct json_object *h, size_t i, char *buf, size_t len) {
   buf[0] = '\0';
   struct json_object *content = NULL;
   json_object_object_get_ex(json_object_array_get_idx(h, i), "content", &content);
   const size_t n = json_object_is_type(content, json_type_array)
                        ? json_object_array_length(content)
                        : 0;
   for (size_t k = 0; k < n; k++) {
      struct json_object *part = json_object_array_get_idx(content, k);
      struct json_object *kind = NULL;
      struct json_object *text = NULL;
      if (!json_object_object_get_ex(part, "_kind", &kind) ||
          !json_object_object_get_ex(part, "text", &text)) {
         break;
      }
      const size_t used = strlen(buf);
      snprintf(buf + used, len - used, "%s%s", used ? "|" : "", json_object_get_string(text));
   }
   return buf;
}

#define NOTE(x) "[Operator note] " x

/* A question whose turn got no reply notes the next question, for each reason;
 * its own tool rows and loop notes in between don't take the note. */
static void test_failed_note_goes_in_the_next_question(void) {
   static const struct {
      const char *reason;
      const char *note;
   } cases[] = { { "unavailable", NOTE(FAILED_TURN_USER_NOTE) },
                 { "error", NOTE(FAILED_TURN_USER_NOTE) },
                 { "no_reply", NOTE(NO_REPLY_TURN_USER_NOTE) } };
   for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
      char in[1024];
      snprintf(in, sizeof(in),
               "[{\"role\":\"user\",\"content\":\"Q1\",\"_failed\":\"%s\",\"id\":1},"
               "{\"role\":\"assistant\",\"content\":\"\",\"tool_calls\":[{\"id\":\"t1\","
               "\"type\":\"function\",\"function\":{\"name\":\"f\",\"arguments\":\"{}\"}}]},"
               "{\"role\":\"tool\",\"tool_call_id\":\"t1\",\"content\":\"R\"},"
               "{\"role\":\"user\",\"content\":\"N\",\"_kind\":\"loop_note\"},"
               "{\"role\":\"user\",\"content\":\"Q2\",\"id\":2},"
               "{\"role\":\"assistant\",\"content\":\"A2\",\"id\":3},"
               "{\"role\":\"user\",\"content\":\"Q3\",\"id\":4}]",
               cases[c].reason);
      struct json_object *h = parse(in);
      struct json_object *out = llm_history_stopped_noted(h);
      TEST_ASSERT_NOT_NULL(out);
      TEST_ASSERT_EQUAL_INT(7, (int)json_object_array_length(out));
      char buf[512];
      TEST_ASSERT_EQUAL_STRING("", notes_at(out, 0, buf, sizeof(buf)));
      TEST_ASSERT_EQUAL_STRING("", notes_at(out, 3, buf, sizeof(buf))); /* the loop note */
      TEST_ASSERT_EQUAL_STRING(cases[c].note, notes_at(out, 4, buf, sizeof(buf)));
      TEST_ASSERT_EQUAL_STRING("", notes_at(out, 6, buf, sizeof(buf)));
      struct json_object *same = parse(in);
      assert_json(json_object_to_json_string_ext(same, FLAGS), h); /* the history is untouched */
      json_object_put(same);
      json_object_put(out);
      json_object_put(h);
   }
}

/* Two failed turns in a row: each note reaches the question after it, so the
 * third question's request carries both; a failure then a stopped reply note
 * their own next questions; an envelope's note is a message of its own; the
 * last question's own failure adds nothing yet. */
static void test_failed_notes_chain(void) {
   struct json_object *h = parse("[{\"role\":\"user\",\"content\":\"Q1\",\"_failed\":\"error\"},"
                                 "{\"role\":\"user\",\"content\":\"Q2\",\"_failed\":\"no_reply\"},"
                                 "{\"role\":\"user\",\"content\":\"Q3\"}]");
   struct json_object *out = llm_history_stopped_noted(h);
   char buf[512];
   TEST_ASSERT_EQUAL_STRING("", notes_at(out, 0, buf, sizeof(buf)));
   TEST_ASSERT_EQUAL_STRING(NOTE(FAILED_TURN_USER_NOTE), notes_at(out, 1, buf, sizeof(buf)));
   TEST_ASSERT_EQUAL_STRING(NOTE(NO_REPLY_TURN_USER_NOTE), notes_at(out, 2, buf, sizeof(buf)));
   json_object_put(out);
   json_object_put(h);

   h = parse("[{\"role\":\"user\",\"content\":\"Q1\",\"_failed\":\"error\"},"
             "{\"role\":\"user\",\"content\":\"Q2\"},"
             "{\"role\":\"assistant\",\"content\":\"Half\",\"_stopped\":true},"
             "{\"role\":\"user\",\"content\":\"Q3\"}]");
   out = llm_history_stopped_noted(h);
   TEST_ASSERT_EQUAL_STRING(NOTE(FAILED_TURN_USER_NOTE), notes_at(out, 1, buf, sizeof(buf)));
   TEST_ASSERT_EQUAL_STRING(NOTE(STOPPED_REPLY_USER_NOTE), notes_at(out, 3, buf, sizeof(buf)));
   json_object_put(out);
   json_object_put(h);

   h = parse("[{\"role\":\"user\",\"content\":\"Q1\",\"_failed\":\"unavailable\"},"
             "{\"role\":\"user\",\"content\":\"SMS\",\"_kind\":\"envelope\"}]");
   out = llm_history_stopped_noted(h);
   assert_json("[{\"role\":\"user\",\"content\":\"Q1\",\"_failed\":\"unavailable\"},"
               "{\"role\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"[Operator "
               "note] " FAILED_TURN_USER_NOTE "\",\"_kind\":\"turn_context\"}]},"
               "{\"role\":\"user\",\"content\":\"SMS\",\"_kind\":\"envelope\"}]",
               out);
   json_object_put(out);
   json_object_put(h);

   h = parse("[{\"role\":\"user\",\"content\":\"Q\"},"
             "{\"role\":\"user\",\"content\":\"Q2\",\"_failed\":\"error\"}]");
   out = llm_history_stopped_noted(h);
   assert_json(json_object_to_json_string_ext(h, FLAGS), out);
   json_object_put(out);
   json_object_put(h);
}

/* A summarizer reads a question that got no reply with the note after it. */
static void test_failed_marked_for_a_summary(void) {
   struct json_object *h = parse("[{\"role\":\"user\",\"content\":\"Q\",\"_failed\":\"error\"},"
                                 "{\"role\":\"user\",\"content\":\"R\",\"_failed\":\"no_reply\"}]");
   struct json_object *out = llm_history_stopped_marked(h);
   assert_json("[{\"role\":\"user\",\"_failed\":\"error\","
               "\"content\":\"Q\\n\\n" FAILED_TURN_NOTE "\"},"
               "{\"role\":\"user\",\"_failed\":\"no_reply\","
               "\"content\":\"R\\n\\n" NO_REPLY_TURN_NOTE "\"}]",
               out);
   json_object_put(out);
   json_object_put(h);
}

/* A stopped reply's blocks end with its text: reasoning that finished after it
 * (before a tool call the stop dropped) goes, reasoning before it stays. */
static void test_stopped_reply_blocks_end_with_the_text(void) {
   struct json_object *blocks = llm_turn_blocks_new();
   llm_turn_blocks_add_reasoning(blocks, "api.openai.com#0", LLM_FORMAT_OPENAI, "m",
                                 parse("{\"type\":\"reasoning\",\"id\":\"rs_1\"}"));
   llm_turn_blocks_add_text(blocks, "Half an");
   llm_turn_blocks_add_reasoning(blocks, "api.openai.com#0", LLM_FORMAT_OPENAI, "m",
                                 parse("{\"type\":\"reasoning\",\"id\":\"rs_2\"}"));
   struct json_object *out = llm_turn_blocks_stopped_reply(blocks, "Half an ans");
   TEST_ASSERT_EQUAL_INT(2, (int)json_object_array_length(out));
   const char *s = json_object_to_json_string_ext(out, FLAGS);
   TEST_ASSERT_NOT_NULL(strstr(s, "rs_1"));
   TEST_ASSERT_NULL(strstr(s, "rs_2"));
   TEST_ASSERT_NOT_NULL(strstr(s, "Half an ans"));
   json_object_put(out);
   json_object_put(blocks);

   /* Only reasoning came before the cut: the text follows it. */
   blocks = llm_turn_blocks_new();
   llm_turn_blocks_add_reasoning(blocks, "api.openai.com#0", LLM_FORMAT_OPENAI, "m",
                                 parse("{\"type\":\"reasoning\",\"id\":\"rs_1\"}"));
   out = llm_turn_blocks_stopped_reply(blocks, "Half");
   TEST_ASSERT_EQUAL_INT(2, (int)json_object_array_length(out));
   TEST_ASSERT_EQUAL_STRING("text", json_object_get_string(json_object_object_get(
                                        json_object_array_get_idx(out, 1), "type")));
   json_object_put(out);
   json_object_put(blocks);
}

/* The frozen prefix is the first message only when it is marked as one; its
 * in-force record is read without being made unless the caller asks. */
static void test_prefix_and_its_in_force_record(void) {
   struct json_object *plain = parse("[{\"role\":\"system\",\"content\":\"S\"}]");
   TEST_ASSERT_NULL(llm_history_prefix(plain));
   TEST_ASSERT_NULL(llm_history_prefix(NULL));
   json_object_put(plain);

   struct json_object *h = parse("[{\"role\":\"system\",\"content\":\"S\",\"_kind\":\"prefix\"},"
                                 "{\"role\":\"user\",\"content\":\"Q\"}]");
   struct json_object *prefix = llm_history_prefix(h);
   TEST_ASSERT_EQUAL_PTR(json_object_array_get_idx(h, 0), prefix);
   TEST_ASSERT_NULL(llm_history_in_force(prefix, false));
   TEST_ASSERT_NULL(llm_history_tag(h));

   struct json_object *rec = llm_history_in_force(prefix, true);
   TEST_ASSERT_NOT_NULL(rec);
   TEST_ASSERT_EQUAL_PTR(rec, llm_history_in_force(prefix, false));
   json_object_object_add(rec, "tag", json_object_new_string("t1"));
   TEST_ASSERT_EQUAL_STRING("t1", llm_history_tag(h));
   json_object_put(h);
}

int main(void) {
   UNITY_BEGIN();
   RUN_TEST(test_prefix_and_its_in_force_record);
   RUN_TEST(test_fold_puts_context_in_front_of_the_question);
   RUN_TEST(test_fold_keeps_a_content_array_question);
   RUN_TEST(test_fold_leaves_orphan_context_alone);
   RUN_TEST(test_fold_into_an_envelope_not_a_result);
   RUN_TEST(test_fold_passes_a_directive_through);
   RUN_TEST(test_fold_empty_question);
   RUN_TEST(test_fold_attaches_anchored_rows_by_id);
   RUN_TEST(test_fold_drops_rows_of_an_unloaded_question);
   RUN_TEST(test_fold_keeps_an_envelopes_context_apart);
   RUN_TEST(test_rows_round_trip_a_question_with_context);
   RUN_TEST(test_rows_carry_a_message_kind_and_skip_the_prefix);
   RUN_TEST(test_strip_internal_drops_context);
   RUN_TEST(test_wire_copy_strips_part_keys);
   RUN_TEST(test_notes_go_before_the_words);
   RUN_TEST(test_notes_before_a_plain_question);
   RUN_TEST(test_notes_of_an_envelope_and_after_a_reply);
   RUN_TEST(test_envelope_notes_never_join_an_envelope);
   RUN_TEST(test_stopped_note_goes_in_the_next_question);
   RUN_TEST(test_stopped_note_waits_and_never_joins_an_envelope);
   RUN_TEST(test_stopped_marked_for_a_summary);
   RUN_TEST(test_failed_note_goes_in_the_next_question);
   RUN_TEST(test_failed_notes_chain);
   RUN_TEST(test_failed_marked_for_a_summary);
   RUN_TEST(test_stopped_reply_blocks_end_with_the_text);
   return UNITY_END();
}
