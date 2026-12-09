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
 * Moving memories in and out: the import's writer (a chunk of imported facts
 * and preferences matched against what the user's store holds and, on commit,
 * inserted, in one hold of the database lock, so no row is planned against a
 * store another thread changed since), and the export's fact reader (whole
 * texts, which memory_fact_t would cut).
 */

#ifndef MEMORY_DB_IMPORT_H
#define MEMORY_DB_IMPORT_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "memory/memory_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Bytes of a character the old export's 511-byte cut split, which the
 *  import's UTF-8 repair turned into '?' (a UTF-8 character is at most 4). */
#define MEMORY_IMPORT_CUT_REPAIRED_MAX 3

/**
 * @brief The bytes of @p text (a row at the old export's cut) that the fact it
 *        was cut from starts with: the text without the '?' the repair left
 *        for a split character
 *
 * @param text The row's text
 * @return Its length less up to MEMORY_IMPORT_CUT_REPAIRED_MAX trailing '?'
 */
static inline size_t memory_import_cut_prefix_len(const char *text) {
   size_t len = strlen(text);
   for (int k = 0; k < MEMORY_IMPORT_CUT_REPAIRED_MAX && len > 0 && text[len - 1] == '?'; k++) {
      len--;
   }
   return len;
}

typedef enum {
   MEMORY_IMPORT_ROW_FACT,
   MEMORY_IMPORT_ROW_PREFERENCE,
} memory_import_row_kind_t;

/** What became of one imported row. */
typedef enum {
   MEMORY_IMPORT_PENDING = 0,  /**< not decided yet */
   MEMORY_IMPORT_ADDED,        /**< inserted (or, in a preview, would be) */
   MEMORY_IMPORT_KNOWN,        /**< already here; nothing changed */
   MEMORY_IMPORT_KEPT_CURRENT, /**< here with another value: that one is kept */
   MEMORY_IMPORT_FORGOTTEN,    /**< the user asked to forget it after the file was made */
   MEMORY_IMPORT_EXPIRED,      /**< its expiry has passed */
   MEMORY_IMPORT_INVALID,      /**< not a usable row */
   MEMORY_IMPORT_FAILED,       /**< the database refused this row */
} memory_import_outcome_t;

typedef struct memory_db_import_row memory_db_import_row_t;

/** One imported fact or preference.  Strings belong to the caller. */
struct memory_db_import_row {
   memory_import_row_kind_t kind;
   const char *text;      /**< the fact's text, or the preference's value */
   const char *category;  /**< preference */
   const char *fold;      /**< fact: memory_text_fold(text) */
   uint32_t hash;         /**< fact: memory_normalize_and_hash(text) */
   const char *fold_full; /**< fact cut to fit: the fold of the text as given (else NULL) */
   /** A file's fact exactly at the length the old export cut facts to: also
    *  known by a longer fact of the user's that starts with it. */
   bool old_cut;
   uint32_t hash_full; /**< and its hash */
   const char *stems;  /**< fact, commit: memory_stem_string(text) */
   float confidence;
   const char *source;
   int64_t created_at;
   int64_t expires_at; /**< fact; 0: durable */
   int outside;        /**< outside_kind_t stored with it */
   /** Pasted text: a near-duplicate is known too (listed, nothing changed),
    *  and on commit a fact it matches exactly is marked unsourced (the user is
    *  saying it now). */
   bool near_check;
   /** The forget records naming it (made after the file); none: NULL. */
   const int64_t *forget_ids;
   int n_forget_ids;
   /** An earlier row of the file with the same text (a fact) or category (a
    *  preference), decided first; NULL for the first. */
   const memory_db_import_row_t *first;
   /** Pasted text: @ref first is a line this one is a near-duplicate of (the
    *  same words, or contained in it and as close as the near check asks), so
    *  a preview and a commit decide it alike. */
   bool first_near;

   /* Out */
   memory_import_outcome_t outcome;
   bool repeat;   /**< decided by @ref first (a repeat within the file) */
   bool near;     /**< known as a near-duplicate of @ref current */
   char *current; /**< heap: the value kept here (kept current), or what a near-duplicate
                       matched; the caller frees */
};

/**
 * @brief Decide (and, on @p commit, write) @p rows for @p user_id
 *
 * Rows already decided are left as they are.  A fact is known when a current
 * fact of the user or a note gloss has its folded text (a gloss is never
 * changed), or, for a row at the old export's cut, when one starts with it;
 * kept current when
 * only a superseded one has (@ref current is the value that replaced it),
 * else, unless it names a forget record and @p restore_forgotten is false, it
 * is added.  A preference is known with the same value under its category,
 * kept current with another (@ref current).  A pasted line (near_check) is
 * also known when it is close to a current fact (@ref near, @ref current what
 * it matched); on commit an exact match, never a near one, is marked as the
 * user's own word (unsourced).  On commit the whole chunk is one transaction:
 * a row the database refuses is failed without stopping the rest; with
 * @p restore_forgotten a forgotten row's forget records go with its insert.
 * Facts are inserted unsourced, origin import, as memory_db_fact_create does.
 * Takes the database lock: call with none held.
 *
 * @param user_id           Owner
 * @param commit            Write (false: decide only, as a preview)
 * @param restore_forgotten Insert rows naming a forget record, and delete those records
 * @param rows              The chunk; each row's outcome (and current) is set
 * @param n                 Its length
 * @return MEMORY_DB_SUCCESS, or MEMORY_DB_FAILURE when the chunk couldn't be
 *         read or committed (nothing written; every row this call decided is
 *         PENDING again)
 */
int memory_db_import_rows(int user_id,
                          bool commit,
                          bool restore_forgotten,
                          memory_db_import_row_t *rows,
                          int n);

/** A fact as a memory export writes it (memory_db_fact_export_list). */
typedef struct {
   char *text; /**< the whole stored text (heap) */
   float confidence;
   char source[MEMORY_SOURCE_MAX];
   int64_t created_at;
   int64_t expires_at; /**< 0: durable */
   int origin;         /**< memory_origin_t */
   int outside;        /**< outside_kind_t */
} memory_export_fact_t;

/**
 * @brief The facts a memory export holds for @p user_id: the ones the store
 *        treats as current (its expiry setting decides, as for the list and
 *        retrieval), without note glosses (their notes make them), each with
 *        its whole text
 *
 * @param user_id   Owner
 * @param out       Receives the list (heap; free with memory_db_fact_export_free)
 * @param count_out Receives its length
 * @return MEMORY_DB_SUCCESS, or MEMORY_DB_FAILURE (*out NULL)
 */
int memory_db_fact_export_list(int user_id, memory_export_fact_t **out, int *count_out);

/**
 * @brief Free a list memory_db_fact_export_list() returned
 *
 * @param facts The list (may be NULL)
 * @param count Its length
 */
void memory_db_fact_export_free(memory_export_fact_t *facts, int count);

/** A forget record as the import reads it: its whole text. */
typedef struct {
   int64_t id;
   char *text; /**< heap */
} memory_forgotten_text_t;

/**
 * @brief @p user_id's forget records made at or after @p since, each with the
 *        whole text forgotten (memory_forgotten_load keeps 511 bytes; an
 *        import compares whole facts)
 *
 * @param user_id   Owner
 * @param since     Epoch seconds (1: every record)
 * @param out       Receives the list (heap; free with memory_db_forgotten_texts_free)
 * @param count_out Receives its length
 * @return MEMORY_DB_SUCCESS, or MEMORY_DB_FAILURE (*out NULL)
 */
int memory_db_forgotten_texts(int user_id,
                              int64_t since,
                              memory_forgotten_text_t **out,
                              int *count_out);

/**
 * @brief Free a list memory_db_forgotten_texts() returned
 *
 * @param items The list (may be NULL)
 * @param count Its length
 */
void memory_db_forgotten_texts_free(memory_forgotten_text_t *items, int count);

#ifdef __cplusplus
}
#endif

#endif /* MEMORY_DB_IMPORT_H */
