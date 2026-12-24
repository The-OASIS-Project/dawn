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
 * Tests for the url_fetch tool's handling of the text a fetch brings back:
 * a long page goes back whole (the tool loop's view stage sizes it), and a
 * page whose head is site chrome gets its cached search snippet in front,
 * with the page kept after it.  The fetch itself is stubbed.
 */

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "tools/tool_registry.h"
#include "tools/url_fetcher.h"
#include "tools/url_snippet_cache.h"
#include "tools/url_tool.h"
#include "unity.h"

#define TEST_URL "https://news.example.com/story"
#define TEST_SNIPPET "The gist of the story, from the search index."
#define BODY_MARKER "Table 2: the scores that matter."

/* ── stubs: the registry and the fetch ───────────────────────────────────── */

static const tool_metadata_t *s_meta;
static const char *s_page;

int tool_registry_register(const tool_metadata_t *metadata) {
   s_meta = metadata;
   return 0;
}

int url_is_valid(const char *url) {
   return url && strncmp(url, "https://", 8) == 0;
}

int url_fetch_content(const char *url, char **out_content, size_t *out_size) {
   (void)url;
   *out_content = strdup(s_page);
   *out_size = strlen(s_page);
   return *out_content ? URL_FETCH_SUCCESS : URL_FETCH_ERROR_ALLOC;
}

const char *url_fetch_error_string(int error_code) {
   (void)error_code;
   return "error";
}

size_t url_fetch_error_describe(int error_code, char *out, size_t out_size) {
   (void)error_code;
   (void)out;
   (void)out_size;
   return 0;
}

/* ── fixtures ────────────────────────────────────────────────────────────── */

/* @p chrome_bytes of navigation links, then prose paragraphs to @p total bytes,
 * the body's marker last (deep in the page). */
static char *make_page(size_t chrome_bytes, size_t total) {
   char *page = malloc(total + 1);
   TEST_ASSERT_NOT_NULL(page);
   size_t at = 0;
   static const char nav[] = "[Menu item](https://news.example.com/section)\n";
   while (at + sizeof(nav) - 1 <= chrome_bytes) {
      memcpy(page + at, nav, sizeof(nav) - 1);
      at += sizeof(nav) - 1;
   }
   static const char prose[] = "The article goes on at length about the results, in plain "
                               "sentences that make a paragraph of real text.\n\n";
   const size_t tail = sizeof(BODY_MARKER) - 1;
   while (at + sizeof(prose) - 1 + tail <= total) {
      memcpy(page + at, prose, sizeof(prose) - 1);
      at += sizeof(prose) - 1;
   }
   memcpy(page + at, BODY_MARKER, tail);
   at += tail;
   page[at] = '\0';
   return page;
}

static char *fetch(void) {
   int should_respond = 0;
   char value[] = TEST_URL;
   return s_meta->callback("get", value, &should_respond);
}

void setUp(void) {
   url_snippet_cache_clear();
   if (!s_meta) {
      url_tool_register();
   }
}

void tearDown(void) {
}

/* ── tests ───────────────────────────────────────────────────────────────── */

/* A page far past the old 24 KB cap goes back whole, its end included. */
static void test_long_page_comes_back_whole(void) {
   char *page = make_page(0, 60000);
   s_page = page;
   char *got = fetch();
   TEST_ASSERT_NOT_NULL(got);
   TEST_ASSERT_EQUAL_size_t(strlen(page), strlen(got));
   TEST_ASSERT_NOT_NULL(strstr(got, BODY_MARKER));
   free(got);
   free(page);
}

/* A chrome head with a cached snippet: the snippet first, then the page whole,
 * its body below the chrome kept. */
static void test_chrome_page_gets_its_snippet_first(void) {
   char *page = make_page(26000, 40000);
   s_page = page;
   url_snippet_cache_put(TEST_URL, TEST_SNIPPET);
   char *got = fetch();
   TEST_ASSERT_NOT_NULL(got);
   const char *snippet_at = strstr(got, TEST_SNIPPET);
   TEST_ASSERT_NOT_NULL(snippet_at);
   TEST_ASSERT_TRUE(snippet_at < got + 200); /* in front, after the one-line lead */
   const char *page_at = strstr(got, page);
   TEST_ASSERT_NOT_NULL(page_at); /* the whole page, unchanged */
   TEST_ASSERT_TRUE(page_at > snippet_at);
   TEST_ASSERT_EQUAL_size_t(strlen(page), strlen(page_at));
   free(got);
   free(page);
}

/* A chrome head with no snippet cached: the page as it came. */
static void test_chrome_page_without_snippet_is_unchanged(void) {
   char *page = make_page(26000, 40000);
   s_page = page;
   char *got = fetch();
   TEST_ASSERT_NOT_NULL(got);
   TEST_ASSERT_EQUAL_STRING(page, got);
   free(got);
   free(page);
}

int main(void) {
   UNITY_BEGIN();
   RUN_TEST(test_long_page_comes_back_whole);
   RUN_TEST(test_chrome_page_gets_its_snippet_first);
   RUN_TEST(test_chrome_page_without_snippet_is_unchanged);
   return UNITY_END();
}
