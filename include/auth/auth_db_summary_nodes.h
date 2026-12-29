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
 * A conversation's summary nodes: one per compaction, each the summary of a
 * range of its messages.  The active stack (the nodes no later one replaced,
 * superseded_by NULL) is what a request carries in front of the first kept
 * question, oldest first; a replaced node stays readable for drill-down.
 * The active node's text opens with its label (summary_node_labelled), stored
 * as it was sent; a node made before labels (replaced since) has none.
 */

#ifndef AUTH_DB_SUMMARY_NODES_H
#define AUTH_DB_SUMMARY_NODES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <time.h>

/* core/tz.h's zone; only pointers to it here. */
typedef struct _icaltimezone tz_t;

#ifdef __cplusplus
extern "C" {
#endif

/** A node's token_count: its text as a compaction counts it (4 characters a
 *  token, and 20 for its message's overhead). */
#define SUMMARY_NODE_TOKENS(text) ((int)((strlen(text) + 20) / 4))

typedef struct {
   int64_t id;              /**< Its row id */
   int64_t conversation_id; /**< The conversation it summarizes */
   int64_t superseded_by;   /**< The node that replaced it in the stack; 0 = active */
   int depth;               /**< Its height: 0 a leaf, else its deepest replaced node's + 1 */
   int64_t msg_id_start;    /**< The first message its text covers */
   int64_t msg_id_end;      /**< The last (the watermark it was saved with) */
   int level;               /**< The compaction level that made it (llm_compaction_level_t) */
   char *summary_text;      /**< Its text, as sent (heap) */
   int token_count;         /**< SUMMARY_NODE_TOKENS of its text */
   time_t created_at;       /**< When it was saved */
} summary_node_t;

/** A node as the summary index lists it: no text, the times of its range. */
typedef struct {
   int64_t id;
   int64_t superseded_by; /**< 0 = active */
   int depth;
   int64_t msg_id_start;
   int64_t msg_id_end;
   int token_count;
   time_t first_at; /**< its range's first and last message times (0: none left) */
   time_t last_at;
} summary_node_info_t;

/**
 * @brief Get a summary node by ID
 *
 * @param node_id Node ID
 * @param node_out Output: node data (summary_text is heap-allocated, caller frees)
 * @return AUTH_DB_SUCCESS, AUTH_DB_NOT_FOUND, or AUTH_DB_FAILURE
 */
int summary_node_get(int64_t node_id, summary_node_t *node_out);

/**
 * @brief Get the most recent summary node for a conversation
 *
 * Queries summary_nodes for the given conversation ID only (the
 * conversation it continues isn't searched).
 *
 * @param conv_id Conversation ID to query
 * @param node_out Output: latest node (summary_text is heap-allocated, caller frees)
 * @return AUTH_DB_SUCCESS, AUTH_DB_NOT_FOUND, or AUTH_DB_FAILURE
 */
int summary_node_get_latest(int64_t conv_id, summary_node_t *node_out);

/**
 * @brief Free heap-allocated fields in a summary_node_t
 *
 * @param node The node (may be NULL)
 */
void summary_node_free(summary_node_t *node);

/**
 * @brief A conversation's active stack: its nodes no later one replaced,
 *        oldest range first
 *
 * @param conv_id   The conversation
 * @param nodes_out Heap array (free with summary_nodes_free), NULL when none
 * @param n_out     Its length
 * @return AUTH_DB_SUCCESS (none is success), AUTH_DB_INVALID or AUTH_DB_FAILURE
 */
int summary_node_active_stack(int64_t conv_id, summary_node_t **nodes_out, int *n_out);

/**
 * @brief Free @p n nodes of @p nodes and the array
 *
 * @param nodes The array (may be NULL)
 * @param n     Its length
 */
void summary_nodes_free(summary_node_t *nodes, int n);

/**
 * @brief A conversation's nodes for its summary index, the active stack first,
 *        each part newest range first, at most @p max into @p out; their
 *        count into *@p n_out and how many it has in all into *@p total_out
 *        (may be NULL)
 *
 * @param conv_id   The conversation
 * @param out       Where the nodes go
 * @param max       Its room
 * @param n_out     How many went
 * @param total_out How many it has in all (may be NULL)
 * @return AUTH_DB_SUCCESS, AUTH_DB_INVALID or AUTH_DB_FAILURE
 */
int summary_node_index(int64_t conv_id,
                       summary_node_info_t *out,
                       int max,
                       int *n_out,
                       int *total_out);

/**
 * @brief The nodes node @p node_id replaced, oldest range first, at most
 *        @p max into @p out, their count into *@p n_out
 *
 * @return AUTH_DB_SUCCESS, AUTH_DB_INVALID or AUTH_DB_FAILURE
 */
int summary_node_replaced(int64_t node_id, summary_node_info_t *out, int max, int *n_out);

/** One leaf a rebuild makes (summary_node_leaves): the node it is written to,
 *  the rows it covers, and its depth once written (1 when it keeps nodes it
 *  replaced: summaries that each covered the conversation from its start). */
typedef struct {
   int64_t node_id;
   int64_t first;
   int64_t last;
   int depth;
} summary_leaf_t;

/**
 * @brief The leaves conversation @p conv_id's stack is made again as, oldest
 *        first, at most @p max, their count into *@p n_out
 *
 * Each active node, with the nodes it replaced: when their ranges follow one
 * another inside its own (compactions of their own ranges, or a condensed
 * node's children), the leaves of each of them in turn, then the node's own
 * from past the last of them when its range goes on (a condensed node's
 * doesn't: it has none, and goes when the leaves are written,
 * conv_db_resummarize); when they overlap (summaries that each covered the
 * conversation from its start), one leaf over the node's whole range.
 *
 * @return AUTH_DB_SUCCESS, AUTH_DB_INVALID (more than @p max nodes) or
 *         AUTH_DB_FAILURE
 */
int summary_node_leaves(int64_t conv_id, summary_leaf_t *out, int max, int *n_out);

/**
 * @brief What the label of a summary of conversation @p conv_id's messages
 *        @p first_id through @p last_id covers: the first message into
 *        *@p start_out, and the first and last of the messages' times (0 when
 *        none is left)
 *
 * Takes the database lock.
 *
 * @param conv_id      The conversation
 * @param first_id     The summarized range's first message (0 or past
 *                     @p last_id: @p last_id)
 * @param last_id      Its last
 * @param cumulative   The summary covers what its conversation's summaries
 *                     did too: it starts at the first message any of them
 *                     covers, when that is earlier than @p first_id
 * @param start_out    The first message it covers
 * @param first_at_out The first message's time
 * @param last_at_out  The last message's time
 * @return AUTH_DB_SUCCESS, AUTH_DB_INVALID or AUTH_DB_FAILURE
 */
int summary_node_span(int64_t conv_id,
                      int64_t first_id,
                      int64_t last_id,
                      bool cumulative,
                      int64_t *start_out,
                      time_t *first_at_out,
                      time_t *last_at_out);

/**
 * @brief @p body labelled as summary_node_labelled() labels it, over rows
 *        @p first_id to @p last_id of conversation @p conv_id and their times
 *        (summary_node_span; none when it fails), or with no rows
 *        (@p last_id 0) over @p from to @p until
 *
 * Takes the database lock.  Heap, or NULL (out of memory).
 */
char *summary_node_labelled_range(int64_t conv_id,
                                  const char *body,
                                  int64_t first_id,
                                  int64_t last_id,
                                  time_t from,
                                  time_t until,
                                  const tz_t *zone);

/**
 * @brief @p body with its label line in front, the way a summary is stored
 *        and sent: "[Summary · messages A-B · <first> - <last>]"
 *
 * The ids are left out when @p last_id is 0 (rows not saved yet: a voice
 * surface's), the times when either is 0; times are in @p zone.
 *
 * @param body     The summary
 * @param first_id The first message it covers (0: @p last_id)
 * @param last_id  The last (0: no ids)
 * @param first_at The first message's time (0: no times)
 * @param last_at  The last message's time (0: no times)
 * @param zone     The zone the times are shown in
 * @return heap string, or NULL (out of memory)
 */
char *summary_node_labelled(const char *body,
                            int64_t first_id,
                            int64_t last_id,
                            time_t first_at,
                            time_t last_at,
                            const tz_t *zone);

#ifdef __cplusplus
}
#endif

#endif /* AUTH_DB_SUMMARY_NODES_H */
