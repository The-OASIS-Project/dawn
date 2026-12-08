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
 * Memory export: the user's memories as DAWN's own file (JSON, version 1) or
 * as a plain list another assistant can read.  Both import back through
 * memory_import as "nothing new" into the store they came from.
 */

#ifndef MEMORY_EXPORT_H
#define MEMORY_EXPORT_H

#include <json-c/json.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/** The text export's first line.  An import that finds it first (after blank
 *  lines) reads the text as DAWN's own file, not as a pasted list. */
#define MEMORY_EXPORT_TEXT_TITLE "# My Memories"

/**
 * @brief Fill an export_memories reply's payload for @p user_id
 *
 * JSON: {success, format "json", data, fact_count, pref_count, entity_count};
 * text: {success, format "text", data, fact_count, pref_count}; or
 * {success false, error}.  Facts are the ones the store treats as current (its
 * expiry setting decides), without note glosses (their notes make them), each
 * with its whole text and, when it has one, its expiry.  Reads the database: call with no lock
 * held.
 *
 * @param user_id Owner
 * @param as_text The plain list (false: the JSON file)
 * @param payload The reply's payload object, filled in
 */
void memory_export_fill(int user_id, bool as_text, json_object *payload);

#ifdef __cplusplus
}
#endif

#endif /* MEMORY_EXPORT_H */
