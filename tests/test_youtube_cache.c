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
 * Unit tests for the YouTube client's answer cache: answers are kept per user,
 * dropped when the user's channel link changes, and never stored without a
 * lifetime. No network: only the cache is exercised.
 */

#include <stdlib.h>
#include <string.h>

#include "config/dawn_config.h"
#include "tools/youtube_client.h"
#include "unity.h"

/* youtube_client.c's credential paths, never reached here */
secrets_config_t g_secrets;
int oauth_build_youtube_provider(oauth_provider_config_t *out) {
   (void)out;
   return 1;
}
bool oauth_has_tokens(int user_id, const char *provider, const char *account_key) {
   (void)user_id;
   (void)provider;
   (void)account_key;
   return false;
}
int oauth_get_access_token(const oauth_provider_config_t *provider,
                           int user_id,
                           const char *account_key,
                           char *token_buf,
                           size_t token_len) {
   (void)provider;
   (void)user_id;
   (void)account_key;
   (void)token_buf;
   (void)token_len;
   return 1;
}

#define TTL 600

static yt_auth_t owner(int user_id) {
   yt_auth_t a;
   memset(&a, 0, sizeof(a));
   a.user_id = user_id;
   a.owner = true;
   return a;
}

static void assert_answer(const yt_auth_t *a, const char *name, const char *want) {
   char *got = yt_answer_get(a, name);
   if (want) {
      TEST_ASSERT_NOT_NULL(got);
      TEST_ASSERT_EQUAL_STRING(want, got);
   } else {
      TEST_ASSERT_NULL(got);
   }
   free(got);
}

void setUp(void) {
}
void tearDown(void) {
   for (int u = 1; u <= 11; u++) {
      yt_cache_forget_user(u);
   }
}

static void test_answer_round_trip(void) {
   yt_auth_t a = owner(1);
   yt_answer_put(&a, "reach|2026-12-30||28", "reach answer", TTL);
   assert_answer(&a, "reach|2026-12-30||28", "reach answer");
   assert_answer(&a, "reach|2026-12-30||7", NULL); /* another question */
}

static void test_answers_are_per_user(void) {
   yt_auth_t one = owner(1), two = owner(2);
   yt_answer_put(&one, "reach", "user one's numbers", TTL);
   assert_answer(&two, "reach", NULL);
   yt_answer_put(&two, "reach", "user two's numbers", TTL);
   assert_answer(&one, "reach", "user one's numbers");
   assert_answer(&two, "reach", "user two's numbers");
}

static void test_forget_drops_only_that_user(void) {
   yt_auth_t one = owner(1), eleven = owner(11);
   yt_answer_put(&one, "reach", "one", TTL);
   yt_answer_put(&eleven, "reach", "eleven", TTL);
   yt_cache_forget_user(1); /* an unlink or relink */
   assert_answer(&one, "reach", NULL);
   assert_answer(&eleven, "reach", "eleven"); /* "1|" is not a prefix of "11|" */
}

static void test_no_lifetime_is_not_stored(void) {
   yt_auth_t a = owner(1);
   yt_answer_put(&a, "reach", "kept for nothing", 0);
   assert_answer(&a, "reach", NULL);
}

static void test_replacing_an_answer(void) {
   yt_auth_t a = owner(1);
   yt_answer_put(&a, "reach", "first", TTL);
   yt_answer_put(&a, "reach", "second", TTL);
   assert_answer(&a, "reach", "second");
}

static void test_null_arguments(void) {
   yt_auth_t a = owner(1);
   yt_answer_put(NULL, "reach", "x", TTL);
   yt_answer_put(&a, NULL, "x", TTL);
   yt_answer_put(&a, "reach", NULL, TTL);
   TEST_ASSERT_NULL(yt_answer_get(NULL, "reach"));
   TEST_ASSERT_NULL(yt_answer_get(&a, NULL));
   assert_answer(&a, "reach", NULL);
}

int main(void) {
   UNITY_BEGIN();
   RUN_TEST(test_answer_round_trip);
   RUN_TEST(test_answers_are_per_user);
   RUN_TEST(test_forget_drops_only_that_user);
   RUN_TEST(test_no_lifetime_is_not_stored);
   RUN_TEST(test_replacing_an_answer);
   RUN_TEST(test_null_arguments);
   return UNITY_END();
}
