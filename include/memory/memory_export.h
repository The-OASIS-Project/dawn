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
 * Memory export: the user's memories as DAWN's own complete file (JSON,
 * version 2: every memory table, history and links included) or as a plain
 * list another assistant can read.  Both import back through memory_import as
 * "nothing new" into the store they came from.  The download writes a
 * temporary file under <data_dir>/memory-exports/.
 */

#ifndef MEMORY_EXPORT_H
#define MEMORY_EXPORT_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/** The text export's first line.  An import that finds it first (after blank
 *  lines) reads the text as DAWN's own file, not as a pasted list. */
#define MEMORY_EXPORT_TEXT_TITLE "# My Memories"

/** The JSON file's version: what memory_import reads fully. */
#define MEMORY_EXPORT_VERSION 2

/** The directory under the data directory that export files are written in
 *  (0700).  Only files named "export-*" in it are temporary: they are written,
 *  opened for serving and unlinked in one call on the WebUI's service thread,
 *  and memory_export_sweep() removes any a stop left.  Nothing else in the
 *  directory is ever touched by the sweep. */
#define MEMORY_EXPORT_DIR_NAME "memory-exports"

typedef enum {
   MEMORY_EXPORT_JSON, /**< DAWN's file, version 2 */
   MEMORY_EXPORT_TEXT, /**< "# My Memories": current facts and preferences */
} memory_export_format_t;

/** Rows an export wrote, per kind. */
typedef struct {
   int facts; /**< current and history */
   int preferences;
   int entities;
   int summaries;
   int relations;
   int contacts;
} memory_export_counts_t;

/**
 * @brief Write @p user_id's memories to @p fd
 *
 * JSON: version 2, every kind (see docs/WEBSOCKET_PROTOCOL.md, "The version 2
 * file"); text: the current facts, by confidence, and the preferences, one per
 * line.  Reads the database in one hold of its lock, then writes with no lock
 * held.  Call with no lock held.
 *
 * @param user_id Owner
 * @param format  Which file
 * @param fd      Where (not closed)
 * @param counts  Receives what was written (may be NULL)
 * @return SUCCESS, or FAILURE when the database can't be read, memory runs
 *         out or the write fails
 */
int memory_export_write(int user_id,
                        memory_export_format_t format,
                        int fd,
                        memory_export_counts_t *counts);

/**
 * @brief Write @p user_id's export to a new temporary file (0600, in the 0700
 *        directory <data_dir>/memory-exports), named only from the user id
 *
 * The caller serves it and removes it.
 *
 * @param user_id  Owner
 * @param format   Which file
 * @param path     Receives the file's path
 * @param size     @p path's size
 * @param counts   Receives what was written (may be NULL)
 * @return SUCCESS, or FAILURE (no file left behind)
 */
int memory_export_temp_file(int user_id,
                            memory_export_format_t format,
                            char *path,
                            size_t size,
                            memory_export_counts_t *counts);

/**
 * @brief Remove every temporary export file ("export-*", regular files only),
 *        left by a stop between writing one and unlinking it
 *
 * Call only on the thread that writes and serves exports (or before it runs):
 * a file it is between writing and serving would be removed.
 */
void memory_export_sweep(void);

#ifdef __cplusplus
}
#endif

#endif /* MEMORY_EXPORT_H */
