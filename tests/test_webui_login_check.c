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
 * Unit tests for the WebUI login's credential check (webui_login_check()):
 * only the right password opens a session, and an unknown name gets the same
 * reply as a wrong password.  Runs on an in-memory auth database with real
 * Argon2id hashes.
 */

#include <libwebsockets.h>
#include <string.h>
#include <time.h>

#include "auth/auth_crypto.h"
#include "auth/auth_db.h"
#include "unity.h"
#include "webui/webui_login_check.h"

#define USER_NAME "visitor"
#define USER_PASS "visitor password"
#define CLIENT_IP "192.0.2.7"

typedef struct {
   int status;
   const char *refusal;
   auth_user_t user;
   char token[AUTH_TOKEN_LEN];
} attempt_t;

static attempt_t attempt(const char *name, const char *pass) {
   attempt_t a;
   memset(&a, 0, sizeof(a));
   a.status = webui_login_check(name, pass, CLIENT_IP, CLIENT_IP, "test-agent", &a.user, a.token,
                                &a.refusal);
   return a;
}

static int failures_recorded(void) {
   int count = -1;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS,
                         auth_db_count_recent_failures(CLIENT_IP, time(NULL) - 60, &count));
   return count;
}

void setUp(void) {
   TEST_ASSERT_EQUAL_INT(AUTH_CRYPTO_SUCCESS, auth_crypto_init());
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_init(":memory:"));
   char hash[AUTH_HASH_LEN];
   TEST_ASSERT_EQUAL_INT(AUTH_CRYPTO_SUCCESS, auth_hash_password(USER_PASS, hash));
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_create_user(USER_NAME, hash, false));
}

void tearDown(void) {
   auth_db_shutdown();
   auth_crypto_shutdown();
}

static void test_right_password_opens_a_session(void) {
   attempt_t a = attempt(USER_NAME, USER_PASS);
   TEST_ASSERT_EQUAL_INT(HTTP_STATUS_OK, a.status);
   TEST_ASSERT_NULL(a.refusal);
   TEST_ASSERT_EQUAL_STRING(USER_NAME, a.user.username);

   auth_session_t session;
   memset(&session, 0, sizeof(session));
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_get_session(a.token, &session));
   TEST_ASSERT_EQUAL_INT(a.user.id, session.user_id);
   TEST_ASSERT_EQUAL_INT(0, failures_recorded());
}

static void test_wrong_password_and_unknown_user_are_refused_alike(void) {
   attempt_t wrong = attempt(USER_NAME, "not my password");
   attempt_t unknown = attempt("nobody", USER_PASS);

   TEST_ASSERT_EQUAL_INT(HTTP_STATUS_UNAUTHORIZED, wrong.status);
   TEST_ASSERT_EQUAL_INT(wrong.status, unknown.status);
   TEST_ASSERT_NOT_NULL(wrong.refusal);
   TEST_ASSERT_NOT_NULL(unknown.refusal);
   TEST_ASSERT_EQUAL_STRING(wrong.refusal, unknown.refusal);
   /* Both count against the address, and neither opened a session. */
   TEST_ASSERT_EQUAL_INT(2, failures_recorded());
   TEST_ASSERT_EQUAL_CHAR('\0', wrong.token[0]);
   TEST_ASSERT_EQUAL_CHAR('\0', unknown.token[0]);
}

static void test_null_password_is_a_wrong_password(void) {
   attempt_t a = attempt(USER_NAME, NULL);
   TEST_ASSERT_EQUAL_INT(HTTP_STATUS_UNAUTHORIZED, a.status);
   TEST_ASSERT_EQUAL_STRING(attempt("nobody", NULL).refusal, a.refusal);
}

static void test_repeated_wrong_passwords_lock_the_account(void) {
   for (int i = 0; i < AUTH_MAX_LOGIN_ATTEMPTS; i++) {
      TEST_ASSERT_EQUAL_INT(HTTP_STATUS_UNAUTHORIZED, attempt(USER_NAME, "guess").status);
   }
   /* Locked: even the right password is refused, and no session opens. */
   attempt_t a = attempt(USER_NAME, USER_PASS);
   TEST_ASSERT_EQUAL_INT(HTTP_STATUS_FORBIDDEN, a.status);
   TEST_ASSERT_NOT_NULL(a.refusal);
}

static void test_an_expired_lock_lets_the_right_password_in(void) {
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_set_lockout(USER_NAME, time(NULL) - 1));
   TEST_ASSERT_EQUAL_INT(HTTP_STATUS_OK, attempt(USER_NAME, USER_PASS).status);
}

int main(void) {
   UNITY_BEGIN();
   RUN_TEST(test_right_password_opens_a_session);
   RUN_TEST(test_wrong_password_and_unknown_user_are_refused_alike);
   RUN_TEST(test_null_password_is_a_wrong_password);
   RUN_TEST(test_repeated_wrong_passwords_lock_the_account);
   RUN_TEST(test_an_expired_lock_lets_the_right_password_in);
   return UNITY_END();
}
