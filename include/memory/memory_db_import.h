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
 * Moving memories in and out: the import's writer (a chunk of imported rows of
 * any kind matched against what the user's store holds and, on commit,
 * inserted, in one hold of the database lock, so no row is planned against a
 * store another thread changed since; the links between rows it added), and
 * the export's fact reader (whole texts, which memory_fact_t would cut).
 */

#ifndef MEMORY_DB_IMPORT_H
#define MEMORY_DB_IMPORT_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "memory/memory_db.h"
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
   MEMORY_IMPORT_ROW_ENTITY,
   MEMORY_IMPORT_ROW_SUMMARY,
   MEMORY_IMPORT_ROW_RELATION,
   MEMORY_IMPORT_ROW_CONTACT,
   MEMORY_IMPORT_ROW_KINDS, /**< how many kinds there are */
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
   MEMORY_IMPORT_DETACHED, /**< a row it depends on (its subject, keeper, entity) didn't come in */
   MEMORY_IMPORT_TOO_OLD,  /**< a summary older than the store keeps */
   MEMORY_IMPORT_UNUSED,   /**< an entity this import added that nothing names (removed) */
} memory_import_outcome_t;

typedef struct memory_db_import_row memory_db_import_row_t;

/** A fact's own fields.  Strings belong to the caller. */
typedef struct {
   const char *text;      /**< the fact's text */
   const char *fold;      /**< memory_text_fold(text) */
   uint32_t hash;         /**< memory_normalize_and_hash(text) */
   const char *fold_full; /**< cut to fit: the fold of the text as given (else NULL) */
   /** A file's fact exactly at the length the old export cut facts to: also
    *  known by a longer fact of the user's that starts with it. */
   bool old_cut;
   uint32_t hash_full; /**< and its hash */
   const char *stems;  /**< commit: memory_stem_string(text) */
   int64_t expires_at; /**< 0: durable */
   /** Pasted text: a near-duplicate is known too (listed, nothing changed),
    *  and on commit a fact it matches exactly is marked unsourced (the user is
    *  saying it now). */
   bool near_check;
   /** Pasted text: the row's @ref first is a line this one is a
    *  near-duplicate of (the same words, or contained in it and as close as
    *  the near check asks), so a preview and a commit decide it alike. */
   bool first_near;
   /** The forget records naming it (made after the file); none: NULL. */
   const int64_t *forget_ids;
   int n_forget_ids;
   int origin;                            /**< memory_origin_t it is stored with */
   const memory_db_import_row_t *subject; /**< the entity row it is about (NULL: none) */
   /** History: the fact row that replaced it (decided before it); NULL for a
    *  current fact. */
   const memory_db_import_row_t *keeper;
   int superseded_kind;                       /**< MEMORY_SUPERSEDED_* (history) */
   int64_t superseded_at;                     /**< epoch s (history) */
   const memory_db_import_row_t *merged_from; /**< the fact row it was merged from (NULL: none) */
   /** History: the file's current fact with its text (NULL: none); a commit
    *  has stored it before this row, so it is this row's match. */
   const memory_db_import_row_t *twin;

   /* Out */
   bool near;  /**< known as a near-duplicate of the row's current value */
   bool gloss; /**< known as a note gloss (a history row under it is detached) */
} memory_db_import_fact_t;

/** A preference's own fields.  Strings belong to the caller. */
typedef struct {
   const char *category;    /**< its key: one value per category */
   const char *value;       /**< the value the file gives it */
   int64_t updated_at;      /**< epoch s (0: its created_at) */
   int reinforcement_count; /**< 0: 1 */
} memory_db_import_pref_t;

/** An entity's own fields.  Strings belong to the caller. */
typedef struct {
   const char *name;
   const char *canonical; /**< memory_make_canonical_name(name): its key */
   const char *type;      /**< person, pet, place, org or thing */
   int64_t first_seen;
   int64_t last_seen;
   int mention_count;
   bool is_self; /**< the file's own "you" (the first one marked) */
   /** The entity row it is an alias of, flattened to one level; putting a
    *  saved copy back, the one it names (NULL: none, or a cycle). */
   const memory_db_import_row_t *alias_of;
   /** Putting a saved copy back: the image the entity had (NULL: none); given
    *  back when the user still has that image. */
   const char *photo;

   /* Out */
   int64_t root_id;    /**< its alias class's canonical row (local id) */
   bool self_mapped;   /**< the file's "you" mapped to this store's of another name (current) */
   bool self_promoted; /**< the store had none: the row of this name became it */
} memory_db_import_entity_t;

/** A summary's own fields.  Strings belong to the caller. */
typedef struct {
   const char *text;      /**< as stored (bounded); its key, with created_at */
   const char *text_full; /**< as the file gives it (text unless it was cut): also its key */
   const char *topics;
   const char *sentiment;
   int message_count;
   int duration_seconds;
   bool consolidated;
} memory_db_import_summary_t;

/** A relation's own fields, its references resolved to local ids by the
 *  caller before its chunk (0: none; a preview's rows to be added are
 *  -(row index + 1), which match nothing here).  Strings belong to the
 *  caller. */
typedef struct {
   const char *relation;
   const char *value; /**< a literal object (NULL: an entity) */
   int64_t subject_id;
   int64_t object_id;
   int64_t root_id; /**< the subject's alias class (its canonical row) */
   int64_t fact_id;
   int64_t closed_by_id;
   int64_t merged_from_fact_id;
   int64_t valid_from;
   int64_t valid_to; /**< 0: open */
   int mention_count;
   /** Rows of the file before this one with the same key (an open row's
    *  subject, relation and object; a closed one's also its validity). */
   int ordinal;
   /** An open row: the first row of the file with its key (NULL: this one). */
   const memory_db_import_row_t *key_first;
   bool one_at_a_time;       /**< memory_db_relation_is_one_at_a_time(relation) */
   const char *value_text;   /**< the object as the report shows it (name or literal) */
   const char *subject_name; /**< the subject as the report shows it */
   bool names_existing;      /**< its subject or object was in the store before the import */
   bool forgotten_fact;      /**< its fact, or one up its fact's chain, is one the user forgot */
   /** One at a time: the first open row of the file with the same relation in
    *  the same alias class (NULL: none, or this one). */
   const memory_db_import_row_t *class_first;
} memory_db_import_relation_t;

/** A contact's own fields.  Strings belong to the caller. */
typedef struct {
   const memory_db_import_row_t *entity; /**< the entity row it belongs to */
   const char *field_type;               /**< email, phone or address */
   const char *value;
   const char *label;
} memory_db_import_contact_t;

/** One imported row: the shared fields (ones a kind does not use stay zero),
 *  then its kind's own. */
struct memory_db_import_row {
   memory_import_row_kind_t kind;
   float confidence;
   const char *source;
   int64_t created_at;
   int outside; /**< outside_kind_t stored with it */
   /** An earlier row of the file with the same key (a fact's text, a
    *  preference's category), decided first; NULL for the first. */
   const memory_db_import_row_t *first;

   /* Out */
   memory_import_outcome_t outcome;
   bool repeat;   /**< decided by @ref first (a repeat within the file) */
   char *current; /**< heap: the value kept here (kept current), or what a near-duplicate
                       matched; the caller frees */
   /** The local row it matched or was inserted as: a row of this user, never
    *  an id from the file.  A preview's row to be added: -(its index + 1). */
   int64_t local_id;

   union {
      memory_db_import_fact_t fact;
      memory_db_import_pref_t pref;
      memory_db_import_entity_t entity;
      memory_db_import_summary_t summary;
      memory_db_import_relation_t relation;
      memory_db_import_contact_t contact;
   };
};

/**
 * @brief The current fact at the head of history row @p row's chain (the row
 *        itself when it is current): the row deciding it, when it is a repeat
 *
 * Keepers are acyclic once planned; the walk stops at MEMORY_CHAIN_DEPTH_MAX.
 *
 * @param row A fact row
 * @return The chain's head
 */
static inline const memory_db_import_row_t *memory_import_fact_root(
    const memory_db_import_row_t *row) {
   for (int d = 0; row->fact.keeper && d <= MEMORY_CHAIN_DEPTH_MAX; d++) {
      row = row->fact.keeper;
   }
   return row->first ? row->first : row;
}

/** A Replace's hold of the database (memory_db_replace_begin): the lock and
 *  one transaction, owned from begin to end. */
typedef struct memory_db_import_session memory_db_import_session_t;

/** How memory_db_import_rows() treats a chunk. */
typedef struct {
   bool commit;            /**< write (false: decide only, as a preview) */
   bool restore_forgotten; /**< insert rows naming a forget record, and delete those records */
   /** Match nothing in the store (a Replace: it is emptied first, so only the
    *  file's own repeats, forget records, expiry and retention decide), so a
    *  preview decides as its commit does. */
   bool assume_empty;
   /** Run inside this session (its lock and transaction; none of the call's
    *  own); NULL: the call takes the lock and, on commit, a transaction.  The
    *  database mutex isn't recursive: inside a session only the _locked
    *  helpers run, never a function that takes the lock itself. */
   memory_db_import_session_t *session;
   /** Rows to be added in a preview get local id -(index + 1): the index of
    *  the chunk's first row in the caller's whole list. */
   int first_index;
} memory_db_import_opts_t;

/**
 * @brief Decide (and, on commit, write) @p rows for @p user_id
 *
 * Rows already decided are left as they are.  A fact is known when a current
 * fact of the user or a note gloss has its folded text (a gloss is never
 * changed), or, for a row at the old export's cut, when one starts with it;
 * kept current when
 * only a superseded one has (@ref current is the value that replaced it),
 * else, unless it names a forget record and restore_forgotten is false, it
 * is added.  A history fact (one with a keeper) comes in only under its
 * keeper: detached when the keeper didn't come in or is a note gloss, known
 * when the same text is current here or already under the keeper.  A
 * preference is known with the same value under its category,
 * kept current with another (@ref current).  A pasted line (near_check) is
 * also known when it is close to a current fact (near, @ref current what
 * it matched); on commit an exact match, never a near one, is marked as the
 * user's own word (unsourced).  Entities, summaries, relations and contacts:
 * memory_db_import_graph.c.  On commit the whole chunk is one transaction:
 * a row the database refuses is failed without stopping the rest; with
 * restore_forgotten a forgotten row's forget records go with its insert.
 * Every id a row is written with is a local_id this import set (a row of
 * this user), never an id from the file.  Takes the database lock: call with
 * none held (with a session: the session's, held).
 *
 * @param user_id Owner
 * @param opts    Commit or preview, and whether forgotten rows come back
 * @param rows    The chunk; each row's outcome (and current, local_id) is set
 * @param n       Its length
 * @return MEMORY_DB_SUCCESS, or MEMORY_DB_FAILURE when the chunk couldn't be
 *         read or committed (nothing written; every row this call decided is
 *         PENDING again)
 */
int memory_db_import_rows(int user_id,
                          const memory_db_import_opts_t *opts,
                          memory_db_import_row_t *rows,
                          int n);

/**
 * @brief Link entities this import added as aliases, in one transaction
 *
 * Each pair is (source, target), both local ids of @p user_id's rows that this
 * import matched or added; the link's audit row gives reason "import", so the
 * memory panel can split it (memory_db_internal_alias_link_locked).  A link
 * refused is left out and the rest go on.
 *
 * @param user_id   Owner
 * @param session   A Replace's session to run in, or NULL (its own lock and
 *                  transaction)
 * @param pairs     (source, target) local ids
 * @param n         How many
 * @param as_stored Link each pair as given (putting a saved copy back:
 *                  memory_db_internal_alias_link_as_stored_locked)
 * @param linked    Receives, per pair, whether it was linked (non-NULL, n long)
 * @return MEMORY_DB_SUCCESS, or MEMORY_DB_FAILURE (nothing linked)
 */
int memory_db_import_alias_links(int user_id,
                                 memory_db_import_session_t *session,
                                 const int64_t (*pairs)[2],
                                 int n,
                                 bool as_stored,
                                 bool *linked);

/**
 * @brief Point facts this import added at the facts they were merged from
 *
 * Each pair is (fact, merged from), both local ids of @p user_id's rows this
 * import matched or added; a fact that already names one is left as it is.
 * One transaction (or the session's).
 *
 * @param user_id Owner
 * @param session A Replace's session to run in, or NULL
 * @param pairs   (fact, merged from) local ids
 * @param n       How many
 * @return MEMORY_DB_SUCCESS or MEMORY_DB_FAILURE (nothing written)
 */
int memory_db_import_fact_links(int user_id,
                                memory_db_import_session_t *session,
                                const int64_t (*pairs)[2],
                                int n);

/**
 * @brief Remove the entities of @p ids (this import added them) that nothing
 *        names, as memory_db_entity_delete_orphans does, and say which are
 *        still there
 *
 * @param user_id Owner
 * @param session A Replace's session to run in, or NULL
 * @param ids     Entity ids
 * @param n       How many
 * @param exists  Receives, per id, whether it is still there (non-NULL, n long)
 * @return MEMORY_DB_SUCCESS or MEMORY_DB_FAILURE (*exists all true)
 */
int memory_db_import_remove_unused(int user_id,
                                   memory_db_import_session_t *session,
                                   const int64_t *ids,
                                   int n,
                                   bool *exists);

/** What a Replace removes: the user's rows of each kind. */
typedef struct {
   int facts; /**< current ones (history and note glosses aside) */
   int preferences;
   int entities;
   int relations;
   int summaries;
   int contacts;
} memory_replace_counts_t;

/**
 * @brief The rows a Replace of @p user_id's memory would remove now (a
 *        preview's count)
 *
 * @return MEMORY_DB_SUCCESS or MEMORY_DB_FAILURE
 */
int memory_db_replace_counts(int user_id, memory_replace_counts_t *out);

struct memory_export_snapshot;

/**
 * @brief Start a Replace: take the lock, begin a transaction, read what is
 *        there and delete it
 *
 * In this one hold: @p removes counted, @p before snapshotted (the copy to
 * save), the entities' photos kept by canonical name, then every memory row of
 * the user deleted (memory_db_delete_user_memories_ex, keeping the forget
 * records and the conversations' extraction marks).  Nothing stored between
 * the read and the delete can be missed: they are one hold.  On success the
 * session owns the lock and the transaction until memory_db_replace_end; the
 * import runs inside it (memory_db_import_opts_t.session).  Call with no lock
 * held; while the session lasts, every other user of the database waits.
 *
 * @param user_id Owner
 * @param before  Receives the snapshot of what was there (NULL: none taken;
 *                free with memory_db_export_snapshot_free)
 * @param removes Receives the rows removed (may be NULL)
 * @param out     Receives the session
 * @return MEMORY_DB_SUCCESS, or MEMORY_DB_FAILURE (nothing changed, no lock
 *         held, *before empty)
 */
int memory_db_replace_begin(int user_id,
                            struct memory_export_snapshot *before,
                            memory_replace_counts_t *removes,
                            memory_db_import_session_t **out);

/**
 * @brief A Replace's preview: which added entities its commit would give a
 *        photo (and so never remove as unused): the store has a pictured
 *        entity of that canonical name, or @p photo names an image of the
 *        user's that is still there
 *
 * @param user_id   Owner
 * @param canonical Each entity's canonical name
 * @param photo     Each one's photo id from a saved copy put back (or NULL)
 * @param n         How many
 * @param out       Receives, per entity, whether it gets a photo
 * @return MEMORY_DB_SUCCESS or MEMORY_DB_FAILURE
 */
int memory_db_replace_pictured(int user_id,
                               const char *const *canonical,
                               const char *const *photo,
                               int n,
                               bool *out);

/**
 * @brief Mark, in @p s's transaction, the copy this Replace saves: the user's
 *        copy mark is @p token once (and only if) the Replace commits, so a
 *        start after a stop knows which saved copy is a committed Replace's
 *        (memory_export_saved_recover)
 *
 * @return MEMORY_DB_SUCCESS or MEMORY_DB_FAILURE
 */
int memory_db_replace_mark_copy(memory_db_import_session_t *s, const char *token);

/**
 * @brief The user's committed copy mark into @p token ("" when none)
 *
 * @return MEMORY_DB_SUCCESS or MEMORY_DB_FAILURE (token "")
 */
int memory_db_replace_copy_mark(int user_id, char *token, size_t size);

/**
 * @brief Remove @p user_id's copy mark (0: every user's)
 *
 * @return MEMORY_DB_SUCCESS or MEMORY_DB_FAILURE
 */
int memory_db_replace_clear_marks(int user_id);

/**
 * @brief Whether SQLite ended @p s's transaction (and undid it): every write
 *        after that would commit on its own, so the Replace must stop
 *
 * @param s The session (NULL: none, never lost)
 * @return true when the transaction is gone
 */
bool memory_db_import_session_lost(const memory_db_import_session_t *s);

/**
 * @brief Give each entity the import made the photo the store's entity of the
 *        same canonical name had (inside the session)
 *
 * @param s       The session
 * @param carried Receives how many were carried
 * @return MEMORY_DB_SUCCESS or MEMORY_DB_FAILURE
 */
int memory_db_replace_photos(memory_db_import_session_t *s, int *carried);

/**
 * @brief End a Replace: commit (or, @p commit false, roll back to the store as
 *        it was), release the lock, free the session
 *
 * @param s       The session (freed)
 * @param commit  Keep what the session did
 * @param held_ms Receives how long the lock was held, begin to end (may be NULL)
 * @return MEMORY_DB_SUCCESS when it committed; MEMORY_DB_FAILURE when it was
 *         rolled back (asked, or the commit failed: the store is as it was)
 */
int memory_db_replace_end(memory_db_import_session_t *s, bool commit, int64_t *held_ms);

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
