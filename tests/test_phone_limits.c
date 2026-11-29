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
 * The [phone] rate limits and log retention: every key the parser reads is
 * written back (a settings save rewrites dawn.toml), values are clamped, and a
 * parsed limit is the one the rate check enforces.
 */

#include <stdio.h>
#include <string.h>

#include "toml.h"
#include "tools/phone_limits.h"
#include "unity.h"

void setUp(void) {
}
void tearDown(void) {
}

/* Parse @p text as a dawn.toml and return its [phone] limits over the defaults. */
static phone_limits_t parse_text(const char *text) {
   char buf[1024];
   snprintf(buf, sizeof(buf), "%s", text);
   char errbuf[128] = { 0 };
   toml_table_t *root = toml_parse(buf, errbuf, sizeof(errbuf));
   TEST_ASSERT_NOT_NULL_MESSAGE(root, errbuf);
   phone_limits_t out = phone_limits_default();
   phone_limits_parse(toml_table_in(root, "phone"), &out);
   toml_free(root);
   return out;
}

static phone_limits_t round_trip(const phone_limits_t *in) {
   char buf[1024];
   memset(buf, 0, sizeof(buf));
   FILE *f = fmemopen(buf, sizeof(buf), "w");
   TEST_ASSERT_NOT_NULL(f);
   fputs("[phone]\n", f);
   phone_limits_write(f, in);
   fclose(f);
   return parse_text(buf);
}

static void assert_equal(const phone_limits_t *a, const phone_limits_t *b) {
   TEST_ASSERT_EQUAL_INT(a->sms_per_min, b->sms_per_min);
   TEST_ASSERT_EQUAL_INT(a->calls_per_min, b->calls_per_min);
   TEST_ASSERT_EQUAL_INT(a->sms_per_day, b->sms_per_day);
   TEST_ASSERT_EQUAL_INT(a->sms_retention_days, b->sms_retention_days);
   TEST_ASSERT_EQUAL_INT(a->call_log_retention_days, b->call_log_retention_days);
}

static void test_defaults(void) {
   phone_limits_t d = phone_limits_default();
   TEST_ASSERT_EQUAL_INT(10, d.sms_per_min);
   TEST_ASSERT_EQUAL_INT(3, d.calls_per_min);
   TEST_ASSERT_EQUAL_INT(30, d.sms_per_day);
   TEST_ASSERT_EQUAL_INT(0, d.sms_retention_days);
   TEST_ASSERT_EQUAL_INT(0, d.call_log_retention_days);
   phone_limits_t out = round_trip(&d);
   assert_equal(&d, &out);
}

/* Every key at a non-default value survives: one the writer missed would come
 * back as its default. */
static void test_nondefault_round_trip(void) {
   phone_limits_t in = {
      .sms_per_min = 7,
      .calls_per_min = 5,
      .sms_per_day = 120,
      .sms_retention_days = 45,
      .call_log_retention_days = 60,
   };
   phone_limits_t out = round_trip(&in);
   assert_equal(&in, &out);
}

static void test_parse_reads_every_key(void) {
   phone_limits_t out = parse_text("[phone]\n"
                                   "rate_limit_sms_per_min = 4\n"
                                   "rate_limit_calls_per_min = 2\n"
                                   "rate_limit_sms_per_day = 50\n"
                                   "sms_retention_days = 30\n"
                                   "call_log_retention_days = 90\n");
   TEST_ASSERT_EQUAL_INT(4, out.sms_per_min);
   TEST_ASSERT_EQUAL_INT(2, out.calls_per_min);
   TEST_ASSERT_EQUAL_INT(50, out.sms_per_day);
   TEST_ASSERT_EQUAL_INT(30, out.sms_retention_days);
   TEST_ASSERT_EQUAL_INT(90, out.call_log_retention_days);
}

static void test_parse_clamps(void) {
   phone_limits_t out = parse_text("[phone]\n"
                                   "rate_limit_sms_per_min = 0\n"
                                   "rate_limit_calls_per_min = 1000\n"
                                   "rate_limit_sms_per_day = 99999999999\n"
                                   "sms_retention_days = -5\n"
                                   "call_log_retention_days = -1\n");
   TEST_ASSERT_EQUAL_INT(1, out.sms_per_min);
   TEST_ASSERT_EQUAL_INT(PHONE_CALLS_PER_MIN_MAX, out.calls_per_min);
   TEST_ASSERT_EQUAL_INT(PHONE_SMS_PER_DAY_MAX, out.sms_per_day);
   TEST_ASSERT_EQUAL_INT(0, out.sms_retention_days);
   TEST_ASSERT_EQUAL_INT(0, out.call_log_retention_days);
}

static void test_missing_section_keeps_defaults(void) {
   phone_limits_t out = parse_text("[general]\nai_name = \"friday\"\n");
   phone_limits_t d = phone_limits_default();
   assert_equal(&d, &out);
}

/* The parsed per-minute limit is what the window enforces, and it frees up once
 * the window passes. */
static void test_parsed_limit_is_enforced(void) {
   phone_limits_t limits = parse_text("[phone]\nrate_limit_sms_per_min = 2\n");
   time_t stamps[PHONE_SMS_PER_MIN_MAX] = { 0 };
   unsigned int count = 0;
   const time_t t0 = 1000000;

   TEST_ASSERT_TRUE(phone_rate_allow(stamps, &count, PHONE_SMS_PER_MIN_MAX, limits.sms_per_min,
                                     PHONE_RATE_MINUTE_SEC, t0));
   TEST_ASSERT_TRUE(phone_rate_allow(stamps, &count, PHONE_SMS_PER_MIN_MAX, limits.sms_per_min,
                                     PHONE_RATE_MINUTE_SEC, t0 + 1));
   TEST_ASSERT_FALSE(phone_rate_allow(stamps, &count, PHONE_SMS_PER_MIN_MAX, limits.sms_per_min,
                                      PHONE_RATE_MINUTE_SEC, t0 + 2));
   TEST_ASSERT_TRUE(phone_rate_allow(stamps, &count, PHONE_SMS_PER_MIN_MAX, limits.sms_per_min,
                                     PHONE_RATE_MINUTE_SEC, t0 + PHONE_RATE_MINUTE_SEC + 1));
}

/* A daily limit up to the window's capacity is reachable (and no further). */
static void test_daily_limit_to_capacity(void) {
   phone_limits_t limits = parse_text("[phone]\nrate_limit_sms_per_day = 256\n");
   static time_t stamps[PHONE_SMS_PER_DAY_MAX];
   unsigned int count = 0;
   const time_t t0 = 2000000;
   for (int i = 0; i < limits.sms_per_day; i++) {
      TEST_ASSERT_TRUE(phone_rate_allow(stamps, &count, PHONE_SMS_PER_DAY_MAX, limits.sms_per_day,
                                        PHONE_RATE_DAY_SEC, t0));
   }
   TEST_ASSERT_FALSE(phone_rate_allow(stamps, &count, PHONE_SMS_PER_DAY_MAX, limits.sms_per_day,
                                      PHONE_RATE_DAY_SEC, t0));
}

/* A window with nowhere to record refuses rather than dividing by zero. */
static void test_rate_allow_guards(void) {
   time_t stamps[1] = { 0 };
   unsigned int count = 0;
   TEST_ASSERT_FALSE(phone_rate_allow(NULL, &count, 1, 5, PHONE_RATE_MINUTE_SEC, 1));
   TEST_ASSERT_FALSE(phone_rate_allow(stamps, NULL, 1, 5, PHONE_RATE_MINUTE_SEC, 1));
   TEST_ASSERT_FALSE(phone_rate_allow(stamps, &count, 0, 5, PHONE_RATE_MINUTE_SEC, 1));
   TEST_ASSERT_EQUAL_UINT(0, count);
}

static void test_answer_timeout(void) {
   time_t sent = 1000;
   /* Still inside the wait, then at and past it */
   TEST_ASSERT_FALSE(phone_answer_timed_out(true, sent, sent));
   TEST_ASSERT_FALSE(phone_answer_timed_out(true, sent, sent + PHONE_ANSWER_TIMEOUT_SEC - 1));
   TEST_ASSERT_TRUE(phone_answer_timed_out(true, sent, sent + PHONE_ANSWER_TIMEOUT_SEC));
   TEST_ASSERT_TRUE(phone_answer_timed_out(true, sent, sent + 10 * PHONE_ANSWER_TIMEOUT_SEC));
   /* Call audio started: the stamp is cleared and the answer is never given up */
   TEST_ASSERT_FALSE(phone_answer_timed_out(true, 0, sent + 10 * PHONE_ANSWER_TIMEOUT_SEC));
   /* A call that connected or ended is not waiting, whatever stamp is left */
   TEST_ASSERT_FALSE(phone_answer_timed_out(false, sent, sent + 10 * PHONE_ANSWER_TIMEOUT_SEC));
}

int main(void) {
   UNITY_BEGIN();
   RUN_TEST(test_defaults);
   RUN_TEST(test_nondefault_round_trip);
   RUN_TEST(test_parse_reads_every_key);
   RUN_TEST(test_parse_clamps);
   RUN_TEST(test_missing_section_keeps_defaults);
   RUN_TEST(test_parsed_limit_is_enforced);
   RUN_TEST(test_daily_limit_to_capacity);
   RUN_TEST(test_rate_allow_guards);
   RUN_TEST(test_answer_timeout);
   return UNITY_END();
}
