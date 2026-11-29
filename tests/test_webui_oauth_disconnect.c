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
 * Unit tests for the WebUI's oauth_disconnect request: it is refused, and
 * nothing is revoked, while a calendar or email account of the user still
 * signs in with the Google account; otherwise the tokens are revoked and the
 * reply says whether deleting them worked.  The account lists, the OAuth
 * client and the reply are stubs.
 */

#include <json-c/json.h>
#include <stdio.h>
#include <string.h>

#include "tools/calendar_db.h"
#include "tools/email_db.h"
#include "tools/oauth_client.h"
#include "unity.h"
#include "webui/webui_internal.h"
#include "webui/webui_oauth.h"

#define USER_ID 7
#define KEY "someone@example.com"

/* ---- stubs ---- */

static json_object *s_sent;
static int s_revokes;
static int s_revoked_user;
static char s_revoked_key[128];
static int s_revoke_rc;
static calendar_account_t s_cal[2];
static int s_ncal;
static email_account_t s_email[2];
static int s_nemail;

void send_json_response(ws_connection_t *conn, json_object *response) {
   (void)conn;
   json_object_put(s_sent);
   s_sent = json_object_get(response);
}

bool conn_require_auth(ws_connection_t *conn) {
   return conn->auth_user_id > 0;
}

int calendar_db_account_list(int user_id, calendar_account_t *out, int max_count, int *count_out) {
   int n = 0;
   for (int i = 0; i < s_ncal && n < max_count; i++) {
      if (s_cal[i].user_id == user_id) {
         out[n++] = s_cal[i];
      }
   }
   *count_out = n;
   return 0;
}

int email_db_account_list(int user_id, email_account_t *out, int max_count, int *count_out) {
   int n = 0;
   for (int i = 0; i < s_nemail && n < max_count; i++) {
      if (s_email[i].user_id == user_id) {
         out[n++] = s_email[i];
      }
   }
   *count_out = n;
   return 0;
}

int oauth_build_google_provider(const char *scopes, oauth_provider_config_t *out) {
   (void)scopes;
   memset(out, 0, sizeof(*out));
   snprintf(out->provider, sizeof(out->provider), "google");
   return 0;
}

int oauth_revoke_and_delete(const oauth_provider_config_t *provider,
                            int user_id,
                            const char *account_key) {
   (void)provider;
   s_revoked_user = user_id;
   snprintf(s_revoked_key, sizeof(s_revoked_key), "%s", account_key ? account_key : "");
   s_revokes++;
   return s_revoke_rc;
}

/* The file's other handlers; never reached here. */
int oauth_get_auth_url(const oauth_provider_config_t *provider,
                       int user_id,
                       char *url_buf,
                       size_t url_len,
                       char *state_buf,
                       size_t state_len) {
   (void)provider, (void)user_id, (void)url_buf, (void)url_len, (void)state_buf, (void)state_len;
   return 1;
}

int oauth_exchange_code(const oauth_provider_config_t *provider,
                        const char *code,
                        const char *state,
                        int user_id,
                        oauth_token_set_t *out_tokens) {
   (void)provider, (void)code, (void)state, (void)user_id, (void)out_tokens;
   return 1;
}

int oauth_store_tokens(int user_id,
                       const char *provider,
                       const char *account_key,
                       const oauth_token_set_t *tokens) {
   (void)user_id, (void)provider, (void)account_key, (void)tokens;
   return 1;
}

int oauth_load_tokens(int user_id,
                      const char *provider,
                      const char *account_key,
                      oauth_token_set_t *out) {
   (void)user_id, (void)provider, (void)account_key, (void)out;
   return 1;
}

int oauth_merge_scopes(const char *existing, const char *requested, char *out, size_t out_len) {
   (void)existing, (void)requested, (void)out, (void)out_len;
   return 1;
}

bool oauth_has_scopes(const char *stored_scopes, const char *required_scopes) {
   (void)stored_scopes, (void)required_scopes;
   return false;
}

int oauth_list_accounts(int user_id, const char *provider, char accounts[][256], int max_accounts) {
   (void)user_id, (void)provider, (void)accounts, (void)max_accounts;
   return 0;
}

/* ---- fixtures ---- */

static ws_connection_t s_conn;

void setUp(void) {
   memset(&s_conn, 0, sizeof(s_conn));
   s_conn.auth_user_id = USER_ID;
   s_revokes = 0;
   s_revoke_rc = 0;
   s_ncal = 0;
   s_nemail = 0;
   memset(s_cal, 0, sizeof(s_cal));
   memset(s_email, 0, sizeof(s_email));
}

void tearDown(void) {
   json_object_put(s_sent);
   s_sent = NULL;
}

static void add_calendar(int user_id, const char *auth_type, const char *key) {
   calendar_account_t *a = &s_cal[s_ncal++];
   a->user_id = user_id;
   snprintf(a->auth_type, sizeof(a->auth_type), "%s", auth_type);
   snprintf(a->oauth_account_key, sizeof(a->oauth_account_key), "%s", key);
}

static void add_email(int user_id, const char *auth_type, const char *key) {
   email_account_t *a = &s_email[s_nemail++];
   a->user_id = user_id;
   snprintf(a->auth_type, sizeof(a->auth_type), "%s", auth_type);
   snprintf(a->oauth_account_key, sizeof(a->oauth_account_key), "%s", key);
}

/* Sends a disconnect for KEY; returns whether the reply says success. */
static bool disconnect(void) {
   json_object *payload = json_tokener_parse("{\"account_key\":\"" KEY "\"}");
   handle_oauth_disconnect(&s_conn, payload);
   json_object_put(payload);
   TEST_ASSERT_NOT_NULL(s_sent);
   json_object *p = NULL, *ok = NULL;
   TEST_ASSERT_TRUE(json_object_object_get_ex(s_sent, "payload", &p));
   TEST_ASSERT_TRUE(json_object_object_get_ex(p, "success", &ok));
   return json_object_get_boolean(ok);
}

/* ---- tests ---- */

static void test_refused_while_a_calendar_account_uses_it(void) {
   add_calendar(USER_ID, "oauth", KEY);
   TEST_ASSERT_FALSE(disconnect());
   TEST_ASSERT_EQUAL_INT(0, s_revokes);
}

static void test_refused_while_an_email_account_uses_it(void) {
   add_email(USER_ID, "oauth", KEY);
   TEST_ASSERT_FALSE(disconnect());
   TEST_ASSERT_EQUAL_INT(0, s_revokes);
}

static void test_revoked_when_no_account_uses_it(void) {
   /* Another key, a non-OAuth account and another user's account don't count. */
   add_calendar(USER_ID, "oauth", "other@example.com");
   add_email(USER_ID, "app_password", KEY);
   add_email(USER_ID + 1, "oauth", KEY);
   TEST_ASSERT_TRUE(disconnect());
   TEST_ASSERT_EQUAL_INT(1, s_revokes);
   TEST_ASSERT_EQUAL_INT(USER_ID, s_revoked_user);
   TEST_ASSERT_EQUAL_STRING(KEY, s_revoked_key);
}

static void test_failed_delete_is_reported(void) {
   s_revoke_rc = 1;
   TEST_ASSERT_FALSE(disconnect());
   TEST_ASSERT_EQUAL_INT(1, s_revokes);
}

int main(void) {
   UNITY_BEGIN();
   RUN_TEST(test_refused_while_a_calendar_account_uses_it);
   RUN_TEST(test_refused_while_an_email_account_uses_it);
   RUN_TEST(test_revoked_when_no_account_uses_it);
   RUN_TEST(test_failed_delete_is_reported);
   return UNITY_END();
}
