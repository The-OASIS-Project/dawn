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

#include <stdbool.h>
#include <stddef.h>
#include <time.h>

#ifdef __cplusplus
extern "C" {
#endif

/** The text export's first line.  An import that finds it first (after blank
 *  lines) reads the text as DAWN's own file, not as a pasted list. */
#define MEMORY_EXPORT_TEXT_TITLE "# My Memories"

/** The JSON file's version: what memory_import reads fully. */
#define MEMORY_EXPORT_VERSION 2

/** The directory under the data directory that export files are written in
 *  (0700).  Two kinds of file live in it, told apart by name:
 *  - "export-*": temporary downloads, written, opened for serving and unlinked
 *    in one call on the WebUI's service thread; memory_export_sweep() removes
 *    any a stop left, and touches nothing else.
 *  - "saved-u<id>.json": the copy of a user's memory a Replace saved
 *    (memory_export_saved_*), kept MEMORY_EXPORT_SAVED_DAYS; only
 *    memory_export_saved_sweep() ages it out.  Never name one "export-*". */
#define MEMORY_EXPORT_DIR_NAME "memory-exports"

/** Days a Replace's saved copy of what was there is kept. */
#define MEMORY_EXPORT_SAVED_DAYS 7

/* Forward: the snapshot an export is written from (memory/memory_db_export.h). */
struct memory_export_snapshot;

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
 * @brief Write @p snap as @p format to @p fd (no database read, no lock)
 *
 * @param snap   The snapshot (memory_db_export_snapshot or _locked)
 * @param format Which file
 * @param copy_token JSON, a Replace's saved copy only (else NULL): the copy's
 *               mark ("copy" on the first line), and each entity's photo id
 *               (an image of this install, meaningless anywhere else)
 * @param fd     Where (not closed)
 * @param counts Receives what was written (may be NULL)
 * @return SUCCESS, or FAILURE when memory runs out or the write fails
 */
int memory_export_write_snapshot(const struct memory_export_snapshot *snap,
                                 memory_export_format_t format,
                                 const char *copy_token,
                                 int fd,
                                 memory_export_counts_t *counts);

/**
 * @brief <data_dir>/memory-exports into @p out
 *
 * @param out  Receives the path
 * @param size @p out's size
 * @param make Make it (0700, and narrow a wider one) when missing
 * @return true when it is there (made, with @p make), false otherwise
 */
bool memory_export_dir(char *out, size_t size, bool make);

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

/*
 * A Replace's saved copy: what the user's memory was before it, as a version 2
 * file, one per user, <data_dir>/memory-exports/saved-u<id>.json (0600).  It
 * is written while the Replace's transaction is still open and put in place
 * only after it commits:
 *   1. a new random token: written in the Replace's transaction as the user's
 *      copy mark (memory_db_replace_mark_copy), and on the copy's first line;
 *   2. memory_export_saved_write: "saved-u<id>.json.tmp", fsynced, renamed to
 *      "saved-u<id>.json.new" (a complete copy), directory fsynced;
 *   3. the Replace commits, its mark with it (or rolls back, the mark too:
 *      memory_export_saved_discard removes the ".new");
 *   4. memory_export_saved_promote: ".new" renamed over the copy, directory
 *      fsynced, then the mark removed.
 * A stop, or a rename that fails, leaves a ".new" only between 2 and 4.  The
 * user's next Replace settles it first (memory_export_saved_settle), and the
 * next start does for every user (memory_export_saved_recover): a ".new" whose
 * token is the user's committed mark is the copy of what that Replace
 * replaced, and is put in place; any other (the Replace never committed, or a
 * token missing or unreadable) is no copy of anything lost (the start removes
 * it and keeps the older copy).  Then every mark goes.  When a mark can't be
 * read, nothing is decided: files and marks stay.  A ".tmp" is half written:
 * removed.
 */

/** A copy's token: hex characters (with the NUL, one more). */
#define MEMORY_EXPORT_COPY_TOKEN_LEN 32

/**
 * @brief A new random copy token (step 1 above)
 *
 * @param out Receives it (MEMORY_EXPORT_COPY_TOKEN_LEN hex characters)
 * @return SUCCESS, or FAILURE when no randomness could be read
 */
int memory_export_saved_new_token(char out[MEMORY_EXPORT_COPY_TOKEN_LEN + 1]);

/**
 * @brief The saved copy's path for @p user_id (whether there is one or not)
 *
 * @return true when it fits @p size and the data directory is known
 */
bool memory_export_saved_path(int user_id, char *path, size_t size);

/**
 * @brief Write @p snap as the user's new copy (step 2 above), marked with
 *        @p token on its first line: complete and
 *        durable on return, not yet in place.  The copy is DAWN's own, so each
 *        entity's photo id is in it too (a "photo" member the import reads only
 *        when putting the copy back).
 *
 * @return SUCCESS, MEMORY_EXPORT_SAVED_TOO_LARGE (past MEMORY_IMPORT_MAX_BYTES:
 *         it could never be put back), or FAILURE (nothing left behind either
 *         way; the old copy untouched)
 */
int memory_export_saved_write(int user_id,
                              const struct memory_export_snapshot *snap,
                              const char *token);

/**
 * @brief The new copy in place of the old one, then the user's copy mark
 *        removed (step 4 above).  Call only after the Replace committed.
 *
 * @return SUCCESS, or FAILURE (logged; the new copy stays as ".new", which the
 *         next start puts in place: its mark is committed)
 */
int memory_export_saved_promote(int user_id);

/**
 * @brief Before a Replace touches the files: a copy an earlier Replace of
 *        @p user_id committed but couldn't put in place (".new", its token the
 *        user's committed mark) is put in place now.  Any other ".new" is no
 *        copy of anything lost and is left (this Replace's own overwrites it).
 *        Call with the user's memory-job slot held.
 *
 * @return SUCCESS (nothing waits, or it is settled), or FAILURE: a committed
 *         copy waits and can't be put in place, or its mark can't be read
 *         (nothing removed either way)
 */
int memory_export_saved_settle(int user_id);

/** @brief Remove a new copy this Replace wrote and didn't put in place (it
 *         didn't commit). */
void memory_export_saved_discard(int user_id);

/**
 * @brief The user's saved copy, read whole into a heap buffer
 *
 * @param user_id  Owner
 * @param body     Receives the file (heap, NUL-terminated; caller frees)
 * @param len      Receives its length
 * @param saved_at Receives when it was saved (epoch s; may be NULL)
 * @return SUCCESS, MEMORY_EXPORT_SAVED_NONE when there is none, or FAILURE
 */
int memory_export_saved_read(int user_id, char **body, size_t *len, time_t *saved_at);

/** memory_export_saved_read(): the user has no saved copy. */
#define MEMORY_EXPORT_SAVED_NONE 2
/** What a request to put back a copy that isn't there is told. */
#define MEMORY_EXPORT_SAVED_NONE_TEXT "There is no saved copy to put back."
/** memory_export_saved_write(): the copy would be larger than an import reads. */
#define MEMORY_EXPORT_SAVED_TOO_LARGE 3

/**
 * @brief When the user's copy was saved (epoch s), or 0 when there is none
 */
time_t memory_export_saved_at(int user_id);

/**
 * @brief A copy saved at @p at as the wire shows it: {at, until} (epoch s;
 *        until is when the sweep may remove it)
 *
 * @return A new object (caller puts it)
 */
struct json_object *memory_export_saved_copy_json(time_t at);

/** @brief Remove the user's saved copy (Delete All: nothing of it stays). */
void memory_export_saved_remove(int user_id);

/**
 * @brief Remove every saved copy (and leftover ".tmp"/".new") older than
 *        MEMORY_EXPORT_SAVED_DAYS at @p now; never an "export-*" file
 *
 * A copy is put in place fresh (its time is when it was written), so the
 * sweep only meets copies no Replace is writing.
 */
void memory_export_saved_sweep(time_t now);

/**
 * @brief At start: a ".new" a stop left is put in place when its Replace
 *        committed, else removed; a ".tmp" removed; every copy mark cleared
 *        (see above).  Reads the database: call after it is open and before
 *        any Replace can run.
 */
void memory_export_saved_recover(void);

#ifdef __cplusplus
}
#endif

#endif /* MEMORY_EXPORT_H */
