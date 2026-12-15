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
 * The memory export's reader: a user's six memory tables (facts with their
 * history, preferences, summaries, entities, relations, contacts) read in one
 * hold of the database lock into memory, each text whole, so the file is
 * written from a consistent copy with no lock held.
 */

#ifndef MEMORY_DB_EXPORT_H
#define MEMORY_DB_EXPORT_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Every reference below is a row id of the same snapshot, or 0: a row the
 * snapshot doesn't hold (another user's, deleted, expired, a note gloss) is
 * named as none. */

/** A fact, current or history, as the export writes it. */
typedef struct {
   int64_t id;
   const char *text; /**< whole */
   double confidence;
   const char *source;
   int64_t created_at;
   int64_t expires_at; /**< 0: durable */
   int origin;         /**< memory_origin_t */
   int outside;        /**< outside_kind_t */
   int64_t subject;    /**< entity */
   int64_t superseded_by;
   int superseded_kind;
   int64_t superseded_at;
   int64_t merged_from;
} memory_export_fact_t;

/** A preference. */
typedef struct {
   const char *category;
   const char *value;
   double confidence;
   const char *source;
   int64_t created_at;
   int64_t updated_at;
   int reinforcement_count;
   int outside;
} memory_export_pref_t;

/** A conversation summary. */
typedef struct {
   const char *summary; /**< whole */
   const char *topics;  /**< NULL when none */
   const char *sentiment;
   int64_t created_at;
   int message_count;
   int duration_seconds;
   int consolidated;
   int outside;
} memory_export_summary_t;

/** An entity row (an alias is its own row). */
typedef struct {
   int64_t id;
   const char *name;
   const char *entity_type;
   int64_t first_seen;
   int64_t last_seen;
   int mention_count; /**< the row's own, an alias's not merged into its canonical */
   int64_t alias_of;  /**< canonical_id */
   int is_user_self;
   const char *photo_id; /**< NULL when none (written only to a Replace's saved copy) */
} memory_export_entity_t;

/** A relation, open or closed. */
typedef struct {
   int64_t subject;
   const char *relation;
   int64_t object;    /**< entity, or 0 */
   const char *value; /**< literal object, NULL when none */
   int64_t fact;
   double confidence;
   int mention_count;
   int64_t created_at;
   int64_t valid_from;
   int64_t valid_to; /**< 0: open */
   int64_t closed_by;
   int64_t merged_from_fact;
   int outside;
} memory_export_relation_t;

/** A contact field of an entity. */
typedef struct {
   int64_t entity;
   const char *field_type;
   const char *value;
   const char *label;
   int64_t created_at;
} memory_export_contact_t;

typedef struct memory_export_arena memory_export_arena_t;

/** One user's memory, as an export writes it. */
typedef struct memory_export_snapshot {
   memory_export_entity_t *entities; /**< by id */
   int entity_count;
   memory_export_fact_t *facts; /**< current, then history; each by id */
   int fact_count;
   int current_count;           /**< the first current_count facts are current */
   memory_export_pref_t *prefs; /**< by category */
   int pref_count;
   memory_export_summary_t *summaries; /**< by created_at, id */
   int summary_count;
   memory_export_relation_t *relations; /**< by id */
   int relation_count;
   memory_export_contact_t *contacts; /**< by id */
   int contact_count;
   memory_export_arena_t *arena; /**< every text above */
} memory_export_snapshot_t;

/**
 * @brief Read @p user_id's memory into @p out, in one hold of the database lock
 *
 * Facts: the current ones the store lists (its expiry setting decides, as the
 * Memory panel's list does), and their history; a history row only when it is
 * not expired either and the fact that replaced it is in the snapshot.  Note glosses are left out
 * (their notes make them).  Entities are read row by row (an alias as its own row, with its own
 * counts).  Call with no lock held.
 *
 * @param user_id Owner
 * @param out     Receives the snapshot (free with memory_db_export_snapshot_free)
 * @return MEMORY_DB_SUCCESS, or MEMORY_DB_FAILURE (*out empty)
 */
int memory_db_export_snapshot(int user_id, memory_export_snapshot_t *out);

/**
 * @brief The oldest summary the store keeps (epoch s; 0: no retention): the
 *        nightly prune deletes older ones, and a snapshot leaves them out
 */
int64_t memory_db_export_summary_cutoff(void);

/**
 * @brief memory_db_export_snapshot() with the database lock already held: the
 *        memory as the caller's open transaction sees it (a Replace reads what
 *        it is about to delete in the same hold).  Facts past their expiry are
 *        kept (the store holds them until its prune, and a Replace deletes
 *        them); summaries past the retention are left out, as the export does
 *
 * @param user_id Owner
 * @param out     Receives the snapshot (free with memory_db_export_snapshot_free)
 * @return MEMORY_DB_SUCCESS, or MEMORY_DB_FAILURE (*out empty)
 */
int memory_db_export_snapshot_locked(int user_id, memory_export_snapshot_t *out);

/**
 * @brief Free a snapshot (an empty or failed one too)
 *
 * @param s The snapshot
 */
void memory_db_export_snapshot_free(memory_export_snapshot_t *s);

#ifdef __cplusplus
}
#endif

#endif /* MEMORY_DB_EXPORT_H */
