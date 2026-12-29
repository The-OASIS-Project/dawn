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
 * Unit tests for sanitize_utf8_for_json().
 *
 * This is the defensive guard that keeps invalid UTF-8 out of WebSocket text
 * frames (RFC 6455 §5.6 requires text frames to be valid UTF-8 — an invalid
 * frame fails the connection).  A real regression had a scheduler briefing
 * notification truncated mid-multibyte-character; replaying it on every
 * reconnect wedged the web client in an endless connect/close loop.  These
 * tests pin both the field-level behavior and the whole-string invariant
 * "output is always valid UTF-8".
 */

#include <string.h>

#include "unity.h"
#include "utils/string_utils.h"

void setUp(void) {
}
void tearDown(void) {
}

/* Standalone UTF-8 validator so we can assert the post-sanitize invariant
 * without depending on iconv/locale. */
static int is_valid_utf8(const char *s) {
   const unsigned char *p = (const unsigned char *)s;
   while (*p) {
      unsigned char c = *p;
      int len;
      if (c < 0x80)
         len = 1;
      else if ((c & 0xE0) == 0xC0)
         len = 2;
      else if ((c & 0xF0) == 0xE0)
         len = 3;
      else if ((c & 0xF8) == 0xF0)
         len = 4;
      else
         return 0;
      for (int k = 1; k < len; k++) {
         if ((p[k] & 0xC0) != 0x80)
            return 0;
      }
      p += len;
   }
   return 1;
}

/* ── Guards ─────────────────────────────────────────────────────────────── */

static void test_null_is_safe(void) {
   sanitize_utf8_for_json(NULL); /* must not crash */
   TEST_PASS();
}

static void test_empty_stays_empty(void) {
   char buf[1] = "";
   sanitize_utf8_for_json(buf);
   TEST_ASSERT_EQUAL_STRING("", buf);
}

/* ── Valid input is preserved ───────────────────────────────────────────── */

static void test_ascii_unchanged(void) {
   char buf[] = "Hello, world! 123 ~`";
   sanitize_utf8_for_json(buf);
   TEST_ASSERT_EQUAL_STRING("Hello, world! 123 ~`", buf);
}

static void test_allowed_whitespace_kept(void) {
   char buf[] = "line1\nline2\ttab\r\n";
   sanitize_utf8_for_json(buf);
   TEST_ASSERT_EQUAL_STRING("line1\nline2\ttab\r\n", buf);
}

static void test_valid_multibyte_kept(void) {
   /* é (C3 A9, 2-byte), … (E2 80 A6, 3-byte), 😀 (F0 9F 98 80, 4-byte) */
   char buf[] = "caf\xC3\xA9 \xE2\x80\xA6 \xF0\x9F\x98\x80 done";
   sanitize_utf8_for_json(buf);
   TEST_ASSERT_EQUAL_STRING("caf\xC3\xA9 \xE2\x80\xA6 \xF0\x9F\x98\x80 done", buf);
   TEST_ASSERT_TRUE(is_valid_utf8(buf));
}

/* ── Invalid input is scrubbed ──────────────────────────────────────────── */

static void test_control_chars_stripped(void) {
   char buf[] = "a\x01\x07\x1f"
                "b"; /* SOH, BEL, US removed; \n\r\t handled elsewhere */
   sanitize_utf8_for_json(buf);
   TEST_ASSERT_EQUAL_STRING("ab", buf);
}

/* The exact failure that wedged the web client: a 3-byte lead byte (0xE2)
 * left dangling by a mid-character truncation, followed by ASCII. */
static void test_real_poison_lone_lead_byte(void) {
   char buf[] = "g toward a scorcher\xE2...";
   TEST_ASSERT_FALSE(is_valid_utf8(buf)); /* precondition: input is invalid */
   sanitize_utf8_for_json(buf);
   TEST_ASSERT_EQUAL_STRING("g toward a scorcher?...", buf);
   TEST_ASSERT_TRUE(is_valid_utf8(buf));
}

static void test_truncated_two_byte(void) {
   char buf[] = "x\xC3"; /* lead of a 2-byte seq, no continuation */
   sanitize_utf8_for_json(buf);
   TEST_ASSERT_EQUAL_STRING("x?", buf);
   TEST_ASSERT_TRUE(is_valid_utf8(buf));
}

static void test_truncated_three_byte(void) {
   char buf[] = "x\xE2\x80"
                "y"; /* 2 of 3 bytes, then ASCII 'y' */
   sanitize_utf8_for_json(buf);
   TEST_ASSERT_TRUE(is_valid_utf8(buf));
   /* The bad lead is replaced; the stray continuation is also dropped/replaced. */
   TEST_ASSERT_EQUAL_INT(0, (int)(strchr(buf, '\xE2') != NULL));
}

/* RFC 3629 forms a byte-pattern check alone lets through. */
static void test_overlong_and_out_of_range(void) {
   char buf[32];
   /* C0 AF: an overlong '/' (the classic path-filter bypass) */
   strcpy(buf, "a\xC0\xAF"
               "b");
   sanitize_utf8_for_json(buf);
   TEST_ASSERT_EQUAL_STRING("a??b", buf);
   /* E0 80 AF: overlong 3-byte '/' */
   strcpy(buf, "\xE0\x80\xAF");
   sanitize_utf8_for_json(buf);
   TEST_ASSERT_EQUAL_STRING("???", buf);
   /* F0 80 80 AF: overlong 4-byte */
   strcpy(buf, "\xF0\x80\x80\xAF");
   sanitize_utf8_for_json(buf);
   TEST_ASSERT_EQUAL_STRING("????", buf);
   /* F4 90 80 80: U+110000, past the last code point */
   strcpy(buf, "\xF4\x90\x80\x80");
   sanitize_utf8_for_json(buf);
   TEST_ASSERT_EQUAL_STRING("????", buf);
   /* F5 lead never valid */
   strcpy(buf, "\xF5\x80");
   sanitize_utf8_for_json(buf);
   TEST_ASSERT_EQUAL_STRING("??", buf);
   /* The boundaries just inside stay: U+0080, U+0800, U+10000, U+10FFFF */
   strcpy(buf, "\xC2\x80\xE0\xA0\x80\xF0\x90\x80\x80\xF4\x8F\xBF\xBF");
   sanitize_utf8_for_json(buf);
   TEST_ASSERT_EQUAL_STRING("\xC2\x80\xE0\xA0\x80\xF0\x90\x80\x80\xF4\x8F\xBF\xBF", buf);
   /* DEL is a control character */
   strcpy(buf, "a\x7F"
               "b");
   sanitize_utf8_for_json(buf);
   TEST_ASSERT_EQUAL_STRING("ab", buf);
}

static void test_surrogate_replaced(void) {
   /* ED A0 80 encodes U+D800, a UTF-16 surrogate — illegal in UTF-8.  ED
    * accepts only 80-9F next, so no prefix is valid: one '?' per byte (the
    * Unicode "maximal subpart" rule). */
   char buf[] = "x\xED\xA0\x80"
                "y";
   sanitize_utf8_for_json(buf);
   TEST_ASSERT_EQUAL_STRING("x???y", buf);
   TEST_ASSERT_TRUE(is_valid_utf8(buf));
}

/* ── safe_strncpy (canonical bounded copy) ──────────────────────────────── */

static void test_safe_strncpy_basic_fit(void) {
   char dst[8] = "xxxxxxx";
   safe_strncpy(dst, "hello", sizeof(dst));
   TEST_ASSERT_EQUAL_STRING("hello", dst);
}

static void test_safe_strncpy_exact_fit(void) {
   /* "world" is 5 chars, buffer is 6 — fits exactly with room for the NUL. */
   char dst[6];
   safe_strncpy(dst, "world", sizeof(dst));
   TEST_ASSERT_EQUAL_STRING("world", dst);
}

static void test_safe_strncpy_truncates_and_terminates(void) {
   char dst[4];
   safe_strncpy(dst, "abcdef", sizeof(dst));
   TEST_ASSERT_EQUAL_STRING("abc", dst); /* size-1 = 3 chars copied */
   TEST_ASSERT_EQUAL_CHAR('\0', dst[3]);
}

static void test_safe_strncpy_null_src_yields_empty(void) {
   char dst[8] = "keep";
   safe_strncpy(dst, NULL, sizeof(dst));
   TEST_ASSERT_EQUAL_STRING("", dst);
}

static void test_safe_strncpy_null_dst_is_noop(void) {
   safe_strncpy(NULL, "x", 8); /* must not crash */
   TEST_PASS();
}

static void test_safe_strncpy_zero_size_is_noop(void) {
   char dst[4] = "abc";
   safe_strncpy(dst, "zzzz", 0); /* size 0: dst left untouched */
   TEST_ASSERT_EQUAL_STRING("abc", dst);
}

/* Return value: strlcpy semantics — source length; >= size means truncated. */
static void test_safe_strncpy_return_fit(void) {
   char dst[8];
   TEST_ASSERT_EQUAL_UINT(5, safe_strncpy(dst, "hello", sizeof(dst)));
}

static void test_safe_strncpy_return_signals_truncation(void) {
   char dst[4];
   size_t r = safe_strncpy(dst, "abcdef", sizeof(dst)); /* src len 6 >= size 4 */
   TEST_ASSERT_EQUAL_UINT(6, r);
   TEST_ASSERT_TRUE(r >= sizeof(dst)); /* the truncation test callers use */
}

static void test_safe_strncpy_return_zero_on_null(void) {
   char dst[8] = "keep";
   TEST_ASSERT_EQUAL_UINT(0, safe_strncpy(dst, NULL, sizeof(dst)));
   TEST_ASSERT_EQUAL_UINT(0, safe_strncpy(NULL, "x", 8));
}

/* safe_strscpy: auto-size from the array, same strlcpy return. */
static void test_safe_strscpy_basic(void) {
   char dst[8] = "xxxxxxx";
   size_t r = safe_strscpy(dst, "hi");
   TEST_ASSERT_EQUAL_STRING("hi", dst);
   TEST_ASSERT_EQUAL_UINT(2, r);
}

static void test_safe_strscpy_truncates(void) {
   char dst[4];
   size_t r = safe_strscpy(dst, "abcdef");
   TEST_ASSERT_EQUAL_STRING("abc", dst);
   TEST_ASSERT_TRUE(r >= sizeof(dst)); /* truncation detectable via sizeof(dst) */
}

/* utf8_trim_incomplete / utf8_truncate: never leave a split character. */
static void test_utf8_trim_incomplete(void) {
   char a[] = "caf\xC3"; /* é cut after its lead byte */
   utf8_trim_incomplete(a);
   TEST_ASSERT_EQUAL_STRING("caf", a);
   char b[] = "x\xE2\x82"; /* € cut after two of three bytes */
   utf8_trim_incomplete(b);
   TEST_ASSERT_EQUAL_STRING("x", b);
   char c[] = "caf\xC3\xA9"; /* complete: unchanged */
   utf8_trim_incomplete(c);
   TEST_ASSERT_EQUAL_STRING("caf\xC3\xA9", c);
   utf8_trim_incomplete(NULL);
}

static void test_str_url_encode(void) {
   char out[16];
   TEST_ASSERT_EQUAL_UINT(13, str_url_encode("a b/c~-_.", out, sizeof(out)));
   TEST_ASSERT_EQUAL_STRING("a%20b%2Fc~-_.", out);
   /* Stops before an escape that would not fit, still terminated */
   char small[4];
   TEST_ASSERT_EQUAL_UINT(1, str_url_encode("a/b", small, sizeof(small)));
   TEST_ASSERT_EQUAL_STRING("a", small);
   TEST_ASSERT_EQUAL_UINT(0, str_url_encode(NULL, out, sizeof(out)));
   TEST_ASSERT_EQUAL_STRING("", out);
   TEST_ASSERT_EQUAL_UINT(0, str_url_encode("x", out, 0));
}

static void test_utf8_truncate(void) {
   char a[] = "ab\xE2\x82\xAC"; /* "ab€" (5 bytes) */
   utf8_truncate(a, 4);         /* would split the € */
   TEST_ASSERT_EQUAL_STRING("ab", a);
   char b[] = "abc";
   utf8_truncate(b, 10);
   TEST_ASSERT_EQUAL_STRING("abc", b);
}

int main(void) {
   UNITY_BEGIN();

   RUN_TEST(test_null_is_safe);
   RUN_TEST(test_empty_stays_empty);

   RUN_TEST(test_safe_strncpy_basic_fit);
   RUN_TEST(test_safe_strncpy_exact_fit);
   RUN_TEST(test_safe_strncpy_truncates_and_terminates);
   RUN_TEST(test_safe_strncpy_null_src_yields_empty);
   RUN_TEST(test_safe_strncpy_null_dst_is_noop);
   RUN_TEST(test_safe_strncpy_zero_size_is_noop);
   RUN_TEST(test_safe_strncpy_return_fit);
   RUN_TEST(test_safe_strncpy_return_signals_truncation);
   RUN_TEST(test_safe_strncpy_return_zero_on_null);
   RUN_TEST(test_safe_strscpy_basic);
   RUN_TEST(test_safe_strscpy_truncates);

   RUN_TEST(test_ascii_unchanged);
   RUN_TEST(test_allowed_whitespace_kept);
   RUN_TEST(test_valid_multibyte_kept);

   RUN_TEST(test_control_chars_stripped);
   RUN_TEST(test_real_poison_lone_lead_byte);
   RUN_TEST(test_truncated_two_byte);
   RUN_TEST(test_truncated_three_byte);
   RUN_TEST(test_surrogate_replaced);
   RUN_TEST(test_overlong_and_out_of_range);
   RUN_TEST(test_utf8_trim_incomplete);
   RUN_TEST(test_utf8_truncate);
   RUN_TEST(test_str_url_encode);

   return UNITY_END();
}
