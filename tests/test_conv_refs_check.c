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
 * Conversation links against a real auth_db: a reply's links checked when it
 * is saved (through the finaliser, for a reply and for what the model says
 * before a tool call), and the list a saved row carries when it is sent.
 */

#define AUTH_DB_INTERNAL_ALLOWED

#include <json-c/json.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "auth/auth_db.h"
#include "auth/auth_db_internal.h"
#include "auth/auth_db_messages.h"
#include "core/conv_refs.h"
#include "core/llm_response_finalize.h"
#include "core/prompt_builder.h"
#include "core/session_manager.h"
#include "dawn_error.h"
#include "llm/llm_selection.h"
#include "test_tmp.h"
#include "unity.h"

static char TEST_DB[TEST_TMP_PATH_MAX];
static int alice;
static int bob;

/* ---- stubs: the finaliser's session (alice's), its citations, its tag
 * secret and its model, which these tests don't read ---- */
int session_effective_user_id(session_t *session) {
   (void)session;
   return alice;
}
void memory_citation_capture(session_t *session, const char *response_text) {
   (void)session;
   (void)response_text;
}
char *session_prefix_mask_secret(session_t *session, char *text) {
   (void)session;
   return text;
}
void session_get_llm_config(session_t *session, session_llm_config_t *config) {
   (void)session;
   memset(config, 0, sizeof(*config));
   config->type = LLM_LOCAL;
}
const char *llm_builtin_url(cloud_provider_t provider) {
   (void)provider;
   return "";
}
const char *llm_cloud_url(cloud_provider_t provider) {
   (void)provider;
   return "";
}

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
}

void tearDown(void) {
   auth_db_shutdown();
   unlink(TEST_DB);
}

static int64_t new_conv(int user, const char *title) {
   int64_t id = 0;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_create(user, title, &id));
   return id;
}

static int64_t add(int64_t conv, int user, const char *role, const char *text) {
   const conv_message_row_t row = { .role = role, .content = text };
   int64_t id = 0;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_add_row(conv, user, &row, &id));
   return id;
}

/* conv_refs_vet on a copy of @p in, compared with @p expected. */
static void expect_vet(int user, const char *in, const char *expected) {
   char *text = strdup(in);
   TEST_ASSERT_EQUAL_INT(SUCCESS, conv_refs_vet(user, &text));
   TEST_ASSERT_EQUAL_STRING(expected, text);
   free(text);
}

static void test_vet_own_kept_others_to_words(void) {
   const int64_t mine = new_conv(alice, "Reactor");
   const int64_t secret = new_conv(alice, "Private");
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_set_private(secret, alice, true, NULL));
   const int64_t theirs = new_conv(bob, "Bob's");
   char in[512];
   char want[512];
   snprintf(in, sizeof(in),
            "A [mine](conversation:%lld), B [theirs](conversation:%lld), "
            "C [hidden](conversation:%lld), D [gone](conversation:999999).",
            (long long)mine, (long long)theirs, (long long)secret);
   snprintf(want, sizeof(want), "A [mine](conversation:%lld), B theirs, C hidden, D gone.",
            (long long)mine);
   expect_vet(alice, in, want);
}

/* A message of another conversation is dropped from the link; the
 * conversation stays. */
static void test_vet_message_must_belong(void) {
   const int64_t a = new_conv(alice, "A");
   const int64_t b = new_conv(alice, "B");
   const int64_t in_a = add(a, alice, "user", "hello");
   const int64_t in_b = add(b, alice, "user", "other");
   char in[256];
   char want[256];
   snprintf(in, sizeof(in), "[here](conversation:%lld#%lld) [there](conversation:%lld#%lld)",
            (long long)a, (long long)in_a, (long long)a, (long long)in_b);
   snprintf(want, sizeof(want), "[here](conversation:%lld#%lld) [there](conversation:%lld)",
            (long long)a, (long long)in_a, (long long)a);
   expect_vet(alice, in, want);
}

static void test_vet_guest_gets_words(void) {
   const int64_t mine = new_conv(alice, "Reactor");
   char in[128];
   snprintf(in, sizeof(in), "See [the chat](conversation:%lld).", (long long)mine);
   expect_vet(0, in, "See the chat.");
}

/* Past CONV_REFS_MAX distinct pairs, links become words. */
static void test_vet_cap_turns_ninth_pair_to_words(void) {
   char in[1024] = "";
   char want[1024] = "";
   for (int i = 0; i < CONV_REFS_MAX + 2; i++) {
      const int64_t c = new_conv(alice, "x");
      char link[64];
      snprintf(link, sizeof(link), "[w%d](conversation:%lld) ", i, (long long)c);
      strcat(in, link);
      if (i < CONV_REFS_MAX) {
         strcat(want, link);
      } else {
         snprintf(link, sizeof(link), "w%d ", i);
         strcat(want, link);
      }
   }
   expect_vet(alice, in, want);
}

/* A refused link inside another's brackets: turning it into its words makes
 * the outer one a link, which is checked too (kept when the user may open it,
 * its words otherwise). */
static void test_vet_checks_link_a_refusal_exposes(void) {
   const int64_t mine = new_conv(alice, "Mine");
   const int64_t theirs = new_conv(bob, "Theirs");
   char in[160];
   char want[160];
   snprintf(in, sizeof(in), "[[x](conversation:%lld)](conversation:%lld)", (long long)theirs,
            (long long)mine);
   snprintf(want, sizeof(want), "[x](conversation:%lld)", (long long)mine);
   expect_vet(alice, in, want);
   snprintf(in, sizeof(in), "[a [x](conversation:%lld) b](conversation:%lld)", (long long)theirs,
            (long long)theirs);
   expect_vet(alice, in, "a x b");
}

static void test_vet_without_gate_untouched(void) {
   expect_vet(alice, "No links [here](https://example.com).",
              "No links [here](https://example.com).");
}

static const char *entry_str(json_object *arr, int i, const char *key) {
   json_object *v = NULL;
   json_object_object_get_ex(json_object_array_get_idx(arr, i), key, &v);
   return v ? json_object_get_string(v) : NULL;
}

static int64_t entry_int(json_object *arr, int i, const char *key) {
   json_object *v = NULL;
   if (!json_object_object_get_ex(json_object_array_get_idx(arr, i), key, &v)) {
      return -1;
   }
   return json_object_get_int64(v);
}

/* Order of first appearance, one entry per (conversation, message), titles
 * read now and cleaned. */
static void test_derive_order_dedup_title(void) {
   const int64_t a = new_conv(alice, "Alpha\tplan\xe2\x80\xae");
   const int64_t b = new_conv(alice, "Beta");
   char text[256];
   snprintf(text, sizeof(text),
            "[b](conversation:%lld) [a](conversation:%lld#77) [a](conversation:%lld) "
            "[b again](conversation:%lld)",
            (long long)b, (long long)a, (long long)a, (long long)b);
   json_object *arr = conv_refs_derive(alice, text);
   TEST_ASSERT_NOT_NULL(arr);
   TEST_ASSERT_EQUAL_INT(3, (int)json_object_array_length(arr));
   TEST_ASSERT_EQUAL_INT64(b, entry_int(arr, 0, "conversation_id"));
   TEST_ASSERT_EQUAL_INT64(-1, entry_int(arr, 0, "msg_id"));
   TEST_ASSERT_EQUAL_STRING("Beta", entry_str(arr, 0, "title"));
   TEST_ASSERT_EQUAL_INT64(a, entry_int(arr, 1, "conversation_id"));
   TEST_ASSERT_EQUAL_INT64(77, entry_int(arr, 1, "msg_id"));
   TEST_ASSERT_EQUAL_STRING("Alpha plan", entry_str(arr, 1, "title"));
   TEST_ASSERT_EQUAL_INT64(a, entry_int(arr, 2, "conversation_id"));
   TEST_ASSERT_EQUAL_INT64(-1, entry_int(arr, 2, "msg_id"));
   json_object_put(arr);

   /* A rename shows: the title is read when the row is sent. */
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_rename(b, alice, "Beta, renamed"));
   arr = conv_refs_derive(alice, text);
   TEST_ASSERT_EQUAL_STRING("Beta, renamed", entry_str(arr, 0, "title"));
   json_object_put(arr);
}

/* Made private, deleted, or reassigned after the reply was saved: no entry;
 * none left: no list at all. */
static void test_derive_drops_what_cannot_open(void) {
   const int64_t a = new_conv(alice, "A");
   const int64_t b = new_conv(alice, "B");
   char text[128];
   snprintf(text, sizeof(text), "[a](conversation:%lld) [b](conversation:%lld)", (long long)a,
            (long long)b);
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_set_private(a, alice, true, NULL));
   json_object *arr = conv_refs_derive(alice, text);
   TEST_ASSERT_EQUAL_INT(1, (int)json_object_array_length(arr));
   TEST_ASSERT_EQUAL_INT64(b, entry_int(arr, 0, "conversation_id"));
   json_object_put(arr);
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_reassign(b, bob));
   TEST_ASSERT_NULL(conv_refs_derive(alice, text));
   TEST_ASSERT_NULL(conv_refs_derive(0, text));
   TEST_ASSERT_NULL(conv_refs_derive(alice, "no links"));
   TEST_ASSERT_NULL(conv_refs_derive(alice, NULL));
}

/* A load's rows: only assistant rows get the list, only when they have one;
 * a row without the gate reads nothing. */
static void test_rows_add_lists_only_assistant_rows_with_links(void) {
   const int64_t a = new_conv(alice, "A");
   char text[64];
   snprintf(text, sizeof(text), "[a](conversation:%lld)", (long long)a);
   json_object *rows = json_object_new_array();
   const char *roles[] = { "user", "assistant", "assistant" };
   const char *contents[] = { text, text, "plain" };
   for (int i = 0; i < 3; i++) {
      json_object *r = json_object_new_object();
      json_object_object_add(r, "role", json_object_new_string(roles[i]));
      json_object_object_add(r, "content", json_object_new_string(contents[i]));
      json_object_array_add(rows, r);
   }
   conv_refs_rows_add(rows, alice);
   json_object *v = NULL;
   TEST_ASSERT_FALSE(
       json_object_object_get_ex(json_object_array_get_idx(rows, 0), "conversation_refs", &v));
   TEST_ASSERT_TRUE(
       json_object_object_get_ex(json_object_array_get_idx(rows, 1), "conversation_refs", &v));
   TEST_ASSERT_EQUAL_INT(1, (int)json_object_array_length(v));
   TEST_ASSERT_FALSE(
       json_object_object_get_ex(json_object_array_get_idx(rows, 2), "conversation_refs", &v));
   json_object_put(rows);

   /* A row without the gate reads nothing: with the database lock held here
    * (not reentrant), a read would never return. */
   json_object *plain_rows = json_object_new_array();
   for (int i = 0; i < 3; i++) {
      json_object *r = json_object_new_object();
      json_object_object_add(r, "role", json_object_new_string(roles[i]));
      json_object_object_add(r, "content", json_object_new_string("[a link](https://example.com)"));
      json_object_array_add(plain_rows, r);
   }
   pthread_mutex_lock(&s_db.mutex);
   conv_refs_rows_add(plain_rows, alice);
   json_object *none = conv_refs_derive(alice, "plain text, [a link](https://example.com)");
   char *plain = strdup("plain text");
   const int rc = conv_refs_vet(alice, &plain);
   pthread_mutex_unlock(&s_db.mutex);
   TEST_ASSERT_FALSE(json_object_object_get_ex(json_object_array_get_idx(plain_rows, 1),
                                               "conversation_refs", &v));
   json_object_put(plain_rows);
   TEST_ASSERT_NULL(none);
   TEST_ASSERT_EQUAL_INT(SUCCESS, rc);
   free(plain);
}

static void add_row(json_object *rows, const char *role, const char *content) {
   json_object *r = json_object_new_object();
   json_object_object_add(r, "role", json_object_new_string(role));
   json_object_object_add(r, "content", json_object_new_string(content));
   json_object_array_add(rows, r);
}

/* A load's rows are checked together: each row gets the entries of its own
 * links that the user may open, a conversation two rows link counted for both,
 * one another user owns or one made private for neither. */
static void test_rows_add_checks_every_row_against_one_read(void) {
   const int64_t a = new_conv(alice, "A");
   const int64_t b = new_conv(alice, "B");
   const int64_t hidden = new_conv(alice, "H");
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_set_private(hidden, alice, true, NULL));
   const int64_t theirs = new_conv(bob, "T");
   char one[160];
   char two[160];
   snprintf(one, sizeof(one), "[a](conversation:%lld) [t](conversation:%lld)", (long long)a,
            (long long)theirs);
   snprintf(two, sizeof(two),
            "[b](conversation:%lld) [h](conversation:%lld) [a](conversation:%lld)", (long long)b,
            (long long)hidden, (long long)a);
   json_object *rows = json_object_new_array();
   add_row(rows, "assistant", one);
   add_row(rows, "assistant", two);
   conv_refs_rows_add(rows, alice);
   json_object *v = NULL;
   TEST_ASSERT_TRUE(
       json_object_object_get_ex(json_object_array_get_idx(rows, 0), "conversation_refs", &v));
   TEST_ASSERT_EQUAL_INT(1, (int)json_object_array_length(v));
   TEST_ASSERT_EQUAL_INT64(a, entry_int(v, 0, "conversation_id"));
   TEST_ASSERT_EQUAL_STRING("A", entry_str(v, 0, "title"));
   TEST_ASSERT_TRUE(
       json_object_object_get_ex(json_object_array_get_idx(rows, 1), "conversation_refs", &v));
   TEST_ASSERT_EQUAL_INT(2, (int)json_object_array_length(v));
   TEST_ASSERT_EQUAL_INT64(b, entry_int(v, 0, "conversation_id"));
   TEST_ASSERT_EQUAL_STRING("B", entry_str(v, 0, "title"));
   TEST_ASSERT_EQUAL_INT64(a, entry_int(v, 1, "conversation_id"));
   json_object_put(rows);
}

/* What the model writes before a tool call is checked as a reply is: a link to
 * another user's conversation becomes its words, and a message of another
 * conversation is dropped from its link. */
static void test_pre_tool_call_text_vetted(void) {
   static session_t webui = { .type = SESSION_TYPE_WEBUI };
   const int64_t mine = new_conv(alice, "Mine");
   const int64_t other = new_conv(alice, "Other");
   const int64_t in_other = add(other, alice, "user", "elsewhere");
   const int64_t theirs = new_conv(bob, "Theirs");
   char in[256];
   char want[256];
   snprintf(in, sizeof(in),
            "Checking [their talk](conversation:%lld) and [that point](conversation:%lld#%lld).",
            (long long)theirs, (long long)mine, (long long)in_other);
   snprintf(want, sizeof(want), "Checking their talk and [that point](conversation:%lld).",
            (long long)mine);
   char *out = llm_response_clean(&webui, in);
   TEST_ASSERT_EQUAL_STRING(want, out);
   free(out);
}

/* A reply that is spoken, goes to a messaging channel or is a job's keeps no
 * link, even one the user may open; a WebUI tab's with speech off keeps it, as
 * does a WebUI session no prompt was built for since its tab went. */
static void test_unshown_reply_keeps_no_link(void) {
   static session_t webui = { .type = SESSION_TYPE_WEBUI };
   static session_t channel = { .type = SESSION_TYPE_MESSAGING };
   static session_t job = { .type = SESSION_TYPE_JOB };
   const int64_t mine = new_conv(alice, "Mine");
   char in[128];
   snprintf(in, sizeof(in), "See [the talk](conversation:%lld).", (long long)mine);
   response_final_t out;

   atomic_store(&webui.reply_spoken, true); /* the turn was built with speech on */
   TEST_ASSERT_EQUAL_INT(SUCCESS, llm_response_finalize(&webui, in, &out));
   TEST_ASSERT_EQUAL_STRING("See the talk.", out.text);
   response_final_free(&out);
   TEST_ASSERT_EQUAL_INT(SUCCESS, llm_response_finalize(&channel, in, &out));
   TEST_ASSERT_EQUAL_STRING("See the talk.", out.text);
   response_final_free(&out);
   TEST_ASSERT_EQUAL_INT(SUCCESS, llm_response_finalize(&job, in, &out));
   TEST_ASSERT_EQUAL_STRING("See the talk.", out.text);
   response_final_free(&out);

   atomic_store(&webui.reply_spoken, false); /* speech off, or no prompt recorded */
   TEST_ASSERT_EQUAL_INT(SUCCESS, llm_response_finalize(&webui, in, &out));
   TEST_ASSERT_EQUAL_STRING(in, out.text);
   response_final_free(&out);
}

/* The database unreadable: every link becomes its words. */
static void test_vet_fails_closed(void) {
   const int64_t a = new_conv(alice, "A");
   char in[64];
   snprintf(in, sizeof(in), "[a](conversation:%lld)", (long long)a);
   auth_db_shutdown();
   expect_vet(alice, in, "a");
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_init(TEST_DB));
}

/* Each entry carries its link's words, cleaned; a repeated target keeps the
 * first link's words; words with nothing left are left out; a whole
 * conversation and a message in it are two entries, in order. */
static void test_derive_words(void) {
   const int64_t a = new_conv(alice, "Alpha");
   char text[256];
   snprintf(text, sizeof(text),
            "[the **whole** chat](conversation:%lld) [where we chose](conversation:%lld#9) "
            "[another name](conversation:%lld) [**](conversation:%lld#10)",
            (long long)a, (long long)a, (long long)a, (long long)a);
   json_object *arr = conv_refs_derive(alice, text);
   TEST_ASSERT_NOT_NULL(arr);
   TEST_ASSERT_EQUAL_INT(3, (int)json_object_array_length(arr));
   TEST_ASSERT_EQUAL_INT64(-1, entry_int(arr, 0, "msg_id"));
   TEST_ASSERT_EQUAL_STRING("the whole chat", entry_str(arr, 0, "words"));
   TEST_ASSERT_EQUAL_STRING("Alpha", entry_str(arr, 0, "title"));
   TEST_ASSERT_EQUAL_INT64(9, entry_int(arr, 1, "msg_id"));
   TEST_ASSERT_EQUAL_STRING("where we chose", entry_str(arr, 1, "words"));
   TEST_ASSERT_EQUAL_STRING("Alpha", entry_str(arr, 1, "title"));
   TEST_ASSERT_EQUAL_INT64(10, entry_int(arr, 2, "msg_id"));
   TEST_ASSERT_NULL(entry_str(arr, 2, "words"));
   json_object_put(arr);

   /* A load's rows carry the same words. */
   json_object *rows = json_object_new_array();
   add_row(rows, "assistant", text);
   conv_refs_rows_add(rows, alice);
   json_object *refs = NULL;
   TEST_ASSERT_TRUE(
       json_object_object_get_ex(json_object_array_get_idx(rows, 0), "conversation_refs", &refs));
   TEST_ASSERT_EQUAL_STRING("where we chose", entry_str(refs, 1, "words"));
   json_object_put(rows);
}

int main(void) {
   test_tmp_path(TEST_DB, sizeof(TEST_DB), "test_conv_refs_check.db");
   UNITY_BEGIN();
   RUN_TEST(test_vet_own_kept_others_to_words);
   RUN_TEST(test_vet_message_must_belong);
   RUN_TEST(test_vet_guest_gets_words);
   RUN_TEST(test_vet_cap_turns_ninth_pair_to_words);
   RUN_TEST(test_vet_checks_link_a_refusal_exposes);
   RUN_TEST(test_vet_without_gate_untouched);
   RUN_TEST(test_derive_order_dedup_title);
   RUN_TEST(test_derive_words);
   RUN_TEST(test_derive_drops_what_cannot_open);
   RUN_TEST(test_rows_add_lists_only_assistant_rows_with_links);
   RUN_TEST(test_rows_add_checks_every_row_against_one_read);
   RUN_TEST(test_pre_tool_call_text_vetted);
   RUN_TEST(test_unshown_reply_keeps_no_link);
   RUN_TEST(test_vet_fails_closed);
   return UNITY_END();
}
