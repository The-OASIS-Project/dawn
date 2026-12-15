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
 * The pointer after a recalled conversation summary (memory_summary_pointer.h).
 */

#include "memory/memory_summary_pointer.h"

#include <stdio.h>
#include <stdlib.h>

#include "memory/memory_db_provenance.h"

size_t memory_summary_pointer(char *buf,
                              size_t size,
                              const memory_provenance_t *src,
                              int64_t turn_conv) {
   if (size == 0) {
      return 0;
   }
   buf[0] = '\0';
   /* A conversation with no range (or half of one) gives context_expand
    * nothing to read. */
   if (src == NULL || src->conv_id <= 0 || src->msg_id_start <= 0 ||
       src->msg_id_end < src->msg_id_start) {
      return 0;
   }
   const int n = snprintf(buf, size,
                          "   -> context_expand conversation_id=%lld start_id=%lld end_id=%lld%s",
                          (long long)src->conv_id, (long long)src->msg_id_start,
                          (long long)src->msg_id_end,
                          src->conv_id == turn_conv ? " (this conversation)" : "");
   if (n < 0 || (size_t)n >= size) {
      buf[0] = '\0';
      return 0;
   }
   return (size_t)n;
}

/* The four arrays of the provenance read (memory_db_summaries_get_sources),
 * n entries each, in one allocation in this order. */
enum {
   SRC_IDS,
   SRC_CONV,
   SRC_START,
   SRC_END,
   SRC_ARRAYS
};

void memory_summary_lines_append(strbuf_t *sb,
                                 int user_id,
                                 const memory_summary_t *s,
                                 int n,
                                 int64_t turn_conv) {
   if (n <= 0) {
      return;
   }
   int64_t *src = calloc((size_t)n * SRC_ARRAYS, sizeof(*src));
   if (src != NULL) {
      int64_t *ids = src + SRC_IDS * n;
      for (int i = 0; i < n; i++) {
         ids[i] = s[i].id;
      }
      /* A failed read prints the lines without pointers. */
      if (memory_db_summaries_get_sources(user_id, ids, n, src + SRC_CONV * n, src + SRC_START * n,
                                          src + SRC_END * n) != MEMORY_DB_SUCCESS) {
         free(src);
         src = NULL;
      }
   }
   for (int i = 0; i < n; i++) {
      char pointer[MEMORY_SUMMARY_POINTER_MAX];
      pointer[0] = '\0';
      if (src != NULL) {
         const memory_provenance_t from = { .conv_id = src[SRC_CONV * n + i],
                                            .msg_id_start = src[SRC_START * n + i],
                                            .msg_id_end = src[SRC_END * n + i] };
         memory_summary_pointer(pointer, sizeof(pointer), &from, turn_conv);
      }
      if (strbuf_appendf(sb, "- %s (Topics: %s)%s%s\n", s[i].summary, s[i].topics,
                         outside_is_tainted(s[i].outside) ? MEMORY_OUTSIDE_MARK : "",
                         pointer) < 0) {
         break;
      }
   }
   free(src);
}
