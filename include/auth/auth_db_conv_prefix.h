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
 * A conversation's frozen request prefix: the system prompt and tool set as
 * first sent, stored once per distinct value in prompt_blobs (keyed by their
 * SHA-256), so every later request and every reload replays them byte for byte.
 * The reasoning floor marks where a declared boundary left earlier reasoning
 * behind: reasoning on rows at or below it is never replayed.
 */

#ifndef AUTH_DB_CONV_PREFIX_H
#define AUTH_DB_CONV_PREFIX_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "auth/auth_db.h"
#include "auth/auth_db_messages.h"
#include "core/hash_util.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Largest stored prefix or tool set, in bytes. */
#define CONV_PROMPT_BLOB_MAX 1048576

/** A conversation's frozen prefix, as stored. */
typedef struct {
   char *prefix;   /**< System prompt bytes (heap), NULL when none is bound */
   char *tools;    /**< Advertised tool set (heap), NULL when none is bound */
   char *in_force; /**< Which sections and directions are in force (heap JSON), or NULL */
   char prefix_hash[DAWN_SHA256_HEX_LEN];
   char tools_hash[DAWN_SHA256_HEX_LEN];
   char in_force_hash[DAWN_SHA256_HEX_LEN];
   int64_t reasoning_floor_msg_id;
} conv_prefix_t;

/** Free the strings a conv_prefix_t holds and zero it. NULL-safe. */
void conv_prefix_free(conv_prefix_t *p);

/**
 * Read a conversation's frozen prefix, tool set and reasoning floor. A stored
 * value that is missing or whose bytes no longer hash to its key is refused
 * (logged), never replayed: the caller declares a boundary and its next turn
 * replaces it (conv_db_save_turn).
 *
 * @param out Filled on success; free with conv_prefix_free(). Fields are NULL /
 *            empty when nothing is bound yet.
 * @return AUTH_DB_SUCCESS, AUTH_DB_NOT_FOUND (no such conversation for the
 *         user), AUTH_DB_INVALID (the stored prefix or tool set is unusable), or
 *         AUTH_DB_FAILURE
 */
int conv_db_prefix_get(int64_t conv_id, int user_id, conv_prefix_t *out);

/**
 * Read one stored prompt blob (a frozen prompt, tool set or in-force record)
 * by its hash, checked against it.
 *
 * @param out Receives the bytes (heap; free()), NULL on failure
 * @return AUTH_DB_SUCCESS, AUTH_DB_INVALID (missing, mismatched, or no hash)
 *         or AUTH_DB_FAILURE
 */
int conv_db_prompt_blob_get(const char *hash, char **out);

/** A summary node a turn's compaction made, saved as a node of its own: its
 *  leaf, or a node it condensed others into. */
typedef struct {
   const char *summary; /**< its text as sent (labelled, neutralized) */
   int64_t first_id;    /**< the first row it covers (its label's start; 0: @p last_id) */
   int64_t last_id;     /**< its last: a leaf's is the conversation's new watermark */
   int level;           /**< llm_compaction_level_t */
   /** 0 a leaf; else a condensed node's height: it replaces the stack's
    *  nodes inside its range, and moves no watermark */
   int depth;
} conv_compaction_save_t;

/** What a turn's prompt added to its conversation, saved together. */
typedef struct {
   const conv_message_row_t *rows; /**< Request-context rows (each with a kind), in order */
   size_t n_rows;
   const char *prefix;   /**< The prefix the turn ran under, or NULL to leave it */
   const char *tools;    /**< Its tool set (with @p prefix), or NULL for none */
   const char *in_force; /**< What is in force now (JSON), or NULL to leave it */
   int64_t floor_msg_id; /**< Raise the reasoning floor to this row, or 0 */
   /** A boundary with no question to place it at: the floor rises to the
    *  first of these rows (every row the conversation has, with none) */
   bool floor_at_rows;
   int64_t question_id; /**< The question the rows were sent with, or 0 */
   int64_t built_at;    /**< When the turn's prompt was built (unix time), or 0 */
   int64_t built_seq;   /**< Where withdrawals stood then (conv_db_withdraw_seq) */
   /** The nodes the turn's record's compactions made (NULL: none), in the
    *  order they are saved: each leaf, oldest range first, followed by the
    *  nodes condensed with it in the order they were made (left out with it
    *  when a watermark is already past it) */
   const conv_compaction_save_t *compactions;
   size_t n_compactions;
   /** A failed turn's question: the tool changes saved with it that no
    *  assistant row follows (no model answered them) go, or 0 */
   int64_t retract_changes_of;
} conv_turn_save_t;

/**
 * Save a turn's request context in one transaction: its rows, the prefix and
 * tool set it ran under (stored when they differ from those bound), what is in
 * force after it, a declared boundary's reasoning floor, and the compactions
 * it applied (each a leaf summary node added to the active stack, and the
 * watermark reloads start after; a condensed node in place of the nodes it
 * replaced, their superseded_by set to it).  All of it, or none.  What the user forgot after the
 * turn was built (@p save->built_at,
 * @p save->built_seq) is withdrawn from the rows as they are saved
 * (auth_db_withdraw.h), and a floor a withdrawal left pending settles at
 * @p save->question_id when the turn was built after it.
 *
 * Only request context is accepted (every row has a kind): it moves no
 * conversation in the list and counts as no message.
 *
 * @param ids_out Receives each row's id, n_rows entries (may be NULL)
 * @return AUTH_DB_SUCCESS, AUTH_DB_NOT_FOUND, AUTH_DB_FORBIDDEN,
 *         AUTH_DB_INVALID or AUTH_DB_FAILURE
 */
int conv_db_save_turn(int64_t conv_id, int user_id, const conv_turn_save_t *save, int64_t *ids_out);

/**
 * Take back a background turn's envelope that got no reply (the turn produced
 * nothing, and is tried again with a new one): the envelope row and the
 * context sent in front of it go, so the conversation doesn't keep an
 * unanswered copy per attempt; the instruction or direction changes its turn
 * announced stay, naming no question (as session_rollback_turn keeps them);
 * a tool change among them now follows no user turn and folds, so the
 * conversation's reasoning floor goes past it (a declared boundary).
 * Only when nothing else was saved to the conversation after it (such
 * announcements aside); otherwise it stays (AUTH_DB_DUPLICATE: the attempt
 * did work, or another writer's rows follow it).
 *
 * @return AUTH_DB_SUCCESS, AUTH_DB_DUPLICATE, AUTH_DB_NOT_FOUND (not the
 *         user's, or not an envelope) or AUTH_DB_FAILURE
 */
int conv_db_retract_envelope(int64_t conv_id, int user_id, int64_t envelope_id);

/** One summary node made again as a leaf of its rows (conv_db_resummarize). */
typedef struct {
   int64_t node_id;
   /** Neutralized when it was made (llm_compaction), labelled
    *  (summary_node_labelled), stored as given */
   const char *text;
   int level;
   int64_t msg_id_start; /**< the first row it covers (its range ends where it did) */
} conv_summary_rewrite_t;

/**
 * Replace a compacted conversation's summaries in one transaction: each node
 * becomes a leaf of its rows, with its text, level and first row, and is in
 * the stack (superseded_by cleared); a node one of them was condensed into
 * goes (it summarized the texts replaced); then @p condensed (@p n_condensed,
 * depth > 0, in order) are added over the new leaves, as a compaction adds
 * them.  Other nodes stay as they are, and so does the watermark.  All of it,
 * or none: the conversation must be @p user_id's with its watermark still at
 * @p watermark (no compaction since the nodes were read), and each node must
 * be one of its own.
 *
 * @return AUTH_DB_SUCCESS, AUTH_DB_NOT_FOUND (not the user's, compacted since,
 *         or a node not its own), AUTH_DB_INVALID or AUTH_DB_FAILURE
 */
int conv_db_resummarize(int64_t conv_id,
                        int user_id,
                        int64_t watermark,
                        const conv_summary_rewrite_t *nodes,
                        int n,
                        const conv_compaction_save_t *condensed,
                        int n_condensed);

/**
 * Delete stored prefixes and tool sets no conversation refers to any more.
 * Called from maintenance; takes the lock itself.
 *
 * @param deleted_out Rows deleted (may be NULL)
 * @return AUTH_DB_SUCCESS or AUTH_DB_FAILURE
 */
int conv_db_prompt_blobs_gc(int *deleted_out);

#ifdef __cplusplus
}
#endif

#endif /* AUTH_DB_CONV_PREFIX_H */
