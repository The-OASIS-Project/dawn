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
 * A messaging turn that ended with no reply, against a real database: a
 * failed one marks its question (reason, and the thinking of a wordless
 * ending) and the sender is told once, in words that fit what may already
 * have run; a reply-code turn is told its action's outcome and marks nothing;
 * a refusal is sent alone; an ending that isn't a failure sends nothing.  The
 * conversation's viewers are told in every case.  Also the outcome a reply
 * code hands back (engine_run_reply_code's ran).  The engine's no-reply and
 * codes files are linked as they are; drivers and tool execution are
 * stand-ins.
 */

#define AUTH_DB_INTERNAL_ALLOWED
#define MESSAGING_ENGINE_INTERNAL_ALLOWED

#include <json-c/json.h>
#include <pthread.h>
#include <sqlite3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "auth/auth_db.h"
#include "auth/auth_db_internal.h"
#include "auth/auth_db_messages.h"
#include "llm/llm_history_kind.h"
#include "llm/llm_tools.h"
#include "memory/memory_db_consolidation.h"
#include "messaging/messaging_engine_internal.h"
#include "unity.h"

/* --- stand-ins for the rest of the daemon -------------------------------- */

static int s_appended; /* conversation-changed broadcasts */
static int64_t s_appended_conv;

void webui_broadcast_conversation_messages_appended(int user_id, int64_t conv_id) {
   (void)user_id;
   s_appended++;
   s_appended_conv = conv_id;
}

void memory_consolidation_batch_notify(int user_id,
                                       int64_t conversation_id,
                                       int64_t batch_id,
                                       memory_consolidation_change_t change) {
   (void)user_id;
   (void)conversation_id;
   (void)batch_id;
   (void)change;
}

void memory_graph_changed_notify(int user_id) {
   (void)user_id;
}

static session_t *s_command_context;

void session_set_command_context(session_t *session) {
   s_command_context = session;
}

session_t *session_get_command_context(void) {
   return s_command_context;
}

/* The approved action: runs, fails, or fails as the tool marks it. */
static bool s_exec_success;
static bool s_exec_is_error;

int llm_tools_execute_stored(const char *tool,
                             const char *args,
                             const char *binding,
                             tool_result_t *result) {
   (void)tool;
   (void)args;
   (void)binding;
   result->success = s_exec_success;
   result->is_error = s_exec_is_error;
   snprintf(result->result, sizeof(result->result), "%s", s_exec_success ? "ok" : "failed");
   return s_exec_success ? SUCCESS : FAILURE;
}

/* The channel windows slid (touch_channel_last_used). */
static int s_touched;
static int64_t s_touched_channel;

void touch_channel_last_used(int64_t channel_id) {
   s_touched++;
   s_touched_channel = channel_id;
}

/* What the driver was asked to send, in order. */
static int s_sent;
static char s_last_text[512];
static char s_first_text[512];
static bool s_send_fails;

static void record_send(const char *text) {
   if (s_sent++ == 0) {
      snprintf(s_first_text, sizeof(s_first_text), "%s", text ? text : "");
   }
   snprintf(s_last_text, sizeof(s_last_text), "%s", text ? text : "");
}

static int fake_send(int user_id, const char *addr, const char *json, const char *text) {
   (void)user_id;
   (void)addr;
   (void)json;
   record_send(text);
   return s_send_fails ? FAILURE : SUCCESS;
}

/* The reply code's text, which no log keeps. */
static int fake_send_unlogged(int user_id,
                              const char *addr,
                              const char *json,
                              const char *text,
                              const char *log_text) {
   (void)log_text;
   return fake_send(user_id, addr, json, text);
}

static const messaging_driver_t s_telegram = {
   .name = "telegram",
   .authenticates_sender = true,
   .out_format = MSG_FMT_PLAIN,
   .send_text = fake_send,
   .send_text_unlogged = fake_send_unlogged,
};

const messaging_driver_t *find_driver(const char *name) {
   return strcmp(name, "telegram") == 0 ? &s_telegram : NULL;
}

void build_address_json_for(const char *provider,
                            const char *sender_address,
                            char *buf,
                            size_t buf_size) {
   (void)provider;
   snprintf(buf, buf_size, "{\"id\":\"%s\"}", sender_address);
}

int messaging_deliver(const messaging_driver_t *drv,
                      int user_id,
                      const char *provider_address,
                      const char *address_json,
                      const char *canonical_markdown) {
   return drv->send_text(user_id, provider_address, address_json, canonical_markdown) == SUCCESS
              ? MESSAGING_SUCCESS
              : MESSAGING_FAILURE;
}

/* --- fixture ------------------------------------------------------------- */

static int s_user;
static int64_t s_conv;
static int64_t s_question;
static session_t s_session;
static inbound_item_t s_item;

#define TOOLS_RAN_TEXT                                                                   \
   "Sorry, something went wrong before I could reply. Some steps may already have run, " \
   "so check before asking again."

void setUp(void) {
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_init(":memory:"));
   auth_db_create_user("user_a", "$argon2id$v=19$m=65536,t=3,p=4$c2FsdA$aGFzaA", false);
   auth_user_t u;
   memset(&u, 0, sizeof(u));
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_get_user("user_a", &u));
   s_user = u.id;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_create(s_user, "telegram", &s_conv));
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS,
                         conv_db_add_message_ex(s_conv, s_user, "user", "what's up?", &s_question));

   memset(&s_session, 0, sizeof(s_session));
   pthread_mutex_init(&s_session.history_mutex, NULL);
   /* The turn's question, stamped with its row as a saved one is. */
   s_session.turn_user_msg = json_object_new_object();
   json_object_object_add(s_session.turn_user_msg, "role", json_object_new_string("user"));
   json_object_object_add(s_session.turn_user_msg, "id", json_object_new_int64(s_question));

   memset(&s_item, 0, sizeof(s_item));
   snprintf(s_item.provider, sizeof(s_item.provider), "telegram");
   snprintf(s_item.provider_address, sizeof(s_item.provider_address), "77");
   s_item.ref.user_id = s_user;
   s_item.kind = INBOUND_MESSAGE;

   s_appended = 0;
   s_appended_conv = 0;
   s_touched = 0;
   s_touched_channel = 0;
   s_item.ref.channel_id = 9;
   s_sent = 0;
   s_last_text[0] = '\0';
   s_first_text[0] = '\0';
   s_send_fails = false;
   s_exec_success = true;
   s_exec_is_error = false;
}

void tearDown(void) {
   tool_call_challenge_clear_all();
   json_object_put(s_session.turn_user_msg);
   s_session.turn_user_msg = NULL;
   free(s_session.final_answer.reasoning_json);
   s_session.final_answer.reasoning_json = NULL;
   pthread_mutex_destroy(&s_session.history_mutex);
   auth_db_shutdown();
}

/* The saved mark on @p row: its reason and reasoning (empty for NULL);
 * false when there is none. */
static bool saved_mark(int64_t row, char *reason, size_t rlen, char *reasoning, size_t qlen) {
   sqlite3_stmt *st = NULL;
   TEST_ASSERT_EQUAL_INT(SQLITE_OK,
                         sqlite3_prepare_v2(s_db.db,
                                            "SELECT reason, reasoning FROM message_failed "
                                            "WHERE message_id = ?",
                                            -1, &st, NULL));
   sqlite3_bind_int64(st, 1, row);
   const bool found = sqlite3_step(st) == SQLITE_ROW;
   if (found) {
      const unsigned char *r = sqlite3_column_text(st, 0);
      const unsigned char *q = sqlite3_column_text(st, 1);
      snprintf(reason, rlen, "%s", r ? (const char *)r : "");
      snprintf(reasoning, qlen, "%s", q ? (const char *)q : "");
   }
   sqlite3_finalize(st);
   return found;
}

static int marks_saved(void) {
   sqlite3_stmt *st = NULL;
   TEST_ASSERT_EQUAL_INT(SQLITE_OK,
                         sqlite3_prepare_v2(s_db.db, "SELECT COUNT(*) FROM message_failed", -1, &st,
                                            NULL));
   TEST_ASSERT_EQUAL_INT(SQLITE_ROW, sqlite3_step(st));
   const int n = sqlite3_column_int(st, 0);
   sqlite3_finalize(st);
   return n;
}

/* The mark the live question carries for the model's next turn. */
static const char *live_mark(void) {
   struct json_object *v = NULL;
   return json_object_object_get_ex(s_session.turn_user_msg, LLM_HISTORY_FAILED_KEY, &v)
              ? json_object_get_string(v)
              : NULL;
}

/* Record then tell, as the inbound worker does. */
static void end_turn(bool tools_ran, bool code_ran, const char *refusal) {
   const char *failure = messaging_noreply_record(&s_session, &s_item, s_conv, tools_ran, code_ran);
   messaging_noreply_tell(&s_item, refusal ? refusal : "", failure);
}

/* --- each reason ---------------------------------------------------------- */

static void check_reason(session_turn_failure_t failure,
                         const char *reason,
                         const char *text,
                         const char *reasoning) {
   s_session.turn_failure = failure;
   s_session.final_answer.reasoning_json = strdup("{\"thinking\":\"hmm\"}");
   end_turn(false, false, NULL);

   char saved_reason[32];
   char saved_reasoning[128];
   TEST_ASSERT_TRUE(saved_mark(s_question, saved_reason, sizeof(saved_reason), saved_reasoning,
                               sizeof(saved_reasoning)));
   TEST_ASSERT_EQUAL_STRING(reason, saved_reason);
   TEST_ASSERT_EQUAL_STRING(reasoning, saved_reasoning);
   TEST_ASSERT_EQUAL_STRING(reason, live_mark());
   TEST_ASSERT_EQUAL_INT(1, s_appended);
   TEST_ASSERT_EQUAL_INT64(s_conv, s_appended_conv);
   TEST_ASSERT_EQUAL_INT(1, s_sent);
   TEST_ASSERT_EQUAL_STRING(text, s_last_text);
   TEST_ASSERT_EQUAL_INT(1, s_touched); /* the retry needs no wake word */
   TEST_ASSERT_EQUAL_INT64(9, s_touched_channel);
}

static void test_unavailable(void) {
   check_reason(SESSION_TURN_FAILURE_UNAVAILABLE, CONV_FAILED_UNAVAILABLE,
                "Sorry, I couldn't reach the model to answer that. Please try again in a moment.",
                "");
}

static void test_error(void) {
   check_reason(SESSION_TURN_FAILURE_ERROR, CONV_FAILED_ERROR,
                "Sorry, the request failed and I couldn't answer that.", "");
}

/* Only a wordless ending keeps its thinking. */
static void test_no_reply_keeps_reasoning(void) {
   check_reason(SESSION_TURN_FAILURE_NO_REPLY, CONV_FAILED_NO_REPLY,
                "Sorry, I ended up without an answer to that.", "{\"thinking\":\"hmm\"}");
}

/* Steps already ran: the text never invites a repeat, whatever the reason. */
static void test_tools_ran(void) {
   s_session.turn_failure = SESSION_TURN_FAILURE_UNAVAILABLE;
   end_turn(true, false, NULL);
   TEST_ASSERT_EQUAL_INT(1, marks_saved());
   TEST_ASSERT_EQUAL_INT(1, s_sent);
   TEST_ASSERT_EQUAL_STRING(TOOLS_RAN_TEXT, s_last_text);
}

/* A reply-code turn: the approved action's outcome, and its envelope (no
 * user question) is never marked. */
static void test_reply_code_turn(void) {
   s_item.kind = INBOUND_CODE;
   json_object_put(s_session.turn_user_msg);
   s_session.turn_user_msg = NULL;
   s_session.turn_failure = SESSION_TURN_FAILURE_ERROR;
   end_turn(false, true, NULL);
   TEST_ASSERT_EQUAL_INT(0, marks_saved());
   TEST_ASSERT_EQUAL_INT(1, s_sent);
   TEST_ASSERT_EQUAL_STRING("Done: the request you approved by code ran.", s_last_text);
   TEST_ASSERT_EQUAL_INT(1, s_appended);

   end_turn(false, false, NULL);
   TEST_ASSERT_EQUAL_INT(0, marks_saved());
   TEST_ASSERT_EQUAL_INT(2, s_sent);
   TEST_ASSERT_EQUAL_STRING("The request you approved by code did not complete.", s_last_text);
}

/* A refusal (no model could run) is the only thing sent. */
static void test_refusal_only(void) {
   end_turn(false, false, "No model is set up for this chat.");
   TEST_ASSERT_EQUAL_INT(0, marks_saved());
   TEST_ASSERT_NULL(live_mark());
   TEST_ASSERT_EQUAL_INT(1, s_sent);
   TEST_ASSERT_EQUAL_STRING("No model is set up for this chat.", s_last_text);
   TEST_ASSERT_EQUAL_INT(0, s_touched); /* no exchange: the window stays */
}

/* Silent tools, a stop, an interrupt: nothing marked or sent, but the viewer
 * still hears of the question. */
static void test_not_a_failure(void) {
   TEST_ASSERT_NULL(messaging_noreply_record(&s_session, &s_item, s_conv, true, false));
   messaging_noreply_tell(&s_item, "", NULL);
   TEST_ASSERT_EQUAL_INT(0, marks_saved());
   TEST_ASSERT_NULL(live_mark());
   TEST_ASSERT_EQUAL_INT(0, s_sent);
   TEST_ASSERT_EQUAL_INT(1, s_appended);
   TEST_ASSERT_EQUAL_INT(0, s_touched);
}

/* A mark that can't be saved: the viewer is still told and the sender still
 * hears. */
static void test_failed_write_still_broadcasts(void) {
   json_object_object_add(s_session.turn_user_msg, "id", json_object_new_int64(s_question + 999));
   s_session.turn_failure = SESSION_TURN_FAILURE_ERROR;
   end_turn(false, false, NULL);
   TEST_ASSERT_EQUAL_INT(0, marks_saved());
   TEST_ASSERT_EQUAL_INT(1, s_appended);
   TEST_ASSERT_EQUAL_INT(1, s_sent);
}

/* No saved conversation: the live mark still lands, nothing is broadcast. */
static void test_no_conversation(void) {
   s_conv = 0;
   json_object_object_del(s_session.turn_user_msg, "id");
   s_session.turn_failure = SESSION_TURN_FAILURE_ERROR;
   end_turn(false, false, NULL);
   TEST_ASSERT_EQUAL_STRING(CONV_FAILED_ERROR, live_mark());
   TEST_ASSERT_EQUAL_INT(0, marks_saved());
   TEST_ASSERT_EQUAL_INT(0, s_appended);
   TEST_ASSERT_EQUAL_INT(1, s_sent);
}

/* The driver couldn't send: tolerated, sent once, not retried. */
static void test_failed_send_tolerated(void) {
   s_send_fails = true;
   s_session.turn_failure = SESSION_TURN_FAILURE_UNAVAILABLE;
   end_turn(false, false, NULL);
   TEST_ASSERT_EQUAL_INT(1, s_sent);
   TEST_ASSERT_EQUAL_INT(1, marks_saved());
}

/* A code the failed turn held still goes out, after the failure text. */
static void test_held_code_follows_the_failure(void) {
   s_item.ref.channel_id = 42;
   const tool_challenge_t c = {
      .channel_id = 42,
      .user_id = s_user,
      .turn_token = 1,
      .valid_for_sec = TOOL_CALL_CHALLENGE_TTL_SEC,
      .tool = "smart_home",
      .args = "{}",
      .binding = "unlock the door",
      .description = "unlock the door",
   };
   TEST_ASSERT_EQUAL_INT(TOOL_CHALLENGE_OK, tool_call_challenge_create(&c));
   s_session.turn_failure = SESSION_TURN_FAILURE_ERROR;
   end_turn(true, false, NULL);
   TEST_ASSERT_EQUAL_INT(2, s_sent);
   TEST_ASSERT_EQUAL_STRING(TOOLS_RAN_TEXT, s_first_text);
   TEST_ASSERT_EQUAL_STRING_LEN("Code ", s_last_text, 5);
   TEST_ASSERT_TRUE(tool_call_challenge_live(42)); /* sent, so it still waits */
}

/* --- engine_run_reply_code's outcome ---------------------------------------- */

static bool run_code(bool tell_user, char **envelope) {
   tool_redeemed_t taken;
   memset(&taken, 0, sizeof(taken));
   snprintf(taken.tool, sizeof(taken.tool), "smart_home");
   snprintf(taken.description, sizeof(taken.description), "turn on the porch light");
   taken.args = strdup("{}");
   bool ran = !s_exec_success; /* the opposite, to see it written */
   *envelope = engine_run_reply_code(&s_item, &s_session, &taken, tell_user, &ran);
   TEST_ASSERT_NULL(taken.args);
   return ran;
}

static void test_reply_code_ran(void) {
   char *envelope = NULL;
   TEST_ASSERT_TRUE(run_code(false, &envelope));
   TEST_ASSERT_NOT_NULL(envelope);
   TEST_ASSERT_NOT_NULL(strstr(envelope, "and it ran."));
   free(envelope);
   TEST_ASSERT_EQUAL_INT(0, s_sent);

   /* No model to report it: the user is told directly. */
   TEST_ASSERT_TRUE(run_code(true, &envelope));
   TEST_ASSERT_NULL(envelope);
   TEST_ASSERT_EQUAL_INT(1, s_sent);
   TEST_ASSERT_EQUAL_STRING(engine_reply_code_outcome(true), s_last_text);
}

static void test_reply_code_did_not_complete(void) {
   char *envelope = NULL;
   s_exec_success = false;
   s_exec_is_error = true;
   TEST_ASSERT_FALSE(run_code(false, &envelope));
   TEST_ASSERT_NOT_NULL(strstr(envelope, "and it did not complete."));
   free(envelope);

   /* A tool's own marked error ran structurally but did not complete. */
   s_exec_success = true;
   s_exec_is_error = true;
   bool ran = true;
   tool_redeemed_t taken;
   memset(&taken, 0, sizeof(taken));
   snprintf(taken.tool, sizeof(taken.tool), "smart_home");
   taken.args = strdup("{}");
   envelope = engine_run_reply_code(&s_item, &s_session, &taken, false, &ran);
   TEST_ASSERT_FALSE(ran);
   free(envelope);
}

int main(void) {
   UNITY_BEGIN();
   RUN_TEST(test_unavailable);
   RUN_TEST(test_error);
   RUN_TEST(test_no_reply_keeps_reasoning);
   RUN_TEST(test_tools_ran);
   RUN_TEST(test_reply_code_turn);
   RUN_TEST(test_refusal_only);
   RUN_TEST(test_not_a_failure);
   RUN_TEST(test_failed_write_still_broadcasts);
   RUN_TEST(test_no_conversation);
   RUN_TEST(test_failed_send_tolerated);
   RUN_TEST(test_held_code_follows_the_failure);
   RUN_TEST(test_reply_code_ran);
   RUN_TEST(test_reply_code_did_not_complete);
   return UNITY_END();
}
