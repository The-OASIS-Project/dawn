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
 * What the memory import's units share: one import's state.
 * memory_import_parse.c reads the file into rows, memory_import.c plans and
 * applies them, memory_import_report.c reports what became of each.  Nothing
 * else includes it.
 */

#ifndef MEMORY_IMPORT_INTERNAL_H
#define MEMORY_IMPORT_INTERNAL_H

#ifndef MEMORY_IMPORT_INTERNAL_ALLOWED
#error "memory_import_internal.h is private to the memory import"
#endif

#include <json-c/json.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "memory/memory_db_import.h"
#include "memory/memory_import.h"

#ifdef __cplusplus
extern "C" {
#endif

/** What a row owns and how it was prepared (rows[i]'s, by index). */
typedef struct {
   char *text;
   char *category;
   char *fold;
   char *fold_full; /**< a fact cut to fit: the fold of its text as given */
   char *stems;
   bool shortened;
   bool marked; /**< the injection filter flagged it: stored as outside text */
} memory_import_row_extra_t;

/** A forget record (memory_import.c's own). */
struct memory_import_forget;

/** One import's state. */
typedef struct {
   const memory_import_opts_t *opts;
   bool json;
   bool dawn_text; /**< DAWN's own text export: file rules, not a pasted list's */
   int version;
   int64_t exported_at; /**< 0: missing, or not a time before now */
   int entities;        /**< a v1 file's graph, not imported */
   int relations;
   memory_db_import_row_t *rows;
   memory_import_row_extra_t *extra;
   int n;
   int cap;
   struct memory_import_forget *forgets; /**< sorted by fold */
   int64_t *forget_ids;                  /**< in the same order */
   int n_forgets;
   int applied; /**< rows decided before the import stopped (n when it didn't) */
   bool stopped;
   const char *error;
   const char *reason;  /**< the error's kind, for the log (no text from the file) */
   char error_buf[160]; /**< an error with a number in it (error points here) */
} memory_import_state_t;

/** What became of one kind's rows. */
typedef struct {
   int added, known, kept_current, forgotten, expired, shortened, marked_outside, invalid, failed;
} memory_import_counts_t;

/* memory_import_parse.c */

/**
 * @brief Refuse the import
 *
 * @param imp    The import
 * @param reason The error's kind, for the log (no text from the file)
 * @param error  What the user is told
 */
void memory_import_fail(memory_import_state_t *imp, const char *reason, const char *error);

/**
 * @brief Refuse the import with a number in the error
 *
 * @param imp    The import
 * @param reason The error's kind, for the log
 * @param fmt    The error, with one %d
 * @param n      The number
 */
void memory_import_set_error_count(memory_import_state_t *imp,
                                   const char *reason,
                                   const char *fmt,
                                   int n);

/**
 * @brief A DAWN memory file into the import's rows, or an error
 *
 * @param imp  The import
 * @param body The file's JSON (need not be NUL-terminated)
 * @param len  Its length
 */
void memory_import_parse_json(memory_import_state_t *imp, const char *body, size_t len);

/**
 * @brief Pasted text or DAWN's text export into the import's rows, or an error
 *
 * @param imp  The import
 * @param body The text (need not be NUL-terminated)
 * @param len  Its length
 */
void memory_import_parse_text(memory_import_state_t *imp, const char *body, size_t len);

/**
 * @brief Whether @p body starts (after blank lines) with the text export's title
 *
 * @param body The text (need not be NUL-terminated)
 * @param len  Its length
 * @return true for DAWN's own text export
 */
bool memory_import_is_dawn_text(const char *body, size_t len);

/* memory_import_report.c */

/**
 * @brief The report of the import's rows
 *
 * @param imp       The import
 * @param facts_out Receives the fact counts
 * @param prefs_out Receives the preference counts
 * @return The report (caller puts it), or NULL when out of memory
 */
json_object *memory_import_build_report(memory_import_state_t *imp,
                                        memory_import_counts_t *facts_out,
                                        memory_import_counts_t *prefs_out);

/**
 * @brief One log line per run, counts only (never the file's text)
 *
 * @param imp The import
 * @param f   Its fact counts
 * @param p   Its preference counts
 */
void memory_import_log_run(const memory_import_state_t *imp,
                           const memory_import_counts_t *f,
                           const memory_import_counts_t *p);

#ifdef __cplusplus
}
#endif

#endif /* MEMORY_IMPORT_INTERNAL_H */
