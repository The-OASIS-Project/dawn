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
 * Internal header shared by memory_db*.c TUs.
 *
 * Phase 6 source split — these helpers were `static` in memory_db.c before
 * the file was decomposed into per-noun sources (facts / summaries / prefs /
 * entities / relations).  Promoted to non-static so the new TUs can share
 * them without duplicating the code.  NOT a public API — callers outside
 * src/memory/memory_db*.c must not include this header.
 *
 * All helpers in this header assume the caller holds AUTH_DB_LOCK except
 * where noted.  See memory_db.c for the canonical implementations.
 */
#ifndef DAWN_MEMORY_DB_INTERNAL_H
#define DAWN_MEMORY_DB_INTERNAL_H

#include <sqlite3.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "memory/memory_db.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Bind provenance columns to sequential params at (base, base+1, base+2).
 * Emits SQLITE_NULL for all three when prov is NULL or prov->conv_id <= 0.
 * Caller must hold AUTH_DB_LOCK (operates on a prepared statement). */
void memory_db_internal_bind_provenance(struct sqlite3_stmt *stmt,
                                        int base,
                                        const memory_provenance_t *prov);

/* Build a LIKE pattern wrapping `keywords` with `%` and escaping the LIKE
 * metacharacters %, _, \\ with backslash.  Output is NUL-terminated even on
 * overflow.  Pure helper — no locks involved. */
void memory_db_internal_build_like_pattern(const char *keywords, char *out_pattern, size_t max_len);

/** One fact as memory_db_fact_create_at writes it, and what a restored row
 *  also carries (0: none). */
typedef struct {
   const char *text;
   float confidence;
   const char *source;
   int64_t created_at;              /**< epoch s */
   int64_t expires_at;              /**< epoch s; 0: durable */
   const memory_provenance_t *prov; /**< NULL: unsourced, conversation origin, not outside */
   const char *stems;               /**< memory_stem_string(text), made with no lock held */
   int64_t subject_entity_id;       /**< the entity it is about */
   int64_t superseded_by;           /**< history: the fact that replaced it */
   int superseded_kind;             /**< MEMORY_SUPERSEDED_* (with superseded_by) */
   int64_t superseded_at;           /**< epoch s (with superseded_by) */
} memory_db_fact_insert_t;

/**
 * @brief Insert one fact with its normalized hash, its keyword-index entry and
 *        its source, atomically: in the caller's transaction, or in a
 *        savepoint of its own when there is none
 *
 * The ids @p row gives (subject_entity_id, superseded_by) must be rows of
 * @p user_id: the helper does not check.  memory_facts has no unique index, so
 * a refusal is a constraint, trigger or database error.  Caller holds the lock.
 *
 * @param user_id Owner
 * @param row     The fact (non-NULL)
 * @param id_out  Receives the new id (may be NULL)
 * @return MEMORY_DB_SUCCESS, or MEMORY_DB_FAILURE with nothing written
 */
int memory_db_internal_fact_insert_locked(int user_id,
                                          const memory_db_fact_insert_t *row,
                                          int64_t *id_out);

/** One preference as memory_db_internal_pref_insert_locked writes it. */
typedef struct {
   const char *category;
   const char *value;
   float confidence;
   const char *source;
   int64_t created_at; /**< epoch s */
   int64_t updated_at; /**< epoch s */
   int reinforcement_count;
   int outside; /**< outside_kind_t */
} memory_db_pref_insert_t;

/**
 * @brief Add a preference unless the user has one under its category already
 *
 * Its confidence, source, times and reinforcement count, unsourced.  Never
 * reinforces or replaces, unlike memory_db_pref_upsert.  Caller holds the lock.
 *
 * @param user_id      Owner
 * @param row          The preference (non-NULL)
 * @param conflict_out Receives true when the category was there (nothing
 *                     written) (non-NULL)
 * @return MEMORY_DB_SUCCESS or MEMORY_DB_FAILURE
 */
int memory_db_internal_pref_insert_locked(int user_id,
                                          const memory_db_pref_insert_t *row,
                                          bool *conflict_out);

/** One summary as memory_db_summary_create_at writes it. */
typedef struct {
   const char *session_id;
   const char *summary;
   const char *topics;    /**< NULL: "" */
   const char *sentiment; /**< NULL: "neutral" */
   int64_t created_at;    /**< epoch s */
   int message_count;
   int duration_seconds;
   bool consolidated;
   const memory_provenance_t *prov; /**< NULL: no source, not outside */
} memory_db_summary_insert_t;

/**
 * @brief Insert one summary.  Caller holds the lock.
 *
 * @param user_id Owner
 * @param row     The summary (non-NULL; session_id and summary non-NULL)
 * @param id_out  Receives the new id (may be NULL)
 * @return MEMORY_DB_SUCCESS, or MEMORY_DB_FAILURE with nothing written
 */
int memory_db_internal_summary_insert_locked(int user_id,
                                             const memory_db_summary_insert_t *row,
                                             int64_t *id_out);

/** One entity as memory_db_internal_entity_insert_locked writes it. */
typedef struct {
   const char *name;
   const char *entity_type;
   const char *canonical_name; /**< memory_make_canonical_name(name), made by the caller */
   int64_t first_seen;         /**< epoch s */
   int64_t last_seen;          /**< epoch s; 0 stores none */
   int mention_count;
   bool is_user_self;
} memory_db_entity_insert_t;

/**
 * @brief Add an entity unless the user has one with its canonical name
 *
 * Its own counts and times: never a count bump or a name change, unlike
 * memory_db_entity_upsert.  Caller holds the lock.
 *
 * @param user_id      Owner
 * @param row          The entity (non-NULL)
 * @param id_out       Receives the new id, 0 on a conflict (may be NULL)
 * @param conflict_out Receives true when the name was there (nothing written)
 *                     (non-NULL)
 * @return MEMORY_DB_SUCCESS, or MEMORY_DB_FAILURE (a second self, a missing
 *         field, or the database)
 */
int memory_db_internal_entity_insert_locked(int user_id,
                                            const memory_db_entity_insert_t *row,
                                            int64_t *id_out,
                                            bool *conflict_out);

/** One relation as memory_db_internal_relation_insert_locked writes it (0 and
 *  NULL: none). */
typedef struct {
   int64_t subject_entity_id;
   const char *relation;
   int64_t object_entity_id;
   const char *object_value;
   int64_t fact_id;
   float confidence;
   int64_t created_at; /**< epoch s */
   int64_t valid_from; /**< epoch s */
   int64_t valid_to;   /**< epoch s; 0: open */
   int mention_count;
   int64_t closed_by_fact_id;
   int64_t merged_from_fact_id;
   int outside; /**< outside_kind_t */
} memory_db_relation_insert_t;

/**
 * @brief Add a relation, unsourced, with its own counts and times
 *
 * An open row (valid_to 0) the user already has open (same subject, relation
 * and object) is not written: never a count bump, unlike
 * memory_db_relation_create.  A closed row is always written: open rows alone
 * are unique.  The ids @p row gives (subject, object, fact, closed_by,
 * merged_from) must be rows of @p user_id: the helper does not check.  Caller
 * holds the lock.
 *
 * @param user_id      Owner
 * @param row          The relation (non-NULL)
 * @param id_out       Receives the new id, 0 on a conflict (may be NULL)
 * @param conflict_out Receives true when the open row was there (nothing
 *                     written) (non-NULL)
 * @return MEMORY_DB_SUCCESS, or MEMORY_DB_FAILURE (a missing entity or fact,
 *         or the database)
 */
int memory_db_internal_relation_insert_locked(int user_id,
                                              const memory_db_relation_insert_t *row,
                                              int64_t *id_out,
                                              bool *conflict_out);

/**
 * @brief contacts_add with the lock held and the contact's own creation time
 *
 * @param user_id    Owner
 * @param entity_id  The entity it belongs to (must be the user's)
 * @param field_type "email", "phone", "address"
 * @param value      The contact value (non-empty)
 * @param label      Optional label (NULL: "")
 * @param created_at Epoch s
 * @return MEMORY_DB_SUCCESS, MEMORY_DB_NOT_FOUND (the entity isn't the user's:
 *         nothing written) or MEMORY_DB_FAILURE
 */
int contacts_add_locked(int user_id,
                        int64_t entity_id,
                        const char *field_type,
                        const char *value,
                        const char *label,
                        int64_t created_at);

/**
 * @brief memory_db_entity_alias_link inside the caller's transaction, for a
 *        soft link
 *
 * Entity @p source_id becomes an alias of @p target_id (of the entity it
 * names, when @p target_id is itself an alias), and the link's audit row
 * records both canonical names.  Refused when the source has aliases of its
 * own.  In a savepoint of its own, so a refusal writes nothing.  The caller
 * invalidates the entity cache after unlocking.  Caller holds the lock.
 *
 * @param user_id         Owner of both entities
 * @param source_id       The entity that becomes an alias
 * @param target_id       The entity it is linked to
 * @param reason          Why, for the audit row (non-NULL)
 * @param composite_score The merge score (negative: none)
 * @param evidence_json   The merge evidence (NULL: none)
 * @param link_id_out     Receives the audit row's id (may be NULL)
 * @return MEMORY_DB_SUCCESS, MEMORY_DB_NOT_FOUND (either entity not the
 *         user's) or MEMORY_DB_FAILURE
 */
int memory_db_internal_alias_link_locked(int user_id,
                                         int64_t source_id,
                                         int64_t target_id,
                                         const char *reason,
                                         float composite_score,
                                         const char *evidence_json,
                                         int64_t *link_id_out);

/**
 * @brief Entity @p source_id made an alias of @p target_id as given, with its
 *        audit row, inside the caller's transaction
 *
 * As memory_db_internal_alias_link_locked, but neither redirected to the
 * entity @p target_id names nor refused when the source has aliases of its
 * own: putting a saved copy back links its entities as the store held them.
 * Caller holds the lock.
 *
 * @param user_id   Owner of both entities
 * @param source_id The entity that becomes an alias
 * @param target_id The entity it is linked to
 * @param reason    Why, for the audit row (non-NULL)
 * @return MEMORY_DB_SUCCESS, MEMORY_DB_NOT_FOUND (either entity not the
 *         user's) or MEMORY_DB_FAILURE
 */
int memory_db_internal_alias_link_as_stored_locked(int user_id,
                                                   int64_t source_id,
                                                   int64_t target_id,
                                                   const char *reason);

/**
 * @brief Make an entity the user's own (is_user_self)
 *
 * Only a row that isn't already and isn't an alias, and only while the user
 * has no other (the unique index refuses a second).  Caller holds the lock.
 *
 * @param user_id   Owner
 * @param entity_id The entity
 * @return MEMORY_DB_SUCCESS, MEMORY_DB_NOT_FOUND (no such row of the user,
 *         already self, or an alias) or MEMORY_DB_FAILURE
 */
int memory_db_internal_entity_promote_self_locked(int user_id, int64_t entity_id);

/* memory_db_fact_find_similar with the lock held. */
int memory_db_internal_fact_find_similar_locked(int user_id,
                                                const char *fact_text,
                                                memory_fact_t *out_facts,
                                                int max_facts,
                                                int *count_out);

/* memory_db_entity_delete_orphans with the lock held (no cache dropped). */
int memory_db_internal_entity_delete_orphans_locked(int user_id,
                                                    const int64_t *ids,
                                                    int n,
                                                    int *deleted_out);

/* memory_db_delete_user_memories_ex's deletes inside the caller's
 * transaction (no cache dropped).  Caller holds the lock. */
int memory_db_internal_delete_user_memories_locked(int user_id, unsigned flags);

/* Remove a fact's keyword-index (FTS5) entry.  Needs the stems it was indexed
 * with (stem the fact text outside the lock).  Caller must hold AUTH_DB_LOCK.
 * Returns 0 on success, non-zero on failure (logged; search degrades). */
int memory_db_internal_fts5_delete_fact_locked(int64_t fact_id, const char *fact_stems);

/* Run @p sql with ?1 = @p user_id, ?2 = @p a, ?3 = @p b (those it has; a
 * statement without ?2 ignores @p a); the sqlite3_step result.  @p sql must be
 * a string literal: the prepared statement is kept, keyed by its address, for
 * the next call (a per-fact delete runs the same few statements many times
 * under the lock).  Caller holds the lock. */
int memory_db_internal_exec_locked(const char *sql, int user_id, int64_t a, int64_t b);

/* A row's sources all lie in conversation set @p convs (SQL of a list of
 * ids): no source row (@p src_table by @p src_col) outside it, and its own
 * source_conversation_id unset or in it.  Row aliased @p alias. */
#define MEMORY_ROW_TAUGHT_ONLY_BY(alias, src_table, src_col, convs)                              \
   "NOT EXISTS (SELECT 1 FROM " src_table " x WHERE x." src_col " = " alias ".id AND "           \
   "x.conversation_id NOT IN " convs ") AND (" alias ".source_conversation_id IS NULL OR " alias \
   ".source_conversation_id IN " convs ")"

/* The fact's whole text when @p user_id owns it, else NULL (caller frees),
 * with its keyword-index stems written into @p stems.  Call with no lock held
 * (the stemmer mutex is a leaf). */
char *memory_db_internal_fact_stems(int64_t fact_id, int user_id, char *stems, size_t size);

/* Delete one fact as memory_db_fact_delete does (its keyword-index rows from
 * @p stems, its relations unless another conversation taught them, the
 * entities only it named), in a savepoint of its own: inside the caller's
 * transaction, or alone.  @p all_relations: every relation the fact stated
 * goes, whoever else taught it (the user withdrawing the statement).  The
 * caller invalidates the embedding caches after unlocking.  MEMORY_DB_SUCCESS
 * (with *deleted false when there was no such fact) or MEMORY_DB_FAILURE.
 * Caller holds the lock. */
int memory_db_internal_fact_delete_locked(int user_id,
                                          int64_t fact_id,
                                          const char *stems,
                                          bool all_relations,
                                          int *entities_gone,
                                          bool *deleted);

/* The columns memory_db_internal_reopen_rows_locked reads, from closed
 * relations of the user (?1); callers append their conditions. */
#define MEMORY_REOPEN_SELECT                                                 \
   "SELECT id, subject_entity_id, relation, COALESCE(object_entity_id, 0), " \
   "COALESCE(object_value, '') FROM memory_relations WHERE user_id = ?1 AND valid_to IS NOT NULL "

/* Reopen the relations @p sel selects (MEMORY_REOPEN_SELECT, bound), unless a
 * value is open again already (that one, any for a one-at-a-time relation, or
 * its contradiction on the same object; counted in *kept_closed), the number
 * reopened into *reopened.  @p sel is finalized.  MEMORY_DB_SUCCESS or
 * MEMORY_DB_FAILURE.  Caller holds the lock inside its transaction. */
int memory_db_internal_reopen_rows_locked(int user_id,
                                          sqlite3_stmt *sel,
                                          int *reopened,
                                          int *kept_closed);

/* memory_db_fact_restore inside the caller's transaction: fact @p fact_id
 * current again, what merges moved off it moved back, the relations its
 * keeper (into *keeper_out) closed reopened as reopen_rows_locked does.
 * MEMORY_DB_SUCCESS, MEMORY_DB_NOT_FOUND (not the user's, or not superseded:
 * nothing written) or MEMORY_DB_FAILURE (roll back).  The caller invalidates
 * the fact cache after unlocking.  Caller holds the lock. */
int memory_db_internal_fact_restore_locked(int user_id,
                                           int64_t fact_id,
                                           int64_t *keeper_out,
                                           memory_restore_result_t *out);

/* Reopen closed relation @p relation_id as reopen_rows_locked does (not when
 * that value, any value of a one-at-a-time relation, or its contradiction is
 * open), *reopened saying whether it was.  Caller holds the lock. */
int memory_db_internal_relation_reopen_locked(int user_id, int64_t relation_id, bool *reopened);

/* memory_db_entity_alias_unlink inside the caller's transaction: the link's
 * source entity (into *source_out) no longer an alias, the link stamped
 * unlinked.  MEMORY_DB_SUCCESS, MEMORY_DB_NOT_FOUND (no such link of the
 * user, or unlinked already) or MEMORY_DB_FAILURE (a hard merge, or the
 * database).  The caller invalidates the entity cache after unlocking.
 * Caller holds the lock. */
int memory_db_internal_alias_unlink_locked(int user_id,
                                           int64_t link_id,
                                           const char *reason,
                                           int64_t *source_out);

/* memory_db_fact_source_remove with the lock held: the sqlite3_step result,
 * *removed saying whether a row went. */
int memory_db_internal_fact_source_remove_locked(int64_t fact_id,
                                                 int user_id,
                                                 int64_t conv_id,
                                                 bool *removed);

/* A user's forget, as one transaction (memory_db_fact_settle.c): the caller
 * clears temp table fact_going (memory_db_internal_going_reset_locked) and
 * fills it with every fact that goes; memory_db_internal_settle_going_locked()
 * runs before the deletes (it reads links the deletes clear); the caller
 * deletes the facts and their relations;
 * memory_db_internal_restore_settled_locked() runs after the relation
 * deletes (a going fact's open relation would block a reopen) and before the
 * entity sweep, and reports the replaced values now current (up to @p max ids
 * into @p ids, the full count into *count).  All run inside the caller's
 * transaction and return MEMORY_DB_SUCCESS or MEMORY_DB_FAILURE (roll back).
 * The caller invalidates the embedding caches after unlocking. */
int memory_db_internal_going_reset_locked(void);
int memory_db_internal_settle_going_locked(int user_id);
int memory_db_internal_restore_settled_locked(int user_id, int64_t *ids, int max, int *count);
/* How many replaced values forgetting fact_going would bring back (no writes
 * but the temp tables), and the first of them into *first_id (may be NULL):
 * the forget preview. */
int memory_db_internal_settle_count_locked(int user_id, int *restored, int64_t *first_id);

/* Prune the facts @p seed_sql selects ("SELECT id, 0 FROM memory_facts ...",
 * ?1 the user, ?2 @p cutoff, ?3 @p threshold, those it uses) with their whole
 * history (every fact superseded under them, merged or replaced): pruning says
 * a fact aged out, not that it was wrong, so nothing comes back.  Deleted as
 * memory_db_fact_delete does, deepest first, in transactions of a bounded
 * number of facts (the lock is let go between them), each checking the set
 * is still what the seed selects.  @p what names it in the log.  Takes the
 * lock itself. */
int memory_db_internal_prune_with_history(int user_id,
                                          const char *seed_sql,
                                          int64_t cutoff,
                                          double threshold,
                                          const char *what,
                                          int *count_out);

#define MEMORY_DB_STR_(x) #x
#define MEMORY_DB_STR(x) MEMORY_DB_STR_(x)

/* MEMORY_SUPERSEDED_* as SQL literals. */
#define MEMORY_MERGED_SQL MEMORY_DB_STR(MEMORY_SUPERSEDED_MERGED)
#define MEMORY_REPLACED_SQL MEMORY_DB_STR(MEMORY_SUPERSEDED_REPLACED)

/* MEMORY_CHAIN_DEPTH_MAX (memory_db.h) as an SQL literal. */
#define MEMORY_CHAIN_DEPTH_SQL MEMORY_DB_STR(MEMORY_CHAIN_DEPTH_MAX)

/* A walk's "was any link on the way a replace" (@p acc) with @p alias's link
 * to its keeper folded in: no link when it has no keeper (a kind left behind
 * by a delete that cleared superseded_by through the foreign key isn't one). */
#define MEMORY_LINK_KIND(alias, acc)                                                 \
   "CASE WHEN " alias ".superseded_by IS NULL THEN " acc " ELSE MAX(" acc ", " alias \
   ".superseded_kind) END"

/* CTE @p name(id, d): fact @p root_sql and the facts merged into it, at any
 * depth (the facts that are the same fact).  @p user_sql the user's param. */
#define MEMORY_MERGED_UNDER_CTE(name, root_sql, user_sql)                                        \
   name "(id, d) AS (SELECT " root_sql ", 0 UNION SELECT f.id, m.d + 1 FROM memory_facts f "     \
        "JOIN " name " m ON f.superseded_by = m.id WHERE f.superseded_kind = " MEMORY_MERGED_SQL \
        " AND +f.user_id = " user_sql " AND m.d < " MEMORY_CHAIN_DEPTH_SQL ")"

/* Which *_sources table memory_db_internal_source_add_locked() writes. */
typedef enum {
   MEMORY_SOURCE_FACT,
   MEMORY_SOURCE_RELATION,
   MEMORY_SOURCE_PREFERENCE,
} memory_source_kind_t;

/* Record that row @p row_id of @p kind was learned from @p conv_id (no-op for
 * conv_id <= 0, or before the v89 migration).  Caller must hold AUTH_DB_LOCK. */
void memory_db_internal_source_add_locked(memory_source_kind_t kind,
                                          int64_t row_id,
                                          int64_t conv_id);

/* Forgetting a conversation: SQL fragments bound as ?1 = user_id, ?2 = the
 * conversation id.  Shared by the count shown before a forget and the forget
 * itself, so the two always agree.
 *
 * What is forgotten is the conversation's set: it, and every conversation of
 * the user's split from it before v67 (continued_from, historical: nothing
 * writes it now, so for any later conversation the set is the conversation
 * alone), transitively.  A continuation opens with a summary of its parent, so
 * what it taught came from the parent too.  UNION ends a cycle.
 *
 * A row goes only if it was learned from the set alone (one another
 * conversation also taught stays; it just loses these sources).  The sources
 * are the kind's *_sources table plus the row's own source_conversation_id
 * (either one naming a conversation outside the set keeps the row, so the two
 * can't disagree into a loss), and a row also learned outside any conversation
 * (origin_unsourced: "remember", an import) always stays; the set's rows are
 * found through the source indexes, so the cost follows the conversations'
 * size, not the user's whole memory. */
#define MEMORY_FORGET_CONV                                                                     \
   "(WITH RECURSIVE forget_set(id) AS (SELECT ?2 UNION SELECT c.id FROM conversations c JOIN " \
   "forget_set ON c.continued_from = forget_set.id WHERE c.user_id = ?1) SELECT id FROM "      \
   "forget_set)"
#define MEMORY_FORGET_ONLY_FROM(alias, table, src_table, src_col)                               \
   "(" alias ".user_id = ?1 AND " alias ".origin_unsourced = 0 AND " alias                      \
   ".id IN (SELECT " src_col " FROM " src_table " WHERE conversation_id IN " MEMORY_FORGET_CONV \
   " UNION ALL SELECT id FROM " table                                                           \
   " WHERE user_id = ?1 AND source_conversation_id IN " MEMORY_FORGET_CONV                      \
   ") AND " MEMORY_ROW_TAUGHT_ONLY_BY(alias, src_table, src_col, MEMORY_FORGET_CONV) ")"
/* memory_facts aliased "f": learned only from the conversation. */
#define MEMORY_FORGET_FACT_WHERE \
   MEMORY_FORGET_ONLY_FROM("f", "memory_facts", "memory_fact_sources", "fact_id")
/* Ids of the facts that go: learned only from the conversation, plus the duplicates
 * merged into them, down the chain (a merged fact is the fact it went into).
 * The values they replaced are history, not the facts themselves: they stay,
 * and memory_db_settle_going_locked() brings them back or hands them on.  The
 * chain stops at a fact learned outside any conversation (an import, a save
 * with no conversation): it stays.
 * "+p.user_id" keeps the planner on idx_memory_facts_superseded_by: on user_id
 * it scans all of the user's facts per step of the recursion (seconds, under the
 * global database lock).  tests/test_memory_provenance.c pins the plan. */
#define MEMORY_FORGET_FACT_IDS                                                    \
   "WITH RECURSIVE forget_gone(id) AS (SELECT f.id FROM memory_facts f "          \
   "WHERE " MEMORY_FORGET_FACT_WHERE                                              \
   " UNION SELECT p.id FROM memory_facts p JOIN forget_gone g ON "                \
   "p.superseded_by = g.id WHERE +p.user_id = ?1 AND p.origin_unsourced = 0 AND " \
   "p.superseded_kind = " MEMORY_MERGED_SQL ") SELECT id FROM forget_gone"
/* Ids of the relations that go (@p facts: SQL selecting the fact ids that go):
 * learned only from the conversation, or tied to a fact that goes and learned
 * from no other conversation.  One tied to a fact but also taught elsewhere
 * stays (its fact_id is cleared).  A UNION so each arm uses its own index
 * ("+r.user_id": the fact arm seeks idx_memory_relations_fact). */
#define MEMORY_FORGET_RELATION_IDS_IN(facts)                                                  \
   "SELECT r.id FROM memory_relations r WHERE " MEMORY_FORGET_ONLY_FROM(                      \
       "r", "memory_relations", "memory_relation_sources",                                    \
       "relation_id") " UNION SELECT r.id FROM memory_relations r WHERE +r.user_id = ?1 AND " \
                      "r.fact_id IN (" facts                                                  \
                      ") AND r.origin_unsourced = 0 AND " MEMORY_ROW_TAUGHT_ONLY_BY(          \
                          "r", "memory_relation_sources", "relation_id", MEMORY_FORGET_CONV)
#define MEMORY_FORGET_RELATION_IDS MEMORY_FORGET_RELATION_IDS_IN(MEMORY_FORGET_FACT_IDS)
/* A memory_entities row nothing else names any more (?1: the user): not the
 * user's own (is_user_self; a generic "user" entity is recreated on its next
 * mention), no relation or fact about it, no contact, alias or merge pointing at
 * it, not itself linked as another's alias (its canonical_id set: the link
 * would lose its source), and not the subject an applied (or stale) op's
 * pre-image holds for its undo (a malformed pre-image names nothing).  An
 * entity an alias still targets stays (its target column can't be nulled).
 * The one definition of "named": the nightly sweep (ENTITY_ORPHAN_SQL) adds
 * what only it keeps.  One index seek each ("+user_id" keeps the planner off
 * the user_id index, which scans every relation per entity); the pre-image
 * list is read once per statement. */
#define MEMORY_ENTITY_UNREFERENCED                                                          \
   "memory_entities.is_user_self = 0 AND memory_entities.canonical_id IS NULL AND "         \
   "NOT EXISTS (SELECT 1 FROM memory_relations r WHERE "                                    \
   "            r.subject_entity_id = memory_entities.id AND +r.user_id = ?1) AND "         \
   "NOT EXISTS (SELECT 1 FROM memory_relations r WHERE "                                    \
   "            r.object_entity_id = memory_entities.id AND +r.user_id = ?1) AND "          \
   "NOT EXISTS (SELECT 1 FROM memory_facts f WHERE f.user_id = ?1 AND "                     \
   "            f.subject_entity_id = memory_entities.id) AND "                             \
   "NOT EXISTS (SELECT 1 FROM contacts c WHERE c.entity_id = memory_entities.id) AND "      \
   "NOT EXISTS (SELECT 1 FROM memory_entities a WHERE "                                     \
   "            a.canonical_id = memory_entities.id) AND "                                  \
   "NOT EXISTS (SELECT 1 FROM memory_entity_aliases al WHERE al.user_id = ?1 AND "          \
   "            al.target_entity_id = memory_entities.id) AND "                             \
   "memory_entities.id NOT IN (SELECT s FROM (SELECT CASE WHEN json_valid(pre_image) THEN " \
   "json_extract(pre_image, '$.subject_entity_id') END AS s FROM memory_consolidation_ops " \
   "WHERE user_id = ?1 AND status IN ('applied', 'stale')) WHERE s IS NOT NULL)"
/* memory_preferences aliased "p" (sources: every conversation that gave its
 * current value). */
#define MEMORY_FORGET_PREF_WHERE \
   MEMORY_FORGET_ONLY_FROM("p", "memory_preferences", "memory_preference_sources", "preference_id")

#ifdef __cplusplus
}
#endif

#endif /* DAWN_MEMORY_DB_INTERNAL_H */
