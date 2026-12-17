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
 * memory_import_parse.c (and memory_import_parse_v2.c for a version 2 file)
 * reads the file into rows, memory_import_plan.c plans them (references,
 * order, repeats), memory_import.c applies them, memory_import_report.c
 * reports what became of each.  Nothing else includes it.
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
#include <time.h>

#include "memory/memory_db_import.h"
#include "memory/memory_import.h"

#ifdef __cplusplus
extern "C" {
#endif

/** The file ids a row names, by kind (0: none). */
enum {
   MEMORY_IMPORT_REF_SUBJECT = 0,     /**< a fact's or relation's subject entity */
   MEMORY_IMPORT_REF_KEEPER = 1,      /**< a fact's superseded_by */
   MEMORY_IMPORT_REF_MERGED = 2,      /**< a fact's merged_from */
   MEMORY_IMPORT_REF_ALIAS = 0,       /**< an entity's alias_of */
   MEMORY_IMPORT_REF_OBJECT = 1,      /**< a relation's object entity */
   MEMORY_IMPORT_REF_FACT = 2,        /**< a relation's fact */
   MEMORY_IMPORT_REF_CLOSED = 3,      /**< a relation's closed_by fact */
   MEMORY_IMPORT_REF_MERGED_FACT = 4, /**< a relation's merged_from_fact */
   MEMORY_IMPORT_REF_ENTITY = 0,      /**< a contact's entity */
   MEMORY_IMPORT_REFS_MAX = 5,
};

/** What a row owns and how it was prepared (rows[i]'s, by index). */
typedef struct {
   char *text;
   char *category;
   char *fold;
   char *fold_full; /**< a fact cut to fit: the fold of its text as given */
   char *stems;
   char *str2; /**< a second string of its own: a summary's sentiment, a contact's label */
   bool shortened;
   bool marked;      /**< the injection filter flagged it and it is stored as outside text */
   bool flagged;     /**< the injection filter flagged it (listed, whatever the switch) */
   int file_outside; /**< its outside tag as the file gave it */
   int64_t file_id;  /**< entities and facts: the file's id for it (0: none) */
   int64_t refs[MEMORY_IMPORT_REFS_MAX]; /**< the file ids it names */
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
   /** The file's own tags, confidence and origins are kept (as_in_file, for a
    *  JSON file; text carries none). */
   bool trust;
   /** Putting the saved copy back: every row goes in as the store held it,
    *  tidied by no import rule (no repeats within the file, no one-at-a-time
    *  rule, no unused entities, alias links as written); only the store's own
    *  unique keys (an entity's name, the user's own entity, an open relation,
    *  a preference's category) and forget records made since decide a row. */
   bool as_stored;
   /** The trust switch was asked for and not applied: more rows read like
    *  instructions than a report lists (they can't all be shown). */
   bool trust_withheld;
   int flagged; /**< rows the filter flagged that the import may add (decided before any write) */
   /** The file's "you" when the file isn't trusted: imported as any entity,
    *  and the report says so (NULL: none, or trusted). */
   const memory_db_import_row_t *untrusted_self;
   int entities; /**< a v1 file's graph, not imported */
   int relations;
   memory_db_import_row_t *rows;
   memory_import_row_extra_t *extra;
   int n;
   int cap;
   struct memory_import_forget *forgets; /**< sorted by fold */
   int64_t *forget_ids;                  /**< in the same order */
   int n_forgets;
   /** A Replace's database session while its transaction is open (NULL
    *  otherwise): every write runs in it. */
   memory_db_import_session_t *session;
   memory_replace_counts_t removes; /**< a Replace: what is (was) there */
   bool replaced;                   /**< a Replace committed */
   bool saved;                      /**< its copy of what was there is in place */
   /** A Replace's preview: when the copy it would replace was saved; after it,
    *  when its own was (0: none). */
   time_t copy_at;
   int applied; /**< rows decided before the import stopped (n when it didn't) */
   bool stopped;
   const char *error;
   const char *reason;  /**< the error's kind, for the log (no text from the file) */
   char error_buf[160]; /**< an error with a number in it (error points here) */
} memory_import_state_t;

/** What became of one kind's rows. */
typedef struct {
   int added, known, kept_current, forgotten, expired, shortened, marked_outside, invalid, failed;
   int detached, too_old, unused;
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
 * @brief A new row of @p kind, zeroed but for the defaults every row has
 *
 * The arrays move as they grow: a row keeps no pointer into them until the
 * file is read.
 *
 * @param imp       The import
 * @param kind      Its kind
 * @param index_out Receives its index
 * @return false when out of memory
 */
bool memory_import_add_row(memory_import_state_t *imp,
                           memory_import_row_kind_t kind,
                           int *index_out);

/**
 * @brief @p src bounded to @p size bytes (with the NUL) on a character
 *        boundary and made valid UTF-8 (heap)
 *
 * @param src       The text
 * @param size      The bound
 * @param shortened Set when it was cut
 * @return The copy, or NULL when out of memory
 */
char *memory_import_bounded_copy(const char *src, size_t size, bool *shortened);

/**
 * @brief The bound for a file's text field: @p size for an outside file; none
 *        for the user's own backup (trust applied), whose rows the store
 *        already held at whatever length its writers stored them
 *
 * @param imp  The import
 * @param size The bound for an outside file (with the NUL)
 * @return The bound to copy with
 */
size_t memory_import_file_bound(const memory_import_state_t *imp, size_t size);

/**
 * @brief The injection filter's verdict on @p text for row @p i: a hit is
 *        flagged, and (unless the file is trusted) stored as outside text
 *
 * @param imp  The import
 * @param i    The row
 * @param text Its text (or one of its strings)
 */
void memory_import_filter_row(memory_import_state_t *imp, int i, const char *text);

/**
 * @brief Fact @p text into row @p i, bounded to @p size (invalid when empty)
 *
 * @param imp  The import
 * @param i    The row
 * @param text The text
 * @param size The bound
 */
void memory_import_set_fact_text(memory_import_state_t *imp, int i, const char *text, size_t size);

/**
 * @brief Preference @p category = @p value into row @p i, bounded and
 *        filtered (invalid when either is empty)
 *
 * @param imp      The import
 * @param i        The row
 * @param category Its category (may be NULL)
 * @param value    Its value (may be NULL)
 */
void memory_import_set_preference(memory_import_state_t *imp,
                                  int i,
                                  const char *category,
                                  const char *value);

/**
 * @brief A file's fact (version 1's fields) as a new row
 *
 * @param imp       The import
 * @param item      The file's item
 * @param now       Epoch seconds
 * @param index_out Receives its index
 * @return false when out of memory
 */
bool memory_import_parse_fact(memory_import_state_t *imp,
                              json_object *item,
                              int64_t now,
                              int *index_out);

/**
 * @brief A file's preference (version 1's fields) as a new row
 *
 * @param imp       The import
 * @param item      The file's item
 * @param now       Epoch seconds
 * @param index_out Receives its index
 * @return false when out of memory
 */
bool memory_import_parse_preference(memory_import_state_t *imp,
                                    json_object *item,
                                    int64_t now,
                                    int *index_out);

/**
 * @brief The fields every row of a file may give: confidence (by the trust
 *        switch), created_at (a time before now), outside (a known kind)
 *
 * @param imp  The import
 * @param i    The row
 * @param item The file's item
 * @param now  Epoch seconds
 */
void memory_import_parse_common(memory_import_state_t *imp, int i, json_object *item, int64_t now);

/**
 * @brief Integer member @p key of @p obj
 *
 * @param obj The object
 * @param key The member
 * @return Its value, 0 when absent or not an integer
 */
int64_t memory_import_json_int64(json_object *obj, const char *key);

/**
 * @brief String member @p key of @p obj
 *
 * @param obj The object
 * @param key The member
 * @return Its value (owned by @p obj), NULL when absent or not a string
 */
const char *memory_import_json_str(json_object *obj, const char *key);

/**
 * @brief Array member @p key of @p root
 *
 * @param root The object
 * @param key  The member
 * @param bad  Set when it is present and not an array (or null)
 * @return The array, NULL when absent (or not one)
 */
json_object *memory_import_json_list(json_object *root, const char *key, bool *bad);

/**
 * @brief A version 2 file's rows (every kind), or an error
 *
 * Rows go in apply order: entities, facts, preferences, summaries,
 * relations, contacts.  References stay file ids until
 * memory_import_plan_refs().
 *
 * @param imp  The import
 * @param root The file (an object)
 * @param now  Epoch seconds
 */
void memory_import_parse_v2(memory_import_state_t *imp, json_object *root, int64_t now);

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

/* memory_import_plan.c */

/**
 * @brief A version 2 file's references: facts put keepers first, file ids
 *        turned into row pointers, the file's "you" and aliases settled
 *
 * A superseded_by naming no fact of the file, or a cycle, makes the row
 * invalid; an alias_of naming an alias goes to the one it names, deeper (or
 * a cycle) leaves no link; the first entity marked as the user is the
 * user, and its alias_of is ignored (kept when a saved copy is put back).  A
 * relation or contact naming an entity
 * the file hasn't is detached.
 *
 * @param imp The import
 * @return false when out of memory
 */
bool memory_import_plan_refs(memory_import_state_t *imp);

/**
 * @brief Each later row with an earlier one's key is decided by the first
 *        (row->first): a fact's text (a history fact's under the same
 *        keeper), a preference's category, an entity's canonical name, a
 *        summary's time and text, a contact's entity, field and value
 *
 * Putting the saved copy back (as_stored), only an entity's canonical name
 * and a preference's category: keys the store holds unique.
 *
 * @param imp The import
 * @return false when out of memory
 */
bool memory_import_mark_repeats(memory_import_state_t *imp);

/**
 * @brief The alias links rows [@p from, @p to) ask for: entities this import
 *        added whose alias_of resolved to another local row
 *
 * @param imp       The import
 * @param from      First row
 * @param to        Past the last
 * @param pairs     Receives (source, target) local ids (to - from long)
 * @param rows      Receives each pair's row index (to - from long)
 * @return How many
 */
int memory_import_alias_pairs(const memory_import_state_t *imp,
                              int from,
                              int to,
                              int64_t (*pairs)[2],
                              int *rows);

/**
 * @brief Each entity's alias class once the links are made (@p linked per
 *        pair; a preview's, all), its repeats' too
 *
 * @param imp    The import
 * @param from   First row
 * @param to     Past the last
 * @param rows   The pairs' row indexes
 * @param linked Whether each pair was linked
 * @param n      How many
 */
void memory_import_set_roots(memory_import_state_t *imp,
                             int from,
                             int to,
                             const int *rows,
                             const bool *linked,
                             int n);

/**
 * @brief Relations [@p from, @p to) made ready once entities and facts are
 *        decided: references to local ids, detached and forgotten ones
 *        decided, a filter-marked fact's tag carried, ordinals among equal keys
 *        (a one-at-a-time relation's class first not set when putting the
 *        saved copy back)
 *
 * @param imp  The import
 * @param from First row
 * @param to   Past the last
 * @return false when out of memory
 */
bool memory_import_plan_relations(memory_import_state_t *imp, int from, int to);

/**
 * @brief Contacts [@p from, @p to) once entities are decided: each later one
 *        with an earlier one's local entity, field and value (case aside) is
 *        decided by it (two entities of the file may be one here); none when
 *        putting the saved copy back
 *
 * @param imp  The import
 * @param from First row
 * @param to   Past the last
 * @return false when out of memory
 */
bool memory_import_plan_contacts(memory_import_state_t *imp, int from, int to);

/**
 * @brief A preview: entities it would add that nothing it adds names, which
 *        a commit removes again (unused)
 *
 * @param imp  The import
 * @param kept Per row, an entity a commit keeps whatever names it: one a
 *             Replace gives a photo (NULL: none)
 * @return false when out of memory
 */
bool memory_import_predict_unused(memory_import_state_t *imp, const bool *kept);

/* memory_import_report.c */

/**
 * @brief The report of the import's rows
 *
 * @param imp    The import
 * @param counts Receives each kind's counts (MEMORY_IMPORT_ROW_KINDS long)
 * @return The report (caller puts it), or NULL when out of memory
 */
json_object *memory_import_build_report(memory_import_state_t *imp, memory_import_counts_t *counts);

/**
 * @brief One log line per run, counts only (never the file's text)
 *
 * @param imp    The import
 * @param counts Each kind's counts
 */
void memory_import_log_run(const memory_import_state_t *imp, const memory_import_counts_t *counts);

#ifdef __cplusplus
}
#endif

#endif /* MEMORY_IMPORT_INTERNAL_H */
