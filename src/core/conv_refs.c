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
 * Conversation links: the parse and the rewrite (conv_refs.h).  No database.
 */

#include "core/conv_refs.h"

#include <stdlib.h>
#include <string.h>

#include "utils/string_utils.h"

/* A fence opens with at least this many backticks or tildes. */
#define FENCE_MIN 3
/* A fence line may be indented this far (more is an indented code block). */
#define FENCE_INDENT_MAX 3
/* Longest backtick run taken to open a code span (inline code uses one or
 * two).  A longer one is literal text, which only means what follows it is
 * checked; it also bounds the run lengths whose missing closer the scan notes
 * (span_no_close, a bit per length). */
#define SPAN_RUN_MAX 16

static const char k_target[] = "conversation:";

bool conv_refs_gate(const char *text) {
   return text != NULL && strstr(text, CONV_REFS_GATE) != NULL;
}

void conv_refs_scan_init(conv_ref_scan_t *scan) {
   memset(scan, 0, sizeof(*scan));
}

/* Whether the line at @p p holds only spaces or tabs. */
static bool line_blank(const char *p) {
   while (*p == ' ' || *p == '\t') {
      p++;
   }
   return *p == '\n' || *p == '\r' || *p == '\0';
}

/* At a line start: the fence character the line opens or closes with
 * (FENCE_MIN or more of '`' or '~' after at most FENCE_INDENT_MAX spaces), or 0.
 * @p len gets the run's length; @p bare whether only white space follows it on
 * the line, which a closing fence needs. */
static char fence_at(const char *p, int *len, bool *bare) {
   int indent = 0;
   while (*p == ' ' && indent < FENCE_INDENT_MAX) {
      p++;
      indent++;
   }
   if (*p != '`' && *p != '~') {
      return 0;
   }
   const char c = *p;
   int n = 0;
   while (p[n] == c) {
      n++;
   }
   *len = n;
   const char *q = p + n;
   while (*q == ' ' || *q == '\t' || *q == '\r') {
      q++;
   }
   *bare = *q == '\n' || *q == '\0';
   return n >= FENCE_MIN ? c : 0;
}

/* 1 to CONV_REFS_ID_DIGITS_MAX digits at @p p, no leading zero: their value in
 * @p out and their count; 0 when there are none or too many. */
static size_t id_at(const char *p, int64_t *out) {
   if (*p < '1' || *p > '9') {
      return 0;
   }
   int64_t v = 0;
   size_t n = 0;
   while (p[n] >= '0' && p[n] <= '9') {
      if (n == CONV_REFS_ID_DIGITS_MAX) {
         return 0;
      }
      v = v * 10 + (p[n] - '0');
      n++;
   }
   *out = v;
   return n;
}

/* Whether the byte at @p i follows an odd run of backslashes (Markdown's
 * escape), counting back no further than @p stop. */
static bool escaped(const char *text, size_t i, size_t stop) {
   size_t n = 0;
   while (i > stop && text[i - 1] == '\\') {
      i--;
      n++;
   }
   return (n % 2) == 1;
}

/* The link whose "](conversation:" is at @p close, its "[" no earlier than
 * @p floor; false when it isn't a well-formed one. */
static bool link_at(const char *text, size_t close, size_t floor, conv_ref_link_t *out) {
   /* The target: digits, optionally "#" and digits, then ")". */
   const char *p = text + close + 2 + (sizeof(k_target) - 1);
   int64_t conv = 0;
   int64_t msg = 0;
   size_t n = id_at(p, &conv);
   if (n == 0) {
      return false;
   }
   p += n;
   const char *hash = NULL;
   if (*p == '#') {
      hash = p;
      n = id_at(p + 1, &msg);
      if (n == 0) {
         return false;
      }
      p += 1 + n;
   }
   if (*p != ')') {
      return false;
   }

   /* The words: back to the "[" that balances this "]", on this line. */
   const size_t lowest = close > CONV_REFS_WORDS_MAX ? close - CONV_REFS_WORDS_MAX - 1 : 0;
   const size_t stop = floor > lowest ? floor : lowest;
   if (escaped(text, close, stop)) {
      return false;
   }
   int depth = 1;
   size_t open = close;
   while (open > stop) {
      open--;
      if ((text[open] == '[' || text[open] == ']') && escaped(text, open, stop)) {
         continue; /* literal text to a Markdown renderer */
      }
      if (text[open] == ']') {
         depth++;
      } else if (text[open] == '[' && --depth == 0) {
         break;
      }
   }
   if (depth != 0 || close - open < 2 || (open > 0 && text[open - 1] == '!')) {
      return false; /* no "[", no words, or an image */
   }
   out->start = open;
   out->words = open + 1;
   out->words_len = close - open - 1;
   out->msg_at = hash ? (size_t)(hash - text) : 0;
   out->end = (size_t)(p - text) + 1;
   out->conv_id = conv;
   out->msg_id = msg;
   return true;
}

/* Whether a run of exactly @p n backticks follows @p p before its paragraph
 * ends (a blank line or the end of the text): a run with none is literal text
 * to a Markdown renderer, not a code span. */
static bool span_closes(const char *p, size_t n) {
   while (*p != '\0') {
      if (*p == '\n' && line_blank(p + 1)) {
         return false;
      }
      if (*p == '`') {
         size_t m = 0;
         while (p[m] == '`') {
            m++;
         }
         if (m == n) {
            return true;
         }
         p += m;
         continue;
      }
      p++;
   }
   return false;
}

bool conv_refs_next(const char *text, conv_ref_scan_t *scan, conv_ref_link_t *out) {
   if (text == NULL) {
      return false;
   }
   size_t i = scan->pos;
   while (text[i] != '\0') {
      if (i == scan->line_start) {
         if (line_blank(text + i)) {
            scan->span_run = 0; /* a code span ends with its paragraph */
            scan->span_no_close = 0;
         }
         int flen = 0;
         bool bare = false;
         const char f = scan->span_run == 0 ? fence_at(text + i, &flen, &bare) : 0;
         if (f != 0 && scan->fence == 0) {
            scan->fence = f;
            scan->fence_len = flen;
         } else if (f == scan->fence && f != 0 && flen >= scan->fence_len && bare) {
            /* As a markdown renderer closes one: the same character, a run no
             * shorter than the opening one, nothing after it. */
            scan->fence = 0;
         }
         if (scan->fence != 0 || f != 0) {
            /* A fence line or a line inside a fence: none of it is prose. */
            const char *nl = strchr(text + i, '\n');
            if (nl == NULL) {
               break;
            }
            i = (size_t)(nl - text) + 1;
            scan->line_start = i;
            scan->floor = i;
            continue;
         }
      }
      const char c = text[i];
      if (c == '\n') {
         scan->line_start = i + 1;
         i++;
         continue;
      }
      if (c == '`') {
         size_t n = 0;
         while (text[i + n] == '`') {
            n++;
         }
         if (scan->span_run == 0) {
            /* A span opens only where it closes in its paragraph.  The search
             * is bounded: a found closer ends the span the scan then walks, and
             * a run length found closing nowhere is noted and not searched for
             * again in the paragraph, so a paragraph is walked at most
             * SPAN_RUN_MAX + 2 times. */
            const uint32_t bit = n <= SPAN_RUN_MAX ? (uint32_t)1 << n : 0;
            if (bit != 0 && (scan->span_no_close & bit) == 0) {
               if (span_closes(text + i + n, n)) {
                  scan->span_run = n;
               } else {
                  scan->span_no_close |= bit;
               }
            }
         } else if (scan->span_run == n) {
            scan->span_run = 0;
            scan->floor = i + n; /* a link's words don't reach into code */
         }
         i += n;
         continue;
      }
      if (scan->span_run == 0 && c == ']' &&
          strncmp(text + i, CONV_REFS_GATE, sizeof(CONV_REFS_GATE) - 1) == 0) {
         const size_t floor = scan->floor > scan->line_start ? scan->floor : scan->line_start;
         if (link_at(text, i, floor, out)) {
            scan->pos = out->end;
            scan->floor = out->end;
            return true;
         }
      }
      i++;
   }
   scan->pos = i;
   return false;
}

char *conv_refs_rewrite(const char *text, conv_ref_decide_fn decide, void *ctx) {
   const size_t len = strlen(text);
   char *out = malloc(len + 1);
   if (out == NULL) {
      return NULL;
   }
   size_t w = 0;
   size_t from = 0;
   conv_ref_scan_t scan;
   conv_refs_scan_init(&scan);
   conv_ref_link_t link;
   while (conv_refs_next(text, &scan, &link)) {
      const conv_ref_action_t action = decide(&link, ctx);
      if (action == CONV_REF_KEEP || (action == CONV_REF_DROP_MSG && link.msg_at == 0)) {
         continue;
      }
      memcpy(out + w, text + from, link.start - from);
      w += link.start - from;
      if (action == CONV_REF_WORDS) {
         memcpy(out + w, text + link.words, link.words_len);
         w += link.words_len;
      } else {
         memcpy(out + w, text + link.start, link.msg_at - link.start);
         w += link.msg_at - link.start;
         out[w++] = ')';
      }
      from = link.end;
   }
   memcpy(out + w, text + from, len - from);
   w += len - from;
   out[w] = '\0';
   return out;
}

/* Bytes of the UTF-8 character at @p p to leave out of a title, 0 to keep it. */
static size_t title_drop(const unsigned char *p) {
   if (p[0] < 0x20 || p[0] == 0x7F) {
      return 1;
   }
   if (p[0] == 0xC2 && p[1] >= 0x80 && p[1] <= 0x9F) {
      return 2; /* C1 */
   }
   if (p[0] == 0xE2 && p[1] == 0x80 && (p[2] == 0x8B || (p[2] >= 0xAA && p[2] <= 0xAE))) {
      return 3; /* zero-width space; bidi embeddings and overrides */
   }
   if (p[0] == 0xE2 && p[1] == 0x81 && (p[2] == 0xA0 || (p[2] >= 0xA6 && p[2] <= 0xA9))) {
      return 3; /* word joiner; bidi isolates */
   }
   if (p[0] == 0xEF && p[1] == 0xBB && p[2] == 0xBF) {
      return 3; /* BOM */
   }
   return 0;
}

/* Whether the byte at @p p is an inline Markdown marker to leave out of link
 * words, which are shown as plain text: every "*" and backtick (emphasis and
 * code), and a "_" at either end of a word (emphasis; one inside a word, as in
 * snake_case, is the word's own). */
static bool words_marker(const char *p, size_t w, const char *out) {
   if (*p == '*' || *p == '`') {
      return true;
   }
   if (*p != '_') {
      return false;
   }
   const char next = p[1];
   return w == 0 || out[w - 1] == ' ' || next == '\0' || next == ' ' || next == '\t' ||
          next == '\n' || next == '\r' || next == '*' || next == '`' || next == '_';
}

/* @p src (@p len bytes) as one clean line in @p out, at most @p max bytes
 * before "...": what title_drop names removed, a run of white space one space,
 * no space at either end, invalid UTF-8 repaired, cut on a character; with
 * @p words, inline Markdown markers removed too (words_marker). */
static void label_clean(const char *src, size_t len, bool words, char *out, size_t max) {
   out[0] = '\0';
   /* A copy first: the drops below compare multi-byte sequences, so they must
    * see valid UTF-8. */
   char *copy = strndup(src, len);
   if (copy == NULL) {
      return;
   }
   sanitize_utf8_for_json(copy);
   const unsigned char *p = (const unsigned char *)copy;
   size_t w = 0;
   bool cut = false;
   while (*p) {
      /* A tab or line break separates words, as a space does. */
      const bool space = *p == ' ' || *p == '\t' || *p == '\n' || *p == '\r';
      size_t drop = space ? 1 : title_drop(p);
      if (drop == 0 && words && words_marker((const char *)p, w, out)) {
         drop = 1;
      }
      if (drop > 0) {
         if (space && w > 0 && out[w - 1] != ' ') {
            if (w >= max) {
               cut = true;
               break;
            }
            out[w++] = ' ';
         }
         p += drop;
         continue;
      }
      size_t clen = 1;
      while ((p[clen] & 0xC0) == 0x80) {
         clen++;
      }
      if (w + clen > max) {
         cut = true;
         break;
      }
      memcpy(out + w, p, clen);
      w += clen;
      p += clen;
   }
   if (w > 0 && out[w - 1] == ' ') {
      w--;
   }
   if (cut) {
      memcpy(out + w, "...", 3);
      w += 3;
   }
   out[w] = '\0';
   free(copy);
}

void conv_refs_title_clean(const char *title, char *out, size_t size) {
   if (size == 0) {
      return;
   }
   out[0] = '\0';
   if (title != NULL && size >= CONV_REFS_LABEL_SIZE) {
      label_clean(title, strlen(title), false, out, CONV_REFS_TITLE_MAX);
   }
}

void conv_refs_words_clean(const char *words, size_t len, char *out, size_t size) {
   if (size == 0) {
      return;
   }
   out[0] = '\0';
   if (words != NULL && size >= CONV_REFS_WORDS_SIZE) {
      label_clean(words, len, true, out, CONV_REFS_WORDS_MAX);
   }
}
