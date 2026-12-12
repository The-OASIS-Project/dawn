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
 * Note glosses made again for every note of a user that has none.
 */

#include "tools/document_note_glosses.h"

#include <stdint.h>
#include <stdlib.h>

#include "dawn_error.h"
#include "memory/memory_db.h"
#include "memory/memory_note_bridge.h"
#include "tools/document_db.h"

/* Notes listed per page. */
#define GLOSS_NOTES_PAGE 64

int document_note_glosses_rebuild(int user_id,
                                  int *created_out,
                                  int *existing_out,
                                  int *failed_out) {
   int created = 0;
   int existing = 0;
   int failed = 0;
   int rc = SUCCESS;
   document_t *notes = malloc(sizeof(document_t) * GLOSS_NOTES_PAGE);
   if (!notes || user_id <= 0) {
      rc = FAILURE;
   }
   for (int offset = 0; rc == SUCCESS;) {
      int count = 0;
      if (document_db_list_filtered(user_id, DOC_KIND_NOTES, notes, GLOSS_NOTES_PAGE, offset,
                                    &count) != SUCCESS) {
         rc = FAILURE;
         break;
      }
      for (int i = 0; i < count; i++) {
         /* Glosses are per owner: the listing also has global notes of others. */
         if (notes[i].user_id != user_id) {
            continue;
         }
         int64_t gloss_id = 0;
         memory_db_fact_find_by_note_doc_id(user_id, notes[i].id, &gloss_id);
         if (gloss_id > 0) {
            existing++;
         } else if (memory_note_bridge_upsert_gloss_from(user_id, notes[i].id, notes[i].filename,
                                                         notes[i].outside) == SUCCESS) {
            created++;
         } else {
            failed++; /* the bridge logged why (a label the filter refused, say) */
         }
      }
      if (count < GLOSS_NOTES_PAGE) {
         break;
      }
      offset += count;
   }
   free(notes);
   if (created_out) {
      *created_out = created;
   }
   if (existing_out) {
      *existing_out = existing;
   }
   if (failed_out) {
      *failed_out = failed;
   }
   return rc;
}
