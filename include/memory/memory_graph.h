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
 * The memory graph: the shape of one user's memory as ids and links, for a
 * client to draw.  Canonical entities, the facts the Memory panel lists, the
 * summaries, the open relations between two entities, and for each node
 * nothing links, its nearest neighbour by embedding.  Ids only, but for each
 * entity's name and type (a label); fact and summary text is read by id
 * (memory_items.h).
 *
 * When the store is larger than the request's node budget, a selection is
 * sent (memory_graph_build says which).  A version, moved on by every change
 * the pushes tell, lets a client tell whether its copy is current.
 *
 * Reads are owner-scoped by user_id.  Builds run off the caller's thread, one
 * per user at a time; requests that arrive meanwhile wait for it
 * (memory_graph_submit).
 */

#ifndef MEMORY_GRAPH_H
#define MEMORY_GRAPH_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "memory/memory_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Nodes (entities, facts and summaries) a graph holds when a request names none. */
#define MEMORY_GRAPH_LIMIT_DEFAULT 2100
/** Fewest and most nodes a request may ask for (clamped). */
#define MEMORY_GRAPH_LIMIT_MIN 100
#define MEMORY_GRAPH_LIMIT_MAX 10000
/** Facts sent per entity when a request names none; 0 asks for all of them. */
#define MEMORY_GRAPH_FACTS_PER_ENTITY_DEFAULT 24

/** Bytes a version string takes, its terminator included. */
#define MEMORY_GRAPH_VERSION_MAX 256

/** Requests one user may have waiting on a build (the one it runs for included). */
#define MEMORY_GRAPH_WAITERS_MAX 8
/** Users with a build in flight at once. */
#define MEMORY_GRAPH_USERS_MAX 16
/** Bytes of a waiter's cookie, its terminator included. */
#define MEMORY_GRAPH_COOKIE_MAX 80

/** memory_graph_submit(): the user's waiter list (or the table of users) is full. */
#define MEMORY_GRAPH_BUSY 2

/** A node's kind, for a similar pair's ends. */
typedef enum {
   MEMORY_GRAPH_ENTITY,
   MEMORY_GRAPH_FACT,
   MEMORY_GRAPH_SUMMARY,
} memory_graph_kind_t;

typedef struct {
   int64_t id;
   char name[MEMORY_ENTITY_NAME_MAX];        /**< as shown; cut on a character */
   char entity_type[MEMORY_ENTITY_TYPE_MAX]; /**< as stored ("person", ...) */
   bool self;                                /**< the user's own entity */
   int fact_count; /**< its live facts, all of them (not only those sent) */
   int fact_off;   /**< its sent facts: memory_graph_t.entity_fact_ids[fact_off..] */
   int fact_n;
} memory_graph_entity_t;

typedef struct {
   int64_t id;
   int64_t conversation_id; /**< 0: none */
   int64_t entity_id;       /**< canonical subject entity, 0: none */
} memory_graph_fact_t;

typedef struct {
   int64_t id;
   int64_t a;               /**< canonical subject entity */
   int64_t b;               /**< canonical object entity */
   int64_t fact_id;         /**< 0: none, or its fact isn't in the graph */
   int64_t conversation_id; /**< 0: none */
} memory_graph_relation_t;

typedef struct {
   int64_t id;
   int64_t conversation_id; /**< 0: none */
} memory_graph_summary_t;

typedef struct {
   memory_graph_kind_t kind;
   int64_t id;
} memory_graph_ref_t;

/** A node nothing else links (@p a) and its nearest neighbour among the sent nodes (@p b). */
typedef struct {
   memory_graph_ref_t a;
   memory_graph_ref_t b;
} memory_graph_pair_t;

typedef struct {
   memory_graph_entity_t *entities; /**< self first, then by rank */
   int n_entities;
   int64_t *entity_fact_ids;
   memory_graph_fact_t *facts;
   int n_facts;
   memory_graph_relation_t *relations;
   int n_relations;
   memory_graph_summary_t *summaries; /**< newest first */
   int n_summaries;
   memory_graph_pair_t *similar;
   int n_similar;
   bool truncated; /**< a live node was left out */
   char version[MEMORY_GRAPH_VERSION_MAX];
} memory_graph_t;

/** @p limit clamped to [MEMORY_GRAPH_LIMIT_MIN, MEMORY_GRAPH_LIMIT_MAX]. */
int memory_graph_clamp_limit(int limit);

/**
 * @brief Read @p user_id's memory graph
 *
 * Live: the facts the Memory panel lists, canonical entities (a fact or
 * relation on an alias counts on its canonical entity), open relations whose
 * two canonical ends are distinct sent entities, every summary.  Past
 * @p limit nodes, a selection, as shares of the budget passed on when unused:
 * the user's own entity always; entities by live facts + open relations, up
 * to 30%; their facts round-robin in entity order (at most @p facts_per_entity
 * each, best first), up to 45%; summaries newest first, up to 15%; facts with
 * no entity newest first, up to 10%; then what is left: more entities with
 * links, more facts, more summaries, entities with none.
 *
 * The version is taken before the rows, which are read in one hold of the
 * database lock; vectors are copied out and the similar pairs scored with it
 * released.
 *
 * @param limit            Node budget (clamped)
 * @param facts_per_entity Facts per entity at most; 0: all
 * @param out              Freed with memory_graph_free (also on failure)
 * @return SUCCESS or FAILURE
 */
int memory_graph_build(int user_id, int limit, int facts_per_entity, memory_graph_t *out);

void memory_graph_free(memory_graph_t *g);

/** The current version: opaque, "<this run's start>-<generation>".  It changes
 *  with every memory change told by a push; equal means nothing changed since.
 *  Not a content hash. */
void memory_graph_version(char *out, size_t size);

/** A memory change: the version moves on (the strong pushes call it before
 *  they broadcast). */
void memory_graph_bump_version(void);

/**
 * @brief Called by a build once it has taken its version, before it reads the
 *        rows.  A weak no-op; a test defines it to know when a build started.
 */
void memory_graph_build_started(void);

/**
 * @brief Each orphan's nearest neighbour among @p n vectors, by cosine
 *
 * Pure (unit tests).  @p partner_out[i] is the index of node i's nearest other
 * node with a vector, for each i with @p orphan[i] set and a vector of its own
 * (norm > 0); -1 otherwise.
 */
int memory_graph_nearest(const float *embs,
                         const float *norms,
                         int n,
                         int dims,
                         const bool *orphan,
                         int *partner_out);

/** One request waiting on a build. */
typedef struct {
   uint32_t session_id;
   char cookie[MEMORY_GRAPH_COOKIE_MAX]; /**< the caller's, carried back unread */
   int limit;                            /**< clamped by memory_graph_submit */
   int facts_per_entity;                 /**< likewise; < 0: the default */
} memory_graph_waiter_t;

/**
 * @brief Answers waiters from a build: @p graph NULL when it failed.  Called
 *        on the build's thread with no lock held, once per build.
 */
typedef void (*memory_graph_deliver_fn)(int user_id,
                                        const memory_graph_t *graph,
                                        const memory_graph_waiter_t *waiters,
                                        int n);

/**
 * @brief Ask for @p user_id's graph
 *
 * With no build in flight for the user, one starts on a detached thread for
 * @p w's parameters.  Otherwise @p w waits: a build answers the waiters with
 * its parameters that were there when it started (one arriving later may ask
 * because of a change that build's read missed), and while any remain one more
 * build runs, for the newest's parameters.  Every waiter is answered once through
 * @p deliver.
 *
 * @return SUCCESS (started or waiting), MEMORY_GRAPH_BUSY (waiter list or user
 *         table full: not queued), or FAILURE (couldn't start: not queued)
 */
int memory_graph_submit(int user_id,
                        const memory_graph_waiter_t *w,
                        memory_graph_deliver_fn deliver);

/**
 * @brief The user's memory graph may have changed: told to their surfaces
 *
 * Called once per operation that changed memory (never per batch).  Weak: a
 * no-op unless the WebUI is built (its strong override sends
 * memory_graph_changed with the current version to every tab of the user).
 * The no-op sits beside the batch notify's in memory_db_consolidation.c, so
 * everything that links the memory store links it.  Never with the auth_db
 * lock held.
 */
void memory_graph_changed_notify(int user_id);

/**
 * @brief A remember stored new facts @p fact_ids: told to the user's surfaces
 *        in place of memory_graph_changed_notify.  Weak, as that one.
 */
void memory_learned_notify(int user_id, const int64_t *fact_ids, int n);

#ifdef __cplusplus
}
#endif

#endif /* MEMORY_GRAPH_H */
