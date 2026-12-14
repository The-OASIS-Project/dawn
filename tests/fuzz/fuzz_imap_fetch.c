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
 * libFuzzer harness for a UID FETCH answer as an IMAP server sends it, which
 * any sender's subject or name shapes: email_imap_inline_literals(), then the
 * rows and envelopes read from it (email_imap_next_fetch,
 * email_parse_envelope), as the listing reads them.  Checks: the inlined text
 * is NUL-terminated within its buffer, and the row scan always ends.  Built by
 * tests/fuzz/run_fuzzers.sh.
 */

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "tools/email_parse.h"

static void read_rows(const char *text) {
   const char *p = text, *seg = NULL;
   size_t seg_len = 0;
   uint32_t uid = 0;
   while ((p = email_imap_next_fetch(p, &seg, &seg_len, &uid)) != NULL) {
      char *row = malloc(seg_len + 1);
      if (!row)
         return;
      memcpy(row, seg, seg_len);
      row[seg_len] = '\0';
      char subj[256], name[256], addr[256];
      email_parse_envelope(row, subj, sizeof(subj), name, sizeof(name), addr, sizeof(addr));
      free(row);
   }
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
   const size_t cap = 2 * size + 1;
   char *out = malloc(cap);
   if (!out)
      return 0;
   if (email_imap_inline_literals((const char *)data, size, out, cap)) {
      if (!memchr(out, '\0', cap))
         abort();
      read_rows(out);
   }
   free(out);
   return 0;
}
