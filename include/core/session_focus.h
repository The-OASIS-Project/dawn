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
 * A turn's retrieved items at its seam: which the history the turn runs on
 * already shows (core/focus/focus_incremental.h), the items part of the
 * turn's context, the per-turn citation map, and what the client's context
 * panel is told.  Part of the session unit with session_prefix.c, which calls
 * it while it builds a turn's context.
 */

#ifndef SESSION_FOCUS_H
#define SESSION_FOCUS_H

#include <stdbool.h>
#include <stdint.h>

#include "core/focus/focus_incremental.h"
#include "core/prompt_parts.h"

#ifdef __cplusplus
extern "C" {
#endif

struct session;
struct json_object;

/** What one turn's seam decided about its items, for the commit once its
 *  context is attached and for the client once the history lock is released. */
typedef struct {
   prompt_focus_item_t *items; /**< the turn's items as this seam sends them: the
                                    prompt's, less any withdrawn since retrieval, and
                                    unnumbered when the handles aren't this history's
                                    (texts borrowed from the prompt) */
   int *from;                  /**< per item: its index in the prompt's focus_items */
   int n;
   focus_selection_t sel; /**< each item's place, in @p items order */
   int *visible;          /**< handles the history shows (sorted), for citing */
   int n_visible;
   bool numbered; /**< the handles are this history's conversation's */
   bool unnamed;  /**< a handle the history shows isn't in the session's table (a turn
                       another session added, caught up): named from the stored handles */
   size_t
       rendered_bytes; /**< the items' rendered text this seam sent (0: none, or none attached) */
   int64_t conv_id;    /**< the conversation the history holds (0: none yet) */
   /** A WebUI session's: the item ids the history shows once the context is
    *  in (session_focus_context_items' set), a JSON array; NULL otherwise */
   struct json_object *context_items;
} session_focus_turn_t;

/** At most this many item ids in a set of what a history shows. */
#define SESSION_FOCUS_CONTEXT_ITEMS_MAX 512

/** Bytes per token in the estimate the prompt builder sizes a turn's
 *  additions by (and the context panel shows the items' cost by). */
#define SESSION_FOCUS_BYTES_PER_TOKEN 4

/**
 * @brief The items part of the turn's context in @p hist (caller holds the
 *        session's history_mutex, after the turn's compaction and withdrawals
 *        are applied, before its context goes in)
 *
 * Reads what @p hist's earlier turn contexts show (passing over @p question's
 * own, and an envelope's earlier context, which this apply replaces), decides
 * which of @p cp's items to send, and renders them masked with @p tag.  An
 * item this seam's withdrawal names (@p withdrawn_ids: forgotten since it was
 * retrieved) is left out; one whose handle's line an earlier withdrawal
 * replaced is sent as new, if retrieval found it again.  Nothing is recorded
 * until session_focus_commit_locked.
 *
 * @param hist_conv     The conversation @p hist holds (0: none yet)
 * @param question      The turn's question in @p hist, or NULL
 * @param withdrawn_ids Item ids this seam withdrew (a JSON array of strings), or NULL
 * @param out           Zeroed by the call; pass to session_focus_commit_locked
 *                      and then session_focus_notify
 * @return Heap text (caller frees), or NULL when nothing is sent
 */
char *session_focus_items_locked(struct session *session,
                                 struct json_object *hist,
                                 int64_t hist_conv,
                                 struct json_object *question,
                                 const char *tag,
                                 const composed_prompt_t *cp,
                                 struct json_object *withdrawn_ids,
                                 session_focus_turn_t *out);

/**
 * @brief Record what the turn's context showed, once it is attached (or not:
 *        @p attached false makes every item due to be sent left out)
 *
 * Caller holds history_mutex.  Sets the session's citation map (this turn's
 * sent and named items) and its list of earlier items the history still
 * shows (citable this turn).
 */
void session_focus_commit_locked(struct session *session,
                                 session_focus_turn_t *turn,
                                 bool attached);

/**
 * @brief Tell the client what the turn's retrieval found, each item with its
 *        place (session_focus_client_notice), then free @p turn
 *
 * Called after the history lock is released (the client's registry lock is
 * never taken under it).  Nothing is told when retrieval didn't run.  An item
 * the seam didn't send (a NULL @p turn: there was no history to apply to; or
 * it couldn't choose) is told as left out.
 */
void session_focus_notify(struct session *session,
                          const composed_prompt_t *cp,
                          session_focus_turn_t *turn);

/**
 * @brief The memory items the session's live history shows for @p conv_id
 *
 * Item ids ("fact:8502", in the vocabulary of the conversation's handles),
 * one per handle a turn context still shows (not withdrawn, not summarized
 * away), in handle order, at most SESSION_FOCUS_CONTEXT_ITEMS_MAX.  Empty
 * when the live history isn't @p conv_id's.  Recorded as what the session's
 * client was told.  Takes history_mutex; reads the conversation's stored
 * handles (no lock held) when the session's table isn't @p conv_id's.
 *
 * @return A JSON array of strings (caller puts it), or NULL on allocation failure
 */
struct json_object *session_focus_context_items(struct session *session, int64_t conv_id);

/**
 * @brief Tell a WebUI session's client the set its live history shows for
 *        @p conv_id (session_focus_items_client_notice), when it differs from
 *        what the client was last told
 *
 * For a change outside a turn (a withdrawal); a turn tells its own set.  No
 * lock held by the caller.
 */
void session_focus_tell_context_items(struct session *session, int64_t conv_id);

/**
 * @brief The client's view of the items its session's history shows changed
 *        without a turn's context_injection: @p context_items for @p conv_id
 *
 * A no-op here; the WebUI replaces it.  Called with no lock held.
 *
 * @return Whether it went to a client (only then is it recorded as told)
 */
bool session_focus_items_client_notice(struct session *session,
                                       int64_t conv_id,
                                       struct json_object *context_items);

/**
 * @brief Clear the per-turn citation state (memory citation signal): the
 *        stash, the tool-sourced set, and the earlier items citable.
 *
 * SELF-LOCKING — acquires `session->history_mutex` internally.  Called at
 * dispatch entry so a turn whose context has no items cannot inherit the
 * previous turn's [M#]→item_id map and false-validate a stale `<cited>`.
 */
void session_citation_stash_clear(struct session *session);

/**
 * @brief The client's context panel: what the turn's retrieval found
 *
 * A no-op here; the WebUI replaces it (a surface without a panel has nothing
 * to show it on).  @p states is in @p cp->focus_items order (@p n_states of
 * them), or NULL when they couldn't be told (every item is then shown as
 * new).  @p memory_tokens: an estimate of the tokens the items this turn
 * sent take (0: none sent).  @p context_items: the item ids the history shows
 * after the turn (a JSON array, borrowed), or NULL when none are known; it
 * goes only to the session's own client.
 *
 * @return Whether @p context_items went to the session's own client
 */
bool session_focus_client_notice(struct session *session,
                                 const composed_prompt_t *cp,
                                 const focus_item_state_t *states,
                                 int n_states,
                                 int memory_tokens,
                                 struct json_object *context_items);

#ifdef __cplusplus
}
#endif

#endif /* SESSION_FOCUS_H */
