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
 * Memory import: a DAWN memory file (the JSON export) or pasted text (one
 * memory per line, as another assistant lists them) read, matched against the
 * user's store and, on commit, added.  One merge rule: add what's missing,
 * never change what's here, so importing the same file twice changes nothing.
 * A preview runs the same code and writes nothing.
 */

#ifndef MEMORY_IMPORT_H
#define MEMORY_IMPORT_H

#include <json-c/json.h>
#include <stdbool.h>
#include <stddef.h>

#include "memory/memory_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Largest file or paste an import reads (bytes). */
#define MEMORY_IMPORT_MAX_BYTES (32u * 1024u * 1024u)

/** Most memories a pasted list (or a text file) holds. */
#define MEMORY_IMPORT_MAX_TEXT_LINES 2000

/** Most rows a memory file holds, of every kind together. */
#define MEMORY_IMPORT_MAX_ROWS 200000

/** Entries each attention list of the report holds (its count is the total). */
#define MEMORY_IMPORT_LIST_MAX 100

/** New facts the report shows as they will be stored. */
#define MEMORY_IMPORT_SAMPLE_MAX 50

/** Rows matched and written in one hold of the database lock (one transaction). */
#define MEMORY_IMPORT_CHUNK_ROWS 500

/** The same for pasted text, whose near-duplicate check scans the user's facts
 *  for every line (about 2.6 ms a line at 17,500 facts on a Jetson Orin). */
#define MEMORY_IMPORT_TEXT_CHUNK_ROWS 50

/** Pause between chunks, so other users of the database get a turn (ms). */
#define MEMORY_IMPORT_CHUNK_PAUSE_MS 5

/** An outside DAWN file's fact is kept whole up to the summary bound (with its
 *  NUL; a trusted one keeps it whole, memory_import_file_bound); a pasted line
 *  up to MEMORY_FACT_TEXT_MAX. */
#define MEMORY_IMPORT_FILE_FACT_MAX MEMORY_SUMMARY_MAX

/** An outside file's summary is kept up to this (with its NUL; a trusted one
 *  whole): stored summaries can pass MEMORY_SUMMARY_MAX, which bounds only the
 *  struct that reads them. */
#define MEMORY_IMPORT_SUMMARY_MAX 4096

/** A file's entity name and a relation's literal object, with the NUL. */
#define MEMORY_IMPORT_NAME_MAX 256

/** A contact's value and label, with the NUL. */
#define MEMORY_IMPORT_CONTACT_VALUE_MAX 256
#define MEMORY_IMPORT_CONTACT_LABEL_MAX 64

/** A trusted file's contact field type other than email, phone or address, with
 *  the NUL (as the memory tool's save_contact stores one). */
#define MEMORY_IMPORT_CONTACT_FIELD_MAX 32

/** Confidence for an imported fact or preference that doesn't give one, and the
 *  most a file's own may claim (it may give less). */
#define MEMORY_IMPORT_DEFAULT_CONFIDENCE 0.8f

/** Confidence of a pasted line. */
#define MEMORY_IMPORT_TEXT_CONFIDENCE 0.7f

typedef enum {
   MEMORY_IMPORT_FORMAT_AUTO, /**< JSON when the body starts with '{', else text */
   MEMORY_IMPORT_FORMAT_JSON,
   MEMORY_IMPORT_FORMAT_TEXT,
} memory_import_format_t;

typedef struct {
   int user_id;
   bool commit;            /**< write (false: preview, nothing written) */
   bool include_forgotten; /**< import rows the user forgot after the file, and drop the records */
   /** A JSON file is the user's own DAWN backup: its tags, confidence and
    *  origins are kept as written (a filter hit is listed, not re-tagged).
    *  Off: confidence capped at the import default, origin import, a filter
    *  hit stored as outside text.  Text carries none, so it changes nothing
    *  there. */
   bool as_in_file;
   /** Replace the user's memory with the file (version 2 only): everything
    *  there is deleted and the file's rows written, in one transaction, after
    *  a copy of what was there is saved (memory_export_saved_*).  A preview
    *  matches nothing in the store and reports what would be removed. */
   bool replace;
   /** With replace: put back the copy the last Replace saved (the body is
    *  ignored).  It is DAWN's own file, so it is kept as written whatever
    *  as_in_file says (its entities' photos too).  It is a Replace like any
    *  other: a copy of what it replaces is saved. */
   bool from_saved;
   memory_import_format_t format;
} memory_import_opts_t;

/**
 * @brief Import @p body for @p opts->user_id
 *
 * A commit holds the user's memory extraction while it writes (waiting up to
 * MEMORY_FORGET_WAIT_SEC for one already running) and writes in chunks of
 * MEMORY_IMPORT_CHUNK_ROWS; it stops between chunks when the daemon is
 * stopping, and reports how far it got.  Reads the database: call with no lock
 * held, never on a thread that must not wait.
 *
 * @param opts      Who and how
 * @param body      The file or pasted text (need not be NUL-terminated); NULL is
 *                  an empty file, refused as one, whatever @p len says
 * @param len       Its length
 * @param added_out Rows added, and an entity made the user's own, counted as
 *                  one (may be NULL)
 * A commit's end steps, with no lock held: entities it added that nothing
 * names are removed (unused), the embedding caches invalidated and the
 * backfill asked for.  Note glosses and the graph push are the caller's.
 *
 * A Replace (opts->replace) is one hold of the database lock and one
 * transaction (memory_db_replace_begin): what is there is read and deleted,
 * the file's rows written, and a copy of what was there saved (written while
 * the transaction is open, put in place after it commits).  Anything that
 * fails (a row the database refuses, the copy, a stop) rolls it all back.
 *
 * @return The report (caller puts it): {success, error?, format, version?,
 *         exported_at?, include_forgotten, as_in_file, facts{...},
 *         preferences{...}, entities{...}, summaries{...}, relations{...},
 *         contacts{...}, attention{...}, sample[], not_imported?, stopped?,
 *         applied?, total?, replace?{removes{...}, saved, saved_days,
 *         from_saved, saved_copy?{at, until}}}; NULL only when out of memory
 */
json_object *memory_import_run(const memory_import_opts_t *opts,
                               const char *body,
                               size_t len,
                               int *added_out);

#ifdef __cplusplus
}
#endif

#endif /* MEMORY_IMPORT_H */
