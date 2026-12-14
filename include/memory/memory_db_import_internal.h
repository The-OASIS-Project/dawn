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
 * What the memory import's two writers share: memory_db_import.c (the chunk,
 * facts and preferences) hands entities, summaries, relations and contacts to
 * memory_db_import_graph.c.  Both run with the database lock held, inside the
 * chunk's transaction.  Nothing else includes it.
 */

#ifndef MEMORY_DB_IMPORT_INTERNAL_H
#define MEMORY_DB_IMPORT_INTERNAL_H

#ifndef MEMORY_DB_IMPORT_INTERNAL_ALLOWED
#error "memory_db_import_internal.h is private to the memory import's writer"
#endif

#include <stdbool.h>
#include <stdint.h>

#include "memory/memory_db_import.h"

#ifdef __cplusplus
extern "C" {
#endif

/** The graph rows' statements for one chunk (prepared on first use). */
typedef struct memory_db_import_graph memory_db_import_graph_t;

/**
 * @brief Decide (and, on commit, write) one entity, summary, relation or
 *        contact row
 *
 * Caller holds the lock (and, on commit, the chunk's transaction).
 *
 * @param g       The chunk's statements (*g NULL at first; free with
 *                memory_db_import_graph_free)
 * @param user_id Owner
 * @param opts    Commit or preview
 * @param row     The row (not decided yet)
 * @param index   Its index in the caller's whole list
 */
void memory_db_import_graph_row(memory_db_import_graph_t **g,
                                int user_id,
                                const memory_db_import_opts_t *opts,
                                memory_db_import_row_t *row,
                                int index);

/**
 * @brief Free a chunk's graph statements (NULL: nothing)
 *
 * @param g The statements
 */
void memory_db_import_graph_free(memory_db_import_graph_t *g);

#ifdef __cplusplus
}
#endif

#endif /* MEMORY_DB_IMPORT_INTERNAL_H */
