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
 * context_expand on a real auth_db: a range read capped by rows (not by the
 * span of ids), another user's conversation refused, and the whole result
 * framed when the conversation read outside text.
 */

#define AUTH_DB_INTERNAL_ALLOWED

#include <sqlite3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "auth/auth_db.h"
#include "auth/auth_db_internal.h"
#include "auth/auth_db_messages.h"
#include "core/outside_kind.h"
#include "core/outside_markers.h"
#include "core/session_manager.h"
#include "test_tmp.h"
#include "tools/context_expand_tool.h"
#include "tools/tool_registry.h"
#include "unity.h"

/* ---- stubs: the session, the registry, the tool loop ---- */

static int s_user;
static int64_t s_turn_conv;
static session_t s_session;
static const tool_metadata_t *s_meta;
static const char *s_frame;

session_t *session_get_command_context(void) {
   return &s_session;
}
int64_t session_turn_conversation(session_t *session) {
   (void)session;
   return s_turn_conv;
}
int session_effective_user_id(session_t *session) {
   (void)session;
   return s_user;
}
int session_default_voice_user_id(void) {
   return 0;
}
bool scheduled_context_get(int *user_id_out) {
   (void)user_id_out;
   return false;
}
int tool_registry_register(const tool_metadata_t *metadata) {
   s_meta = metadata;
   return 0;
}
void llm_tools_result_third_party(const char *frame) {
   s_frame = frame;
}
/* A stored email's frame line, as llm_third_party_frame writes it. */
const char *llm_third_party_present(const char *text) {
   return (text && strstr(text, "--- " TOOL_FRAME_EMAIL " ---")) ? TOOL_FRAME_EMAIL : NULL;
}

static char TEST_DB[TEST_TMP_PATH_MAX];
static int alice;
static int bob;

void setUp(void) {
   unlink(TEST_DB);
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_init(TEST_DB));
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_create_user("alice", "h", true));
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_create_user("bob", "h", false));
   auth_user_t u;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_get_user("alice", &u));
   alice = u.id;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_get_user("bob", &u));
   bob = u.id;
   s_user = alice;
   s_turn_conv = 0;
   s_frame = NULL;
   if (s_meta == NULL) {
      TEST_ASSERT_EQUAL_INT(0, context_expand_tool_register());
   }
}

void tearDown(void) {
   auth_db_shutdown();
   unlink(TEST_DB);
}

static int64_t new_conv(int user) {
   int64_t id = 0;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_create(user, "t", &id));
   return id;
}

static int64_t add(int64_t conv, int user, const char *role, const char *text) {
   const conv_message_row_t row = { .role = role, .content = text };
   int64_t id = 0;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_add_row(conv, user, &row, &id));
   return id;
}

static char *expand(int64_t conv, int64_t start, int64_t end) {
   char value[160];
   snprintf(value, sizeof(value), "expand::conversation_id::%lld::start_id::%lld::end_id::%lld",
            (long long)conv, (long long)start, (long long)end);
   int respond = 0;
   char *out = s_meta->callback("expand", value, &respond);
   TEST_ASSERT_NOT_NULL(out);
   return out;
}

static int count(const char *hay, const char *needle) {
   int n = 0;
   for (const char *p = strstr(hay, needle); p; p = strstr(p + 1, needle)) {
      n++;
   }
   return n;
}

/* Another conversation's rows between ours: the span is over 500 ids, the
 * rows few, and all of them are read. */
static void test_wide_span_few_rows_is_read(void) {
   const int64_t ours = new_conv(alice);
   const int64_t other = new_conv(alice);
   const int64_t first = add(ours, alice, "user", "first question");
   for (int i = 0; i < 600; i++) {
      add(other, alice, "user", "elsewhere");
   }
   const int64_t last = add(ours, alice, "assistant", "last answer");
   TEST_ASSERT_TRUE(last - first > 500);
   char *out = expand(ours, first, last);
   TEST_ASSERT_NULL(strstr(out, "Error"));
   TEST_ASSERT_NOT_NULL(strstr(out, "first question"));
   TEST_ASSERT_NOT_NULL(strstr(out, "last answer"));
   TEST_ASSERT_NULL(strstr(out, "more messages"));
   TEST_ASSERT_NULL(s_frame); /* a clean conversation: unframed */
   free(out);
}

/* Over 500 rows: the first 500, and the result says more were left. */
static void test_over_500_rows_cut(void) {
   const int64_t conv = new_conv(alice);
   const int64_t first = add(conv, alice, "user", "q");
   int64_t last = first;
   for (int i = 0; i < 520; i++) {
      last = add(conv, alice, i % 2 ? "user" : "assistant", "r");
   }
   char *out = expand(conv, first, last);
   TEST_ASSERT_EQUAL_INT(500, count(out, "]: "));
   /* The rows carry no ids: the note names where the next read starts. */
   char note[160];
   snprintf(note, sizeof(note),
            "more messages in this range: the first 500 messages shown, the last of them id "
            "%lld; for more, ask for a range starting at id %lld]",
            (long long)(first + 499), (long long)(first + 500));
   TEST_ASSERT_NOT_NULL(strstr(out, note));
   free(out);
}

/* A conversation stored before the kind of outside text was recorded can't
 * be judged clean: framed. */
static void test_unknown_conversation_framed(void) {
   const int64_t conv = new_conv(alice);
   const int64_t id = add(conv, alice, "user", "from long ago");
   char sql[96];
   snprintf(sql, sizeof(sql), "UPDATE conversations SET outside = %d WHERE id = %lld",
            OUTSIDE_UNKNOWN, (long long)conv);
   TEST_ASSERT_EQUAL_INT(SQLITE_OK, sqlite3_exec(s_db.db, sql, NULL, NULL, NULL));
   char *out = expand(conv, id, id);
   TEST_ASSERT_NOT_NULL(strstr(out, "from long ago"));
   TEST_ASSERT_EQUAL_STRING(TOOL_FRAME_CONVERSATION, s_frame);
   free(out);
}

static void test_other_users_conversation_refused(void) {
   const int64_t theirs = new_conv(bob);
   const int64_t id = add(theirs, bob, "user", "bob's secret");
   char *out = expand(theirs, id, id);
   TEST_ASSERT_NOT_NULL(strstr(out, "access denied"));
   TEST_ASSERT_NULL(strstr(out, "bob's secret"));
   free(out);
}

/* A conversation that read outside text: the whole result is framed, nothing
 * refused. */
static void test_tainted_conversation_framed(void) {
   const int64_t conv = new_conv(alice);
   const int64_t id = add(conv, alice, "user", "what did the page say");
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_raise_outside(conv, alice, OUTSIDE_WEB));
   char *out = expand(conv, id, id);
   TEST_ASSERT_NOT_NULL(strstr(out, "what did the page say"));
   TEST_ASSERT_EQUAL_STRING(TOOL_FRAME_CONVERSATION, s_frame);
   free(out);
}

/* A row carrying an attached document frames the result, as does a job's
 * result; a stored email keeps its own frame. */
static void test_marked_rows_frame(void) {
   const int64_t conv = new_conv(alice);
   const int64_t id = add(conv, alice, "user", "look " OUTSIDE_MARKER_DOC_OPEN "notes.txt]\nbody");
   char *out = expand(conv, id, id);
   TEST_ASSERT_EQUAL_STRING(TOOL_FRAME_CONVERSATION, s_frame);
   free(out);

   s_frame = NULL;
   const int64_t job = add(conv, alice, "user", OUTSIDE_MARKER_JOB_UPDATE " done");
   out = expand(conv, job, job);
   TEST_ASSERT_EQUAL_STRING(TOOL_FRAME_CONVERSATION, s_frame);
   free(out);

   s_frame = NULL;
   const int64_t mail = add(conv, alice, "tool", "--- " TOOL_FRAME_EMAIL " ---\nhi\n");
   out = expand(conv, mail, mail);
   TEST_ASSERT_EQUAL_STRING(TOOL_FRAME_EMAIL, s_frame);
   free(out);
}

/* A message longer than a whole read: 20,000 bytes of a two-byte character. */
static char *oversized(void) {
   const size_t chars = 10000;
   char *t = malloc(chars * 2 + 1);
   TEST_ASSERT_NOT_NULL(t);
   for (size_t i = 0; i < chars; i++) {
      memcpy(t + i * 2, "\xc3\xa9", 2);
   }
   t[chars * 2] = '\0';
   return t;
}

/* The id the result's note says the next read starts at, or 0 for no note. */
static int64_t next_start(const char *out) {
   const char *at = strstr(out, "starting at id ");
   return at ? atoll(at + strlen("starting at id ")) : 0;
}

/* The oversized row shown cut, on a character, with the mark. */
static void assert_cut_row(const char *out) {
   const char *mark = strstr(out, " [... message cut: too long to show whole]");
   TEST_ASSERT_NOT_NULL(mark);
   TEST_ASSERT_EQUAL_HEX8(0xa9, (unsigned char)mark[-1]);
}

/* A message too big for a read in the middle of a range: the read stops before
 * it, the next shows it cut and names the row after it, and the one after that
 * reaches the end. */
static void test_oversized_middle_row_read_through(void) {
   const int64_t conv = new_conv(alice);
   char *big = oversized();
   const int64_t first = add(conv, alice, "user", "before");
   const int64_t huge = add(conv, alice, "user", big);
   const int64_t last = add(conv, alice, "assistant", "after");
   free(big);

   char *out = expand(conv, first, last);
   TEST_ASSERT_NOT_NULL(strstr(out, "before"));
   TEST_ASSERT_EQUAL_INT64(huge, next_start(out));
   free(out);

   out = expand(conv, huge, last);
   TEST_ASSERT_NULL(strstr(out, "No messages found"));
   assert_cut_row(out);
   TEST_ASSERT_NULL(strstr(out, "after"));
   TEST_ASSERT_EQUAL_INT64(huge + 1, next_start(out));
   free(out);

   out = expand(conv, huge + 1, last);
   TEST_ASSERT_NOT_NULL(strstr(out, "after"));
   TEST_ASSERT_EQUAL_INT64(0, next_start(out));
   free(out);
}

/* The range's first and only row too big: shown cut, and no note sends the
 * model past the end. */
static void test_oversized_first_row_shown_cut(void) {
   const int64_t conv = new_conv(alice);
   char *big = oversized();
   const int64_t huge = add(conv, alice, "user", big);
   free(big);
   char *out = expand(conv, huge, huge);
   assert_cut_row(out);
   TEST_ASSERT_EQUAL_INT64(0, next_start(out));
   free(out);
}

/* A range holding none of the conversation's rows. */
static void test_empty_range_says_none(void) {
   const int64_t conv = new_conv(alice);
   const int64_t other = new_conv(alice);
   const int64_t elsewhere = add(other, alice, "user", "not here");
   add(conv, alice, "user", "here");
   char *out = expand(conv, elsewhere, elsewhere);
   TEST_ASSERT_EQUAL_STRING("No messages found in the specified range.", out);
   free(out);
}

int main(void) {
   test_tmp_path(TEST_DB, sizeof(TEST_DB), "test_context_expand.db");
   UNITY_BEGIN();
   RUN_TEST(test_wide_span_few_rows_is_read);
   RUN_TEST(test_over_500_rows_cut);
   RUN_TEST(test_other_users_conversation_refused);
   RUN_TEST(test_tainted_conversation_framed);
   RUN_TEST(test_unknown_conversation_framed);
   RUN_TEST(test_marked_rows_frame);
   RUN_TEST(test_oversized_middle_row_read_through);
   RUN_TEST(test_oversized_first_row_shown_cut);
   RUN_TEST(test_empty_range_says_none);
   return UNITY_END();
}
