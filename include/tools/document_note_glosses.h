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
 * Note glosses made again: a memory gloss for each of a user's notes that has
 * none.  Notes live with documents (Layer 3), so memory can't list them; the
 * admin socket and the memory import's worker call this.
 */

#ifndef DOCUMENT_NOTE_GLOSSES_H
#define DOCUMENT_NOTE_GLOSSES_H

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Give each of @p user_id's own notes without a gloss one, tagged
 *        with the note's own outside kind
 *
 * A note that has a gloss is left as it is, so it is a no-op once they all
 * have one.  Reads and writes the database: call with no lock held.
 *
 * @param user_id      Owner (global notes of other users are not theirs)
 * @param created_out  Receives glosses made (may be NULL)
 * @param existing_out Receives notes that had one (may be NULL)
 * @param failed_out   Receives notes whose gloss couldn't be made (may be NULL)
 * @return SUCCESS, or FAILURE when the notes couldn't be listed (the counts
 *         say how far it got)
 */
int document_note_glosses_rebuild(int user_id,
                                  int *created_out,
                                  int *existing_out,
                                  int *failed_out);

#ifdef __cplusplus
}
#endif

#endif /* DOCUMENT_NOTE_GLOSSES_H */
