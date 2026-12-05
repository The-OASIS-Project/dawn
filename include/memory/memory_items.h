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
 * Memory items by id: the text and details of the entities, facts, summaries
 * and relations a memory graph names ("entity:412", "fact:8502", ...), for a
 * client showing them.  Read-only, owner-scoped, and live in the graph's
 * sense (memory_graph.h): what the graph would send, nothing else.
 */

#ifndef MEMORY_ITEMS_H
#define MEMORY_ITEMS_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct json_object;

/** Ids one request may name. */
#define MEMORY_ITEMS_MAX 50

typedef enum {
   MEMORY_ITEM_ENTITY,
   MEMORY_ITEM_FACT,
   MEMORY_ITEM_SUMMARY,
   MEMORY_ITEM_RELATION,
} memory_item_kind_t;

/**
 * @brief Parse an item id: "entity:", "fact:", "summary:" or "relation:"
 *        then a positive decimal integer, nothing after it
 *
 * @return SUCCESS, or FAILURE for anything else (NULL included)
 */
int memory_item_id_parse(const char *item_id, memory_item_kind_t *kind_out, int64_t *id_out);

/**
 * @brief The items @p item_ids name, as JSON objects, in order
 *
 * One object per id that names a live item of @p user_id: a canonical
 * entity, a fact the Memory panel lists, any summary, an open relation
 * between two distinct entities.  An id that is malformed, missing, another user's,
 * no longer live, or a repeat of an earlier one is left out.  Text is sent
 * whole.  Nothing is written (no access counts).
 *
 * @param n        At most MEMORY_ITEMS_MAX (the caller refuses more)
 * @param out      A new JSON array on SUCCESS; the caller puts it
 * @return SUCCESS, or FAILURE (a database error, or @p n out of range)
 */
int memory_items_read(int user_id, const char *const *item_ids, int n, struct json_object **out);

#ifdef __cplusplus
}
#endif

#endif /* MEMORY_ITEMS_H */
