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
 * Unit tests for the recall result formatter (src/tools/recall_format.c).
 * Drives recall_format_result() against synthetic focus_compose results — no
 * daemon, no DB, no embedding engine.
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core/focus/focus_source.h"
#include "memory/memory_db_provenance.h"
#include "memory/memory_summary_pointer.h"
#include "tools/recall_format.h"
#include "unity.h"

/* Stubs: recall_format.c records surfaced facts + gates its citation footer via
 * the memory_citation module (Option B).  This is a pure-formatter unit test, so
 * stub both — recording is a no-op, citation reads as disabled (no footer hint,
 * keeping the existing assertions stable). */
void memory_citation_record_tool_fact_current(int64_t fact_id) {
   (void)fact_id;
}
bool memory_citation_enabled(void) {
   return false;
}

/* The provenance the summaries' read returns: summary id N comes from
 * conversation N * 10, messages N * 100 to N * 100 + 5; id 0 has none. */
int memory_db_summaries_get_sources(int user_id,
                                    const int64_t *ids,
                                    int n,
                                    int64_t *conv,
                                    int64_t *start,
                                    int64_t *end) {
   (void)user_id;
   for (int i = 0; i < n; i++) {
      conv[i] = ids[i] * 10;
      start[i] = ids[i] * 100;
      end[i] = ids[i] * 100 + 5;
   }
   return MEMORY_DB_SUCCESS;
}

void setUp(void) {
}
void tearDown(void) {
}

/* Build a candidate that owns nothing the formatter frees (the formatter only
 * reads).  We strdup so there are no -Wwrite-strings issues and free after. */
static focus_candidate_t mk(const char *src, const char *item_id, const char *text) {
   focus_candidate_t c;
   memset(&c, 0, sizeof(c));
   c.source_id = src; /* const string literal — fine, framework owns in prod */
   c.item_id = strdup(item_id);
   c.text = strdup(text);
   return c;
}

static void free_candidates(focus_candidate_t *arr, int n) {
   for (int i = 0; i < n; i++) {
      free(arr[i].item_id);
      free(arr[i].text);
   }
}

static void test_zero_results_is_explicit(void) {
   focus_compose_result_t res;
   memset(&res, 0, sizeof(res));
   char *out = recall_format_result("project zephyr", &res, NULL, 0, 0);
   TEST_ASSERT_NOT_NULL(out);
   TEST_ASSERT_NOT_NULL(strstr(out, "nothing on file"));
   TEST_ASSERT_NOT_NULL(strstr(out, "project zephyr"));
   free(out);
}

static void test_grouping_and_pointers(void) {
   focus_candidate_t cands[4];
   cands[0] = mk("memory_fact", "fact:7858", "Open Sauce booth accepted on 2026-02-13.");
   cands[1] = mk("memory_summary", "summary:42", "Discussed slipping the beta to June.");
   cands[2] = mk("document_chunk", "document_chunk:903", "[spec_v3.pdf] Section 4 lists criteria.");
   cands[3] = mk("calendar_event", "calendar_occ:11", "Design review");

   focus_compose_result_t res;
   memset(&res, 0, sizeof(res));
   res.candidates = cands;
   res.candidate_count = 4;

   char *out = recall_format_result("open sauce status", &res, NULL, 0, 0);
   TEST_ASSERT_NOT_NULL(out);

   /* Section headers present. */
   TEST_ASSERT_NOT_NULL(strstr(out, "MEMORY — facts & relationships"));
   TEST_ASSERT_NOT_NULL(strstr(out, "MEMORY — past conversation summaries"));
   TEST_ASSERT_NOT_NULL(strstr(out, "NOTES & DOCUMENTS"));
   TEST_ASSERT_NOT_NULL(strstr(out, "CALENDAR"));

   /* Read-pointers: fact gets an [ID:x] marker, document gets document_read. */
   TEST_ASSERT_NOT_NULL(strstr(out, "[ID:7858]"));
   TEST_ASSERT_NOT_NULL(strstr(out, "document_read \"spec_v3.pdf\""));
   TEST_ASSERT_NOT_NULL(strstr(out, "calendar"));
   /* A summary with no source gets no pointer, and never an [ID:x] marker
    * (`memory get` can't resolve a summary id). */
   TEST_ASSERT_NOT_NULL(strstr(out, "slipping the beta"));
   TEST_ASSERT_NULL(strstr(out, "[ID:42]"));
   TEST_ASSERT_NULL(strstr(out, "context_expand"));

   free(out);
   free_candidates(cands, 4);
}

/* recall_format_item_bytes reports exactly the bytes an item's line prints,
 * bullet and newline included, for every family and a line cut at the cap. */
static void test_item_bytes_match_the_printed_line(void) {
   char long_text[600];
   memset(long_text, 'x', sizeof(long_text) - 1);
   long_text[0] = '[';
   memcpy(long_text + 1, "guide.md] ", 10);
   long_text[sizeof(long_text) - 1] = '\0';
   focus_candidate_t cands[5];
   cands[0] = mk("memory_fact", "fact:12", "Prefers window seats.");
   cands[1] = mk("memory_summary", "summary:3", "Talked about the garden.");
   cands[2] = mk("document_chunk", "document_chunk:9", long_text);
   cands[3] = mk("calendar_event", "calendar_occ:4", "[2026-10-02 09:00] Pottery class");
   cands[4] = mk("memory_entity", "entity:5", "Marigold Project (project)");
   for (int i = 0; i < 5; i++) {
      focus_compose_result_t res;
      memset(&res, 0, sizeof(res));
      res.candidates = &cands[i];
      res.candidate_count = 1;
      char *out = recall_format_result("q", &res, NULL, 0, 0);
      TEST_ASSERT_NOT_NULL(out);
      const char *line = strstr(out, "  \xE2\x80\xA2 ");
      TEST_ASSERT_NOT_NULL(line);
      const char *end = strchr(line, '\n');
      TEST_ASSERT_NOT_NULL(end);
      TEST_ASSERT_EQUAL_INT((int)(end + 1 - line), recall_format_item_bytes(&cands[i]));
      free(out);
   }
   free_candidates(cands, 5);
}

static focus_candidate_t mk_summary(int64_t conv, int64_t start, int64_t end) {
   focus_candidate_t c = mk("memory_summary", "summary:9", "Talked about the reactor.");
   c.provenance.conv_id = conv;
   c.provenance.msg_id_start = start;
   c.provenance.msg_id_end = end;
   return c;
}

/* A summary with a whole source range points to the conversation; the footer
 * names context_expand only then. */
static void test_summary_pointer(void) {
   focus_candidate_t c = mk_summary(1234, 5012, 5240);
   focus_compose_result_t res = { .candidates = &c, .candidate_count = 1 };
   char *out = recall_format_result("q", &res, NULL, 0, 0);
   TEST_ASSERT_NOT_NULL(strstr(out, "Talked about the reactor.   -> context_expand "
                                    "conversation_id=1234 start_id=5012 end_id=5240\n"));
   TEST_ASSERT_NOT_NULL(strstr(out, "or context_expand for a past conversation"));
   TEST_ASSERT_NULL(strstr(out, "this conversation"));
   free(out);
   free_candidates(&c, 1);
}

/* No conversation, or a range missing or half missing: no pointer at all. */
static void test_summary_pointer_absent(void) {
   const int64_t cases[][3] = {
      { 0, 5, 9 }, { 7, 0, 9 }, { 7, 5, 0 }, { 7, 9, 5 }, { -1, 5, 9 },
   };
   for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
      focus_candidate_t c = mk_summary(cases[i][0], cases[i][1], cases[i][2]);
      focus_compose_result_t res = { .candidates = &c, .candidate_count = 1 };
      char *out = recall_format_result("q", &res, NULL, 0, 0);
      TEST_ASSERT_NULL(strstr(out, "context_expand"));
      free(out);
      free_candidates(&c, 1);
   }
}

/* The turn's own conversation says so.  Its bytes are counted exactly, and a
 * summary of another conversation is counted at that longest form. */
static void test_summary_pointer_this_conversation(void) {
   focus_candidate_t c = mk_summary(1234, 5012, 5240);
   focus_compose_result_t res = { .candidates = &c, .candidate_count = 1 };
   char *out = recall_format_result("q", &res, NULL, 0, 1234);
   const char *line = strstr(out, "  \xE2\x80\xA2 ");
   TEST_ASSERT_NOT_NULL(strstr(line, "end_id=5240 (this conversation)\n"));
   const int longest = (int)(strchr(line, '\n') + 1 - line);
   TEST_ASSERT_EQUAL_INT(longest, recall_format_item_bytes(&c));
   free(out);

   out = recall_format_result("q", &res, NULL, 0, 77);
   line = strstr(out, "  \xE2\x80\xA2 ");
   TEST_ASSERT_EQUAL_INT(longest - (int)strlen(" (this conversation)"),
                         (int)(strchr(line, '\n') + 1 - line));
   free(out);
   free_candidates(&c, 1);
}

/* The memory tool's search and recent print their summaries through this:
 * each line with its pointer, one provenance read for all of them. */
static void test_summary_lines_append(void) {
   memory_summary_t s[2];
   memset(s, 0, sizeof(s));
   s[0].id = 3;
   snprintf(s[0].summary, sizeof(s[0].summary), "Garden plans.");
   snprintf(s[0].topics, sizeof(s[0].topics), "garden");
   s[1].id = 0; /* no source */
   snprintf(s[1].summary, sizeof(s[1].summary), "Old talk.");
   snprintf(s[1].topics, sizeof(s[1].topics), "misc");
   s[1].outside = 2;
   strbuf_t sb;
   strbuf_init(&sb, 64);
   memory_summary_lines_append(&sb, 1, s, 2, 30);
   TEST_ASSERT_EQUAL_STRING(
       "- Garden plans. (Topics: garden)   -> context_expand conversation_id=30 "
       "start_id=300 end_id=305 (this conversation)\n"
       "- Old talk. (Topics: misc) (outside)\n",
       strbuf_str(&sb));
   strbuf_free(&sb);
}

static void test_empty_families_listed(void) {
   focus_candidate_t cands[1];
   cands[0] = mk("memory_fact", "fact:1", "Only a memory fact here.");

   focus_compose_result_t res;
   memset(&res, 0, sizeof(res));
   res.candidates = cands;
   res.candidate_count = 1;

   char *out = recall_format_result("q", &res, NULL, 0, 0);
   TEST_ASSERT_NOT_NULL(out);
   /* Families with no hits are named so absence is legible to the LLM. */
   TEST_ASSERT_NOT_NULL(strstr(out, "Nothing found in:"));
   TEST_ASSERT_NOT_NULL(strstr(out, "NOTES & DOCUMENTS"));
   TEST_ASSERT_NOT_NULL(strstr(out, "CALENDAR"));
   free(out);
   free_candidates(cands, 1);
}

static void test_null_injected_emits_overlap_note(void) {
   focus_candidate_t cands[1];
   cands[0] = mk("memory_fact", "fact:1", "A fact.");
   focus_compose_result_t res;
   memset(&res, 0, sizeof(res));
   res.candidates = cands;
   res.candidate_count = 1;

   char *out = recall_format_result("q", &res, NULL, 0, 0);
   TEST_ASSERT_NOT_NULL(out);
   TEST_ASSERT_NOT_NULL(strstr(out, "in this turn's injected context"));
   free(out);
   free_candidates(cands, 1);
}

static void test_injected_id_is_marked(void) {
   focus_candidate_t cands[2];
   cands[0] = mk("memory_fact", "fact:100", "Already-injected fact.");
   cands[1] = mk("memory_fact", "fact:200", "Fresh fact.");
   focus_compose_result_t res;
   memset(&res, 0, sizeof(res));
   res.candidates = cands;
   res.candidate_count = 2;

   const char *injected[] = { "fact:100" };
   char *out = recall_format_result("q", &res, injected, 1, 0);
   TEST_ASSERT_NOT_NULL(out);
   /* The injected one is marked; the count footer reflects it. */
   TEST_ASSERT_NOT_NULL(strstr(out, "already in current context"));
   /* The NULL-fallback overlap note must NOT appear when a set was supplied. */
   TEST_ASSERT_NULL(strstr(out, "in this turn's injected context"));
   free(out);
   free_candidates(cands, 2);
}

int main(void) {
   UNITY_BEGIN();
   RUN_TEST(test_zero_results_is_explicit);
   RUN_TEST(test_grouping_and_pointers);
   RUN_TEST(test_item_bytes_match_the_printed_line);
   RUN_TEST(test_summary_pointer);
   RUN_TEST(test_summary_pointer_absent);
   RUN_TEST(test_summary_pointer_this_conversation);
   RUN_TEST(test_summary_lines_append);
   RUN_TEST(test_empty_families_listed);
   RUN_TEST(test_null_injected_emits_overlap_note);
   RUN_TEST(test_injected_id_is_marked);
   return UNITY_END();
}
