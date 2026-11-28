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
 * Unit tests for the password checks: auth_user_password_matches() accepts
 * only the user's own password, and auth_password_matches_nobody() accepts
 * nothing while doing a real check's work.  Real Argon2id hashes.
 */

#include <sodium.h>
#include <stdio.h>
#include <string.h>

#include "auth/auth_crypto.h"
#include "auth/auth_db.h"
#include "unity.h"

#define AUTH_CRYPTO_INTERNAL_ALLOWED
#include "auth/auth_crypto_internal.h"
#undef AUTH_CRYPTO_INTERNAL_ALLOWED

#define PASS "correct horse battery"

static auth_user_t s_user;

void setUp(void) {
   TEST_ASSERT_EQUAL_INT(AUTH_CRYPTO_SUCCESS, auth_crypto_init());
   memset(&s_user, 0, sizeof(s_user));
   TEST_ASSERT_EQUAL_INT(AUTH_CRYPTO_SUCCESS, auth_hash_password(PASS, s_user.password_hash));
}

void tearDown(void) {
   auth_crypto_shutdown();
}

static void test_right_password_matches(void) {
   TEST_ASSERT_TRUE(auth_user_password_matches(&s_user, PASS));
}

static void test_wrong_password_does_not_match(void) {
   TEST_ASSERT_FALSE(auth_user_password_matches(&s_user, "correct horse batter"));
   TEST_ASSERT_FALSE(auth_user_password_matches(&s_user, ""));
   /* The stored hash itself is not the password. */
   TEST_ASSERT_FALSE(auth_user_password_matches(&s_user, s_user.password_hash));
}

static void test_nulls_do_not_match(void) {
   TEST_ASSERT_FALSE(auth_user_password_matches(&s_user, NULL));
   TEST_ASSERT_FALSE(auth_user_password_matches(NULL, PASS));
   TEST_ASSERT_FALSE(auth_user_password_matches(NULL, NULL));
}

static void test_empty_or_malformed_stored_hash_matches_nothing(void) {
   memset(s_user.password_hash, 0, sizeof(s_user.password_hash));
   TEST_ASSERT_FALSE(auth_user_password_matches(&s_user, PASS));
   TEST_ASSERT_FALSE(auth_user_password_matches(&s_user, ""));

   snprintf(s_user.password_hash, sizeof(s_user.password_hash), "%s", "$argon2id$v=19$garbage");
   TEST_ASSERT_FALSE(auth_user_password_matches(&s_user, PASS));
   TEST_ASSERT_FALSE(auth_user_password_matches(&s_user, ""));

   snprintf(s_user.password_hash, sizeof(s_user.password_hash), "%s", PASS);
   TEST_ASSERT_FALSE(auth_user_password_matches(&s_user, PASS));
}

static void test_nobody_matches_nothing(void) {
   TEST_ASSERT_FALSE(auth_password_matches_nobody(PASS));
   TEST_ASSERT_FALSE(auth_password_matches_nobody(""));
   TEST_ASSERT_FALSE(auth_password_matches_nobody("password"));
   TEST_ASSERT_FALSE(auth_password_matches_nobody(AUTH_DUMMY_PASSWORD_HASH));
   TEST_ASSERT_FALSE(auth_password_matches_nobody(NULL));
}

/* auth_password_matches_nobody() takes as long as a real check only if
 * libsodium accepts the dummy hash and runs it at the real parameters: a
 * malformed string is refused at once, and other parameters cost other work. */
static void test_nobody_does_a_real_checks_work(void) {
   /* libsodium declares its argument as a full crypto_pwhash_STRBYTES buffer. */
   char hash[crypto_pwhash_STRBYTES] = { 0 };
   TEST_ASSERT_TRUE(sizeof(AUTH_DUMMY_PASSWORD_HASH) <= sizeof(hash));
   memcpy(hash, AUTH_DUMMY_PASSWORD_HASH, sizeof(AUTH_DUMMY_PASSWORD_HASH));
   TEST_ASSERT_EQUAL_INT(0, crypto_pwhash_str_needs_rehash(hash, AUTH_OPSLIMIT, AUTH_MEMLIMIT));
   /* A real user's hash has the same parameters. */
   TEST_ASSERT_EQUAL_INT(0, crypto_pwhash_str_needs_rehash(s_user.password_hash, AUTH_OPSLIMIT,
                                                           AUTH_MEMLIMIT));
}

int main(void) {
   UNITY_BEGIN();
   RUN_TEST(test_right_password_matches);
   RUN_TEST(test_wrong_password_does_not_match);
   RUN_TEST(test_nulls_do_not_match);
   RUN_TEST(test_empty_or_malformed_stored_hash_matches_nothing);
   RUN_TEST(test_nobody_matches_nothing);
   RUN_TEST(test_nobody_does_a_real_checks_work);
   return UNITY_END();
}
