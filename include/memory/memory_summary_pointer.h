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
 * The pointer printed after a recalled conversation summary: the call that
 * reads the conversation it summarizes (context_expand with its id and
 * message range), so the model can open the source instead of guessing.
 */

#ifndef MEMORY_SUMMARY_POINTER_H
#define MEMORY_SUMMARY_POINTER_H

#include <stddef.h>
#include <stdint.h>

#include "core/strbuf.h"
#include "memory/memory_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Longest pointer: three int64 ids, the call and "(this conversation)". */
#define MEMORY_SUMMARY_POINTER_MAX 160

/**
 * @brief The pointer after a summary line, in @p buf (empty when there is none)
 *
 * None unless @p src names a conversation and a whole message range
 * (start > 0, end >= start).  Whether the source may be named at all (it
 * exists, is the user's and isn't private) is checked by the provenance read
 * that filled @p src (memory_db_summaries_get_sources), never here.  A source
 * that is @p turn_conv says so in words, so the model doesn't send the user to
 * the conversation they are in; it keeps the id, which the read needs.
 *
 * @param buf       Out: the pointer
 * @param size      Bytes of @p buf, at least MEMORY_SUMMARY_POINTER_MAX
 * @param src       The summary's source conversation and message range
 * @param turn_conv The running turn's conversation, 0 for none
 * @return The pointer's length (0 for none)
 */
size_t memory_summary_pointer(char *buf,
                              size_t size,
                              const memory_provenance_t *src,
                              int64_t turn_conv);

/**
 * @brief Append @p n summaries of @p user_id as "- text (Topics: ...)" lines,
 *        each followed by its pointer, with one batched provenance read
 * @param turn_conv The running turn's conversation (memory_summary_pointer),
 *                  0 for none
 */
void memory_summary_lines_append(strbuf_t *sb,
                                 int user_id,
                                 const memory_summary_t *s,
                                 int n,
                                 int64_t turn_conv);

#ifdef __cplusplus
}
#endif

#endif /* MEMORY_SUMMARY_POINTER_H */
