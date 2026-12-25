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
 * the project author(s). Contributions include any modifications,
 * enhancements, or additions to the project. These contributions become
 * part of the project and are adopted by the project author(s).
 *
 * URL Tool - Fetch and extract content from web pages
 *
 * Fetches URL content, converts to Markdown, and optionally summarizes.
 */

#include "tools/url_tool.h"

#include <stdlib.h>
#include <string.h>

#include "logging.h"
#include "tools/tool_registry.h"
#include "tools/url_fetcher.h"
#include "tools/url_fetcher_detect.h"
#include "tools/url_snippet_cache.h"
#include "utils/string_utils.h"

/* ========== Constants ========== */

/* How much of a page's head the chrome check reads (a detection sample, not
 * what a model is shown: that is the view stage's to size).  The page's whole text goes back (the
 * download is capped at URL_FETCH_MAX_SIZE, or the FlareSolverr response limit when that fallback
 * runs); the tool loop's view stage sizes what the model sees of a long one to its window and keeps
 * the rest readable by handle (result_read), so a table deep in a paper is still in reach. */
#define URL_CHROME_SAMPLE_CHARS 24000

/* ========== Forward Declarations ========== */

static char *url_tool_callback(const char *action, char *value, int *should_respond);

/* ========== Tool Parameter Definition ========== */

static const treg_param_t url_params[] = {
   {
       .name = "url",
       .description = "The URL to fetch (must be http:// or https://)",
       .type = TOOL_PARAM_TYPE_STRING,
       .required = true,
       .maps_to = TOOL_MAPS_TO_VALUE,
   },
};

/* ========== Tool Metadata ========== */

static const tool_metadata_t url_metadata = {
   .name = "url_fetch",
   .results = TOOL_RESULTS_OUTSIDE,
   .default_kind = TOOL_KIND_FETCH,
   .third_party = TOOL_FRAME_WEB,
   .device_string = "url_fetch",
   .topic = "dawn",
   .aliases = { "fetch", "url" },
   .alias_count = 2,

   .description = "Fetch and extract readable content from a web page URL. "
                  "Returns the page content as structured Markdown text; a long page comes "
                  "back shortened, with how to read the rest. "
                  "Use this to get full details from search result URLs when the "
                  "search snippets don't contain enough to answer. "
                  "SKIP this tool if the search snippet already answered the question — "
                  "only call when snippets were truncated or insufficient.",
   .params = url_params,
   .param_count = TOOL_PARAM_COUNT(url_params),

   .device_type = TOOL_DEVICE_TYPE_GETTER,
   .capabilities = TOOL_CAP_NETWORK | TOOL_CAP_SCHEDULABLE | TOOL_CAP_REQUIRES_VALUE |
                   TOOL_CAP_INFORMATIONAL,
   .skip_followup = false,
   .default_remote = true,

   .config = NULL,
   .config_size = 0,
   .config_parser = NULL,
   .config_section = NULL,

   .init = NULL,
   .cleanup = NULL,
   .callback = url_tool_callback,
};

/* ========== Callback Implementation ========== */

static char *url_tool_callback(const char *action, char *value, int *should_respond) {
   *should_respond = 1; /* Always return results to LLM */

   if (value == NULL || strlen(value) == 0) {
      OLOG_WARNING("url_tool: No URL provided");
      return strdup(TOOL_RESULT_ERROR_MARK "Please provide a URL to fetch.");
   }

   /* Support both "get" action and NULL/empty action (for direct calls) */
   if (action != NULL && action[0] != '\0' && strcmp(action, "get") != 0) {
      OLOG_WARNING("url_tool: Unknown action '%s'", action);
      return strdup(TOOL_RESULT_ERROR_MARK "Unknown URL action. Use: get");
   }

   OLOG_INFO("url_tool: Fetching URL '%s'", value);

   /* Validate URL */
   if (!url_is_valid(value)) {
      OLOG_WARNING("url_tool: Invalid URL '%s'", value);
      return strdup(TOOL_RESULT_ERROR_MARK "Invalid URL. Must start with http:// or https://");
   }

   /* Fetch and extract content */
   char *content = NULL;
   size_t content_size = 0;
   int result = url_fetch_content(value, &content, &content_size);

   if (result != URL_FETCH_SUCCESS) {
      const char *err = url_fetch_error_string(result);
      OLOG_WARNING("url_tool: Fetch failed: %s", err);
      char detail[384];
      size_t n = url_fetch_error_describe(result, detail, sizeof(detail));
      char *msg = malloc(512);
      if (msg) {
         if (n > 0)
            snprintf(msg, 512, TOOL_RESULT_ERROR_MARK "Failed to fetch URL: %s", detail);
         else
            snprintf(msg, 512, TOOL_RESULT_ERROR_MARK "Failed to fetch URL: %s", err);
         return msg;
      }
      return strdup(TOOL_RESULT_ERROR_MARK "Failed to fetch URL.");
   }

   OLOG_INFO("url_tool: Extracted %zu bytes of content", content_size);

   /* The TF-IDF summarizer is intentionally NOT applied to url_fetch output.
    * It was designed for compressing search-result sets (many short docs
    * where MMR sentence selection picks the most distinctive snippet from
    * each result), not for isolating article body from a single page.
    *
    * On heavy-chrome sites (TipRanks, Yahoo Finance, news aggregators):
    *   - MMR ranks rare-token chunks higher than common article prose
    *   - Subscription banners and SVG path data both have unique vocabulary,
    *     so the summarizer keeps the chrome and drops the article
    *   - Result: the LLM gets "55% Off Premium / Click Here" instead of
    *     the actual article body
    *
    * The page's text goes back whole: the tool loop's view stage decides what
    * of a long one the model sees first. */

   /* Chrome-substitution: heavy-chrome sites (PitchBook, Investors.com,
    * TipRanks, etc.) put their nav menus before the article body in DOM
    * order, so a page's head is chrome.  When detection
    * fires on that head AND we have a cached Tavily search snippet for this
    * URL, the snippet goes in front of the page: the model reads the gist first,
    * and the body below the chrome stays in the result.  Detection
    * reads the head only: on the whole of a long page later prose dilutes the
    * signal (live-observed 2026-05-13: a TipRanks 56 KB fetch with its body
    * low in the page read as not chrome).  Worst case (no snippet cached) the
    * page goes back as it is. */
   if (content && content_size > 0) {
      chrome_metrics_t metrics;
      const size_t sample = content_size < URL_CHROME_SAMPLE_CHARS ? content_size
                                                                   : URL_CHROME_SAMPLE_CHARS;
      bool is_chrome = markdown_is_chrome_dominated(content, sample, &metrics);
      if (is_chrome) {
         char snippet[1024];
         if (url_snippet_cache_get(value, snippet, sizeof(snippet))) {
            OLOG_INFO("url_tool: chrome-dominated fetch (link_density=%.2f/KB, "
                      "paragraph_density=%.2f/KB) — cached snippet put first",
                      metrics.link_density, metrics.paragraph_density);
            const char *sub_prefix = "Source page is heavy-chrome; concise summary from "
                                     "the search index first, then the page:\n\n";
            const char *sub_sep = "\n\n---\n\n";
            const size_t sub_prefix_len = strlen(sub_prefix);
            const size_t snippet_len = strlen(snippet);
            const size_t sep_len = strlen(sub_sep);
            const size_t total = sub_prefix_len + snippet_len + sep_len + content_size;
            char *replacement = malloc(total + 1);
            if (replacement) {
               char *at = replacement;
               memcpy(at, sub_prefix, sub_prefix_len);
               at += sub_prefix_len;
               memcpy(at, snippet, snippet_len);
               at += snippet_len;
               memcpy(at, sub_sep, sep_len);
               at += sep_len;
               memcpy(at, content, content_size);
               replacement[total] = '\0';
               free(content);
               content = replacement;
               content_size = total;
            }
            /* On allocation failure: keep the original chrome content
             * rather than dropping the result. */
         } else {
            OLOG_INFO("url_tool: chrome-dominated fetch (link_density=%.2f/KB, "
                      "paragraph_density=%.2f/KB) but no cached snippet — keeping raw",
                      metrics.link_density, metrics.paragraph_density);
         }
      } else if (metrics.total_bytes > 0) {
         /* Detection ran above the sample-size floor and decided "not
          * chrome." Log the metrics so near-misses are diagnosable from
          * the daemon log — operators can see how close a page came to
          * triggering and tune thresholds against real fixtures. */
         OLOG_INFO("url_tool: below chrome threshold (link_density=%.2f/KB, "
                   "paragraph_density=%.2f/KB) — keeping raw",
                   metrics.link_density, metrics.paragraph_density);
      }
   }

   /* Sanitize content to remove invalid UTF-8/control chars before sending to LLM */
   if (content) {
      sanitize_utf8_for_json(content);
   }

   /* The page is framed as the web's text (TOOL_FRAME_WEB) when the tool loop
    * finishes the result, after it is neutralized, so a page can't end it. */
   return content;
}

/* ========== Public API ========== */

int url_tool_register(void) {
   return tool_registry_register(&url_metadata);
}
