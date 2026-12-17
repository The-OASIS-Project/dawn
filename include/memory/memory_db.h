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
 * the project author(s). Contributions include any modifications,
 * enhancements, or additions to the project. These contributions become
 * part of the project and are adopted by the project author(s).
 *
 * Memory Database API
 *
 * Provides CRUD operations for memory facts, preferences, and summaries.
 * Uses the auth_db module's SQLite database and prepared statements.
 * All functions are thread-safe via auth_db's mutex protection.
 *
 * Phase 1a (May 2026) split this header for cohesion: the entity graph
 * surface lives in memory_db_entities.h and fact-embedding storage lives
 * in memory_db_embeddings.h.  Both are included transitively below so
 * existing callers that `#include "memory/memory_db.h"` continue to
 * compile unchanged.
 */

#ifndef MEMORY_DB_H
#define MEMORY_DB_H

#include "memory/memory_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Return codes — defined in memory_types.h so the split sub-headers can
 * reference them without pulling in the memory_db.h umbrella.  Names
 * preserved exactly:
 *   MEMORY_DB_SUCCESS
 *   MEMORY_DB_FAILURE
 *   MEMORY_DB_NOT_FOUND
 *   MEMORY_DB_DUPLICATE
 *
 * Provenance typedef (memory_provenance_t) likewise lives in memory_types.h.
 */

/* =============================================================================
 * Fact Operations
 * ============================================================================= */

/**
 * @brief Create a new memory fact
 *
 * @param user_id User who owns this fact
 * @param fact_text The fact content
 * @param confidence Confidence level (0.0-1.0)
 * @param source Source of fact ("explicit" or "inferred")
 * @param prov Provenance (source range in conversation); NULL or conv_id==0 = no provenance
 * @param id_out Output: fact ID on success (may be NULL if caller doesn't need it)
 * @return MEMORY_DB_SUCCESS or MEMORY_DB_FAILURE
 */
int memory_db_fact_create(int user_id,
                          const char *fact_text,
                          float confidence,
                          const char *source,
                          const memory_provenance_t *prov,
                          int64_t *id_out);

/**
 * @brief Create a fact with an explicit created_at timestamp.
 *
 * Same semantics as memory_db_fact_create, except the caller controls the
 * created_at value.  Used by extraction paths that want the new row to
 * inherit the source conversation's creation time so a full reextract
 * preserves the natural temporal spread that recency-based retrieval
 * relies on (LIMIT-by-recency, weight_recency tiebreaks).
 *
 * @param created_at_override Unix epoch seconds. 0 = use time(NULL).
 *
 * @return MEMORY_DB_SUCCESS or MEMORY_DB_FAILURE.
 */
int memory_db_fact_create_at(int user_id,
                             const char *fact_text,
                             float confidence,
                             const char *source,
                             const memory_provenance_t *prov,
                             int64_t created_at_override,
                             int64_t *id_out);

/**
 * @brief Get a fact by ID, scoped to a user (CWE-639 defense-in-depth).
 *
 * SQL filters on `(id = ? AND user_id = ?)`, so a fact owned by a different
 * user returns MEMORY_DB_NOT_FOUND — same response a legitimately-missing
 * fact would get.  Don't use the response to distinguish the two cases.
 *
 * @param fact_id Fact ID to retrieve
 * @param user_id User ID (ownership check)
 * @param out_fact Output: populated fact structure
 * @return MEMORY_DB_SUCCESS, MEMORY_DB_NOT_FOUND, or MEMORY_DB_FAILURE
 */
int memory_db_fact_get(int64_t fact_id, int user_id, memory_fact_t *out_fact);

/**
 * @brief Whether a fact's expires_at currently hides it from retrieval (v58).
 *
 * Mirrors the SQL expiry retrieval guard `(expires_at IS NULL OR expires_at >=
 * now)` for the one retrieval path that cannot use it: the by-id semantic fetch
 * (`memory_db_fact_get` in the vector-only branch of hybrid search), which must
 * return the row so the caller can decide.  Returns true only when
 * `[memory] expire_enabled` is on, @p expires_at is set (non-zero), and it is in
 * the past — so a disabled config or a durable (0/NULL) fact is never hidden.
 *
 * @param expires_at The fact's expires_at (unix seconds; 0 = durable)
 * @return true if the fact should be hidden from retrieval right now
 */
bool memory_db_fact_expiry_hidden(int64_t expires_at);

/**
 * @brief The expiry cutoff a fact query binds: kept when
 *        (expires_at IS NULL OR expires_at >= cutoff).  0 when expiry is off.
 */
int64_t memory_db_fact_expiry_cutoff(void);

/**
 * @brief Sort order for the paginated fact/summary list readers.
 *
 * DEFAULT preserves each list's historical order (facts: confidence DESC;
 * summaries: created_at DESC). The CREATED_* orders sort by created_at.
 * An unrecognized value is treated as DEFAULT (never an error).
 */
typedef enum {
   MEMORY_SORT_DEFAULT = 0,  /**< list's natural order (facts: confidence; summaries: newest) */
   MEMORY_SORT_CREATED_DESC, /**< newest first (by created_at) */
   MEMORY_SORT_CREATED_ASC,  /**< oldest first (by created_at) */
} memory_list_sort_t;

/**
 * @brief List facts for a user (non-superseded only)
 *
 * @param user_id User ID
 * @param out_facts Output: array of facts (caller allocates)
 * @param max_facts Maximum facts to return
 * @param offset Starting offset for pagination
 * @param count_out Output: number of facts returned
 * @return MEMORY_DB_SUCCESS or MEMORY_DB_FAILURE
 */
int memory_db_fact_list(int user_id,
                        memory_fact_t *out_facts,
                        int max_facts,
                        int offset,
                        int *count_out);

/**
 * @brief List facts for a user with an explicit sort order.
 *
 * memory_db_fact_list() is the DEFAULT-order (confidence DESC) delegator of this.
 *
 * @param sort MEMORY_SORT_DEFAULT (confidence DESC), CREATED_DESC, or CREATED_ASC
 * @return MEMORY_DB_SUCCESS or MEMORY_DB_FAILURE
 */
int memory_db_fact_list_sorted(int user_id,
                               memory_list_sort_t sort,
                               memory_fact_t *out_facts,
                               int max_facts,
                               int offset,
                               int *count_out);

/**
 * @brief Search facts by keyword
 *
 * @param user_id User ID
 * @param keywords Search terms (will be wrapped in %...%)
 * @param out_facts Output: array of matching facts
 * @param max_facts Maximum facts to return
 * @param count_out Output: number of facts found
 * @return MEMORY_DB_SUCCESS or MEMORY_DB_FAILURE
 */
int memory_db_fact_search(int user_id,
                          const char *keywords,
                          memory_fact_t *out_facts,
                          int max_facts,
                          int *count_out);

/**
 * @brief BM25-ranked keyword search via FTS5, optionally from a time on.
 *
 * Stems @p query with Porter2, builds an FTS5 MATCH expression
 * (`"stem1" OR "stem2" ...`), runs the search, and sigmoid-normalizes
 * each row's raw BM25 score into [0, 1] using a query-length-adaptive
 * curve.  See `memory_bm25_get_params` for the curve.
 *
 * Behavior:
 *   - Empty / NULL query → returns SUCCESS with *count_out=0.
 *   - FTS5 statement missing (it is optional at startup) → returns
 *     SUCCESS with *count_out=0.
 *   - FTS5 not populated for some rows → those rows are absent from
 *     the result set; the caller's hybrid pipeline still surfaces them
 *     via the vector channel if their embeddings match.
 *
 * Scoring + normalization are adapted from Mem0 (Apache-2.0).  See
 * NOTICE.
 *
 * @param user_id    User to scope results to.
 * @param query      Free-form natural language query.
 * @param since_ts   Only facts created at or after this time; 0 = all.
 * @param out_facts  Output: facts ordered by BM25 score (best first).
 * @param out_scores Output: sigmoid-normalized BM25 scores in [0, 1]
 *                   parallel to @p out_facts.
 * @param max_facts  Capacity of @p out_facts / @p out_scores.
 * @param count_out  Output: number of facts written.
 * @return MEMORY_DB_SUCCESS on success, MEMORY_DB_FAILURE on bad args.
 */
int memory_db_fact_search_bm25_since(int user_id,
                                     const char *query,
                                     time_t since_ts,
                                     memory_fact_t *out_facts,
                                     float *out_scores,
                                     int max_facts,
                                     int *count_out);

/**
 * @brief Update fact access time, count, and reinforcement boost
 *
 * Called when a fact is retrieved for context injection.
 * Includes time-gated confidence reinforcement (only boosts if
 * last_accessed > 1 hour ago to prevent confidence pinning).
 *
 * @param fact_id Fact ID to update
 * @param user_id User ID (for ownership isolation)
 * @return MEMORY_DB_SUCCESS or MEMORY_DB_FAILURE
 */
int memory_db_fact_update_access(int64_t fact_id, int user_id);

/**
 * @brief Reinforce a fact's confidence because the model CITED it (Phase 2)
 *
 * Bumps confidence by `citation_reinforcement_boost` (ceilinged at 1.0), gated
 * by a 1 h cooldown on the dedicated `last_cited` column (distinct from
 * last_accessed, which the recall path stamps at injection time — see
 * auth_db_statements.c).  A cooldown-blocked or foreign-user call is a legitimate
 * no-op (0 rows changed) and still returns MEMORY_DB_SUCCESS.  Facts only (v1).
 *
 * @param fact_id Fact ID that was cited
 * @param user_id User ID (ownership check — SQL filter, defense-in-depth)
 * @return MEMORY_DB_SUCCESS (incl. cooldown no-op) or MEMORY_DB_FAILURE
 */
int memory_db_fact_reinforce_citation(int64_t fact_id, int user_id);

/**
 * @brief Update fact confidence
 *
 * @param fact_id Fact ID
 * @param user_id User ID (ownership check — SQL filter, defense-in-depth)
 * @param confidence New confidence value
 * @return MEMORY_DB_SUCCESS or MEMORY_DB_FAILURE
 */
int memory_db_fact_update_confidence(int64_t fact_id, int user_id, float confidence);

/**
 * @brief Record a stored fact as one the user stated (source "explicit").
 *
 * For a stored fact not already explicit (inferred or imported) that the user
 * then says; a note gloss is left as it is.
 *
 * @param fact_id Fact to mark
 * @param user_id Owner (the update is scoped to it)
 * @return MEMORY_DB_SUCCESS, or MEMORY_DB_FAILURE on bad input or a DB error
 */
int memory_db_fact_mark_explicit(int64_t fact_id, int user_id);

/**
 * @brief Record that a fact was also learned outside any conversation
 *
 * The user stated it directly ("remember", an import): forgetting what a
 * conversation taught then keeps it (memory_facts.origin_unsourced).
 *
 * @return MEMORY_DB_SUCCESS or MEMORY_DB_FAILURE
 */
int memory_db_fact_mark_unsourced(int64_t fact_id, int user_id);

/**
 * @brief Set the subject_entity_id FK on an existing fact (v47).
 *
 * Phase 0 — the extraction prompt now requires a `subject` field on every
 * fact, and the extractor resolves that text to an entity_id (creating
 * the entity if needed).  This helper writes the resulting FK back onto
 * the fact row so graph traversal can go fact → entity directly.
 *
 * @param fact_id Fact ID
 * @param user_id User ID (ownership check)
 * @param entity_id Subject entity ID (must already exist in memory_entities)
 * @return MEMORY_DB_SUCCESS, MEMORY_DB_NOT_FOUND (no such fact for user),
 *         or MEMORY_DB_FAILURE
 */
int memory_db_fact_set_subject_entity(int64_t fact_id, int user_id, int64_t entity_id);

/**
 * @brief Set (or clear) a fact's expiry timestamp (v58, C3)
 *
 * Writes memory_facts.expires_at for the given fact.  @p expires_at <= 0 stores
 * NULL (clears expiry → durable).  Scoped to (id, user_id) — CWE-639.  Used by
 * extraction when a transient dated fact is detected; not on the hot path.
 *
 * @param fact_id Fact ID
 * @param user_id Owner user ID
 * @param expires_at Unix seconds after which the fact is hidden/pruned; <=0 clears
 * @return MEMORY_DB_SUCCESS, MEMORY_DB_NOT_FOUND, or MEMORY_DB_FAILURE
 */
int memory_db_fact_set_expires_at(int64_t fact_id, int user_id, int64_t expires_at);

/**
 * @brief Link a fact to a saved note (memory→note bridge, v61).
 *
 * Sets memory_facts.note_doc_id so the fact becomes a thin "gloss" pointer to a
 * reference note in the document store.  Glosses stay semantically retrievable
 * but are exempt from paraphrase-dedup, prune, decay, and pattern-delete.  Set
 * once at note-save time; not on the hot path.  CWE-639: (id, user_id) scope.
 *
 * @param fact_id Fact ID
 * @param user_id Owner user ID
 * @param note_doc_id documents.id to point at; <=0 clears the link (NULL)
 * @return MEMORY_DB_SUCCESS, MEMORY_DB_NOT_FOUND, or MEMORY_DB_FAILURE
 */
int memory_db_fact_set_note_doc_id(int64_t fact_id, int user_id, int64_t note_doc_id);

/**
 * @brief Find the bridge gloss fact for a note (memory→note bridge, v61).
 *
 * @param user_id Owner user ID
 * @param note_doc_id documents.id the gloss points at
 * @param fact_id_out Output: gloss fact id, or 0 if none exists
 * @return MEMORY_DB_SUCCESS (even when none found) or MEMORY_DB_FAILURE
 */
int memory_db_fact_find_by_note_doc_id(int user_id, int64_t note_doc_id, int64_t *fact_id_out);

/**
 * @brief Merge a duplicate fact into the one kept
 *
 * Hides @p old_fact_id from recall, pointing at the kept fact, and in the same
 * transaction the kept fact takes the merged one's sources (its conversations,
 * or its having been learned outside any conversation), so forgetting a
 * conversation only the kept fact came from doesn't take what another
 * conversation taught; and what it stated and the values it replaced, marked
 * so that restoring it (memory_db_fact_restore) moves them back.  What it
 * closed stays on it.  Both facts must be current, and the kept fact not a
 * note's gloss.
 *
 * @param old_fact_id Fact merged away
 * @param keeper_id   Fact kept
 * @param user_id     User ID (owns both)
 * @return MEMORY_DB_SUCCESS, MEMORY_DB_NOT_FOUND (either fact missing, not the
 *         user's, or not current), or MEMORY_DB_FAILURE
 */
int memory_db_fact_merge(int64_t old_fact_id, int64_t keeper_id, int user_id);

/**
 * @brief Mark a fact as an older value a newer fact replaced (the user's
 *        number changed, they moved)
 *
 * Unlike a merge, the old fact keeps its sources and history, and its open
 * relations are closed, by the newer fact, in the same transaction: forgetting
 * the newer fact brings the old one and those relations back.  Both facts must
 * be current.
 *
 * @return MEMORY_DB_SUCCESS, MEMORY_DB_NOT_FOUND (either fact missing, not the
 *         user's, or not current), or MEMORY_DB_FAILURE
 */
int memory_db_fact_replace(int64_t old_fact_id, int64_t newer_id, int user_id);

/**
 * @brief Delete a fact
 *
 * Only for a fact nothing is superseded under (a fact just created, a note's
 * gloss): one that was would come back as current through the foreign key.
 * A user's delete is memory_db_fact_forget.
 *
 * @param fact_id Fact ID
 * @param user_id User ID (for ownership check)
 * @return MEMORY_DB_SUCCESS, MEMORY_DB_NOT_FOUND, or MEMORY_DB_FAILURE
 */
int memory_db_fact_delete(int64_t fact_id, int user_id);

/**
 * @brief Finalize the statements the memory store keeps after first use;
 *        auth_db calls it before the database closes.  Caller holds the
 *        auth_db lock.
 */
void memory_db_release_statements_locked(void);

/** How a fact was superseded (memory_facts.superseded_kind, schema v104).
 *  Recall hides both the same way; forgetting tells them apart. */
#define MEMORY_SUPERSEDED_MERGED 0   /* a duplicate merged into the one kept */
#define MEMORY_SUPERSEDED_REPLACED 1 /* an older value a newer one replaced */

/* Steps any walk along superseded_by takes.  Chains reach tens of links (a
 * fact merged into one later merged again), so only a cycle (the code before
 * superseding was guarded allowed them) reaches it; a walk that does treats
 * the chain as having no head that stays.  An imported history row deeper
 * than this is refused. */
#define MEMORY_CHAIN_DEPTH_MAX 256

/** Facts a forget reports bringing back (memory_forget_result_t). */
#define MEMORY_FORGET_RESTORED_MAX 4

/** Copies a forget names by id (memory_forget_result_t); more are counted. */
#define MEMORY_FORGET_COPY_IDS_MAX 8

/** Close facts a forget reports, nearest first (memory_forget_result_t): what
 *  one embedding band scan returns (MEMORY_BAND_NEIGHBORS_MAX). */
#define MEMORY_FORGET_NEAR_MAX 12

/** Whether @p id is among the first @p n of @p ids. */
static inline bool memory_ids_have(const int64_t *ids, int n, int64_t id) {
   for (int i = 0; ids && i < n; i++) {
      if (ids[i] == id) {
         return true;
      }
   }
   return false;
}

/** What memory_db_fact_forget did besides deleting the fact.  Nothing a
 *  failed forget did: all zero then. */
typedef struct {
   int merged; /* deleted with them, merged into another fact that went */
   int copies; /* deleted with them, in the words of another that went, merged into none that went
                */
   int64_t copy_ids[MEMORY_FORGET_COPY_IDS_MAX];     /* the first of them */
   int restored;                                     /* values they had replaced, current again */
   int64_t restored_ids[MEMORY_FORGET_RESTORED_MAX]; /* the first of them */
   int near;                                         /* close facts kept, in near_ids */
   int near_more;                                    /* close facts past those, not named */
   int64_t near_ids[MEMORY_FORGET_NEAR_MAX];         /* nearest first */
   float near_scores[MEMORY_FORGET_NEAR_MAX];        /* each one's best cosine to what went */
} memory_forget_result_t;

/**
 * @brief Forget a fact: delete it, every other fact of the user in the same
 *        words (memory_text_fold: case, spacing and a final full stop aside; a note's
 *        gloss aside), current or not, and the duplicates merged into each, at
 *        any depth (deleting the keeper alone would bring them back as
 *        current), deepest first, in one transaction.  Every fact that goes
 *        takes the facts in its own words in turn, with what was merged into
 *        them, until nothing new is found, so a fact in the words of a merged
 *        rewording goes too, whatever order the facts are reached in.  Only the same words go
 *        without asking: embeddings score a changed value (another digit,
 *        another day) above a true rewording, so closeness can't tell a copy.
 *        The relations those facts stated go with them, whatever other
 *        conversation also taught them.  What they had replaced
 *        (MEMORY_SUPERSEDED_REPLACED), and what stays under them, is settled
 *        by memory_db_fact_settle.c: an older value under a fact that stays
 *        stays under it; one whose chain went is current again (forgetting a
 *        new value is usually saying it was wrong).  A failure changes
 *        nothing.  Hold the user's extraction around it (memory_forget_fact)
 *        so a merge can't land in between.
 *
 * Each fact deleted is also kept as forgotten (memory_forgotten), so extracting
 * a conversation said before the forget doesn't learn it again.  The current
 * facts at MEMORY_FORGOTTEN_CANDIDATE cosine or closer to one of the wordings
 * that went are kept and reported in @p out, nearest first, for whoever asked
 * to judge; what goes and a note's gloss never take a place among them.
 *
 * @param out What else it did (may be NULL)
 * @return MEMORY_DB_SUCCESS, MEMORY_DB_NOT_FOUND, or MEMORY_DB_FAILURE (also
 *         when more than a few hundred facts would go: nothing deleted)
 */
int memory_db_fact_forget(int64_t fact_id, int user_id, memory_forget_result_t *out);

/**
 * @brief memory_db_fact_forget for one of several facts a caller forgets
 *        together: the facts in @p named are the caller's own, so one that
 *        goes with @p fact_id isn't counted as a copy or a merged duplicate,
 *        nor reported as close.
 *
 * @param named   The facts the caller forgets (may include @p fact_id; may be NULL)
 * @param n_named How many
 */
int memory_db_fact_forget_named(int64_t fact_id,
                                const int64_t *named,
                                int n_named,
                                int user_id,
                                memory_forget_result_t *out);

/**
 * @brief What forgetting @p ids together would do, without doing it: how many
 *        merged duplicates and copies go with them (each counted once,
 *        none of @p ids among them), how many values they replaced come back,
 *        and the first of those (the confirm a user sees)
 *
 * @param ids            The facts to forget
 * @param n              How many
 * @param user_id        Their owner
 * @param merged         Out: merged duplicates that go with them
 * @param copies         Out: other facts in their words that go with them
 * @param restored       Out: values they replaced that come back
 * @param first_restored Out: the first of those (0 for none)
 * @return MEMORY_DB_SUCCESS, MEMORY_DB_NOT_FOUND (none of @p ids is the
 *         user's), or MEMORY_DB_FAILURE (also when the set is over what one
 *         forget takes)
 */
int memory_db_fact_forget_preview(const int64_t *ids,
                                  int n,
                                  int user_id,
                                  int *merged,
                                  int *copies,
                                  int *restored,
                                  int64_t *first_restored);

/** A superseded fact and the fact it was merged into (memory_db_fact_list_superseded). */
typedef struct {
   int64_t id;
   int64_t keeper_id;
   time_t superseded_at; /* 0 when unknown (superseded before v95) */
   bool replaced;        /* replaced by a newer value (else merged as a duplicate) */
   int outside;          /* outside_kind_t of each (core/outside_kind.h) */
   int keeper_outside;
   char text[MEMORY_FACT_TEXT_MAX];
   char keeper_text[MEMORY_FACT_TEXT_MAX];
} memory_superseded_fact_t;

/**
 * @brief The user's superseded facts, newest first
 *
 * @param keeper_id   Only those merged into this fact (0: all)
 * @param text_filter Only facts whose text contains it, case aside (NULL: all)
 * @return MEMORY_DB_SUCCESS or MEMORY_DB_FAILURE
 */
int memory_db_fact_list_superseded(int user_id,
                                   int64_t keeper_id,
                                   const char *text_filter,
                                   memory_superseded_fact_t *out,
                                   int max,
                                   int *count_out);

/** What memory_db_fact_restore did. */
typedef struct {
   int reopened;    /* relations its replacement closed, open again */
   int kept_closed; /* relations it closed that stay closed */
   bool replaced;   /* it was an older value, and the newer one is current too */
} memory_restore_result_t;

/**
 * @brief Restore a superseded fact: current again, and the relations its
 *        replacement closed (memory_relations.closed_by_fact_id) reopened,
 *        unless that value, or for a one-at-a-time relation any value, is open
 *
 * A relation closed before closed_by_fact_id existed (schema v103) stays
 * closed, and so does one whose value is open again (or any value of a
 * one-at-a-time relation, or its contradiction on the same object).  A
 * restored duplicate's relations, and the sources a merge copied, stay with
 * the fact kept.
 *
 * @param out What it did (may be NULL)
 * @return MEMORY_DB_SUCCESS; MEMORY_DB_NOT_FOUND (not the user's, or not
 *         superseded); or MEMORY_DB_FAILURE
 */
int memory_db_fact_restore(int user_id, int64_t fact_id, memory_restore_result_t *out);

/**
 * @brief Find similar facts (for duplicate detection)
 *
 * Uses LIKE pattern matching on fact text.
 *
 * @param user_id User ID
 * @param fact_text Text to search for
 * @param out_facts Output: array of similar facts (id, text, confidence and outside only)
 * @param max_facts Maximum facts to return
 * @param count_out Output: number of similar facts found
 * @return MEMORY_DB_SUCCESS or MEMORY_DB_FAILURE
 */
int memory_db_fact_find_similar(int user_id,
                                const char *fact_text,
                                memory_fact_t *out_facts,
                                int max_facts,
                                int *count_out);

/**
 * @brief Find facts by normalized hash (fast duplicate detection)
 *
 * Looks up facts by their normalized text hash for O(1) exact duplicate
 * detection. Hash collisions are expected; callers should verify with
 * Jaccard similarity.
 *
 * @param user_id User ID
 * @param hash Normalized text hash from memory_normalize_and_hash()
 * @param out_facts Output: array of facts with matching hash
 * @param max_facts Maximum facts to return
 * @param count_out Output: number of facts found
 * @return MEMORY_DB_SUCCESS or MEMORY_DB_FAILURE
 */
int memory_db_fact_find_by_hash(int user_id,
                                uint32_t hash,
                                memory_fact_t *out_facts,
                                int max_facts,
                                int *count_out);

/**
 * @brief Find a live fact with exactly this text (ignoring ASCII case)
 *
 * Looked up by normalized hash, then compared as text.  Note glosses
 * (note_doc_id set) are never returned.
 *
 * @param user_id User ID
 * @param text Fact text
 * @param id_out Output: the fact's ID (0 when none)
 * @return MEMORY_DB_SUCCESS, MEMORY_DB_NOT_FOUND or MEMORY_DB_FAILURE
 */
int memory_db_fact_find_exact(int user_id, const char *text, int64_t *id_out);

/**
 * @brief Prune old merged duplicates
 *
 * Deletes duplicates merged into another fact more than the retention period
 * ago.  Older values a newer fact replaced stay: they are its history, kept
 * while it is.
 *
 * @param user_id User ID
 * @param retention_days Keep merged duplicates for this many days
 * @param count_out Output: number of facts deleted
 * @return MEMORY_DB_SUCCESS or MEMORY_DB_FAILURE
 */
int memory_db_fact_prune_superseded(int user_id, int retention_days, int *count_out);

/**
 * @brief Prune expired facts past the recoverable window (v58, C3)
 *
 * Hard-deletes facts whose expires_at passed more than @p retention_days ago —
 * the "hard phase" of fact ephemerality.  The retrieval guard already hides
 * expired facts (soft phase); this reclaims the row after the buffer.
 * @p retention_days = 0 hard-expires on the reference date (no buffer).
 * Each goes with its history (the facts merged into it and the values it
 * replaced, at any depth); nothing is brought back.
 *
 * @param user_id User ID
 * @param retention_days Keep expired facts recoverable for this many days
 * @param count_out Output: number of facts deleted
 * @return MEMORY_DB_SUCCESS or MEMORY_DB_FAILURE
 */
int memory_db_fact_prune_expired(int user_id, int retention_days, int *count_out);

/**
 * @brief Prune stale low-confidence facts
 *
 * Deletes current facts that haven't been accessed in a long time and have
 * low confidence scores, each with its history (as memory_db_fact_prune_expired).
 *
 * @param user_id User ID
 * @param stale_days Prune facts not accessed in this many days
 * @param min_confidence Only prune facts with confidence below this
 * @param count_out Output: number of facts deleted
 * @return MEMORY_DB_SUCCESS or MEMORY_DB_FAILURE
 */
int memory_db_fact_prune_stale(int user_id, int stale_days, float min_confidence, int *count_out);

/**
 * @brief Bulk-delete facts whose `fact_text` matches any of the given LIKE
 * patterns.  Used by the `dawn-admin memory cleanup-meta-facts` admin
 * command to drop interaction-event "meta-facts" (e.g. `User asked%`,
 * `User inquired%`, `User requested%`) that the May 2026 prompt fix now
 * blocks at extraction time but that pre-existing rows still carry.
 *
 * @param user_id User ID (rows scoped to this user only)
 * @param patterns SQL LIKE patterns, ESCAPE '\\' (e.g. "User asked%")
 * @param n_patterns Length of patterns array (1..64)
 * @param dry_run When true, count matches but do not delete
 * @param count_out Output: matched (dry-run) or deleted (commit) count
 * @return MEMORY_DB_SUCCESS or MEMORY_DB_FAILURE
 */
int memory_db_facts_delete_by_patterns(int user_id,
                                       const char *const *patterns,
                                       int n_patterns,
                                       bool dry_run,
                                       int *count_out);

/* =============================================================================
 * Decay and Maintenance Operations (Phase 5)
 * ============================================================================= */

/**
 * @brief Apply confidence decay to all active facts for a user
 *
 * Uses atomic SQL UPDATE with powf() — no C-side row iteration needed.
 * Decay is proportional to time since last_accessed.
 *
 * @param user_id User ID
 * @param inferred_rate Weekly decay multiplier for inferred facts
 * @param explicit_rate Weekly decay multiplier for explicit facts
 * @param inferred_floor Minimum confidence for inferred facts
 * @param explicit_floor Minimum confidence for explicit facts
 * @param count_out Output: number of rows affected
 * @return MEMORY_DB_SUCCESS or MEMORY_DB_FAILURE
 */
int memory_db_apply_fact_decay(int user_id,
                               float inferred_rate,
                               float explicit_rate,
                               float inferred_floor,
                               float explicit_floor,
                               int *count_out);

/**
 * @brief Apply confidence decay to all preferences for a user
 *
 * @param user_id User ID
 * @param pref_rate Weekly decay multiplier for preferences
 * @param pref_floor Minimum confidence for preferences
 * @param count_out Output: number of rows affected
 * @return MEMORY_DB_SUCCESS or MEMORY_DB_FAILURE
 */
int memory_db_apply_pref_decay(int user_id, float pref_rate, float pref_floor, int *count_out);

/**
 * @brief Delete current facts with confidence below threshold, each with its
 *        history (as memory_db_fact_prune_expired)
 *
 * Logs pruned facts before deletion for audit trail.
 *
 * @param user_id User ID
 * @param threshold Delete facts below this confidence
 * @param count_out Output: number of facts deleted
 * @return MEMORY_DB_SUCCESS or MEMORY_DB_FAILURE
 */
int memory_db_prune_low_confidence(int user_id, float threshold, int *count_out);

/**
 * @brief Delete summaries older than retention period
 *
 * @param user_id User ID
 * @param retention_days Delete summaries older than this
 * @param count_out Output: number of summaries deleted
 * @return MEMORY_DB_SUCCESS or MEMORY_DB_FAILURE
 */
int memory_db_prune_old_summaries(int user_id, int retention_days, int *count_out);

/**
 * @brief Get all user IDs that have memory data (facts, preferences or
 *        entities: one left only orphan entities still needs the sweep)
 *
 * @param out_ids Output: array of user IDs (caller allocates)
 * @param max_ids Maximum IDs to return
 * @param count_out Output: number of user IDs found
 * @return MEMORY_DB_SUCCESS or MEMORY_DB_FAILURE
 */
int memory_db_get_all_user_ids(int *out_ids, int max_ids, int *count_out);

/* =============================================================================
 * Date-Filtered Queries
 *
 * Variants of search/list that only return results created at or after
 * a given timestamp. Used for time_range search and fixed recent action.
 * ============================================================================= */

/**
 * @brief Search summaries by keyword with time filter
 *
 * @param user_id User ID
 * @param keywords Search terms
 * @param since_ts Only return summaries created at or after this timestamp
 * @param out_summaries Output: array of matching summaries
 * @param max_summaries Maximum to return
 * @param count_out Output: number of matches
 * @return MEMORY_DB_SUCCESS or MEMORY_DB_FAILURE
 */
int memory_db_summary_search_since(int user_id,
                                   const char *keywords,
                                   time_t since_ts,
                                   memory_summary_t *out_summaries,
                                   int max_summaries,
                                   int *count_out);

/**
 * @brief List facts within a time window with explicit sort order
 *
 * Lists facts created within [since_ts, until_ts] with an explicit sort
 * direction.  Used by the LLM 'recent' tool action
 * to support queries like "find my oldest stored memory" (sort_asc=true)
 * or "show me memories from a slice in the past" (until_ts < now).
 *
 * @param user_id   User ID
 * @param since_ts  Lower bound on created_at (inclusive).  Pass 0 for "from
 *                  the beginning of time" (no lower bound).
 * @param until_ts  Upper bound on created_at (inclusive).  Pass 0 for "until
 *                  now" — caller-supplied sentinel resolved internally to
 *                  INT64_MAX so the SAME prepared statement serves both
 *                  windowed and open-ended queries.
 * @param sort_asc  True = ORDER BY created_at ASC (oldest first); false =
 *                  DESC (newest first, the historical default).
 * @param out_facts Output array
 * @param max_facts Max rows to return (caller-supplied; tool layer clamps
 *                  to a defense-in-depth max via the 'limit' param).
 * @param count_out Output: rows returned
 * @return MEMORY_DB_SUCCESS or MEMORY_DB_FAILURE
 */
int memory_db_fact_list_window(int user_id,
                               time_t since_ts,
                               time_t until_ts,
                               bool sort_asc,
                               memory_fact_t *out_facts,
                               int max_facts,
                               int *count_out);

/**
 * @brief List summaries within a time window with explicit sort order
 *
 * Mirrors memory_db_fact_list_window — see that function for the rationale.
 */
int memory_db_summary_list_window(int user_id,
                                  time_t since_ts,
                                  time_t until_ts,
                                  bool sort_asc,
                                  memory_summary_t *out_summaries,
                                  int max_summaries,
                                  int *count_out);

/* =============================================================================
 * Preference Operations
 * ============================================================================= */

/**
 * @brief Upsert a preference (insert or update if exists)
 *
 * If a preference with the same category exists for this user,
 * it will be updated with the new value and its reinforcement_count
 * will be incremented.  Latest-source-wins on upsert.
 *
 * @param user_id User ID
 * @param category Preference category
 * @param value Preference value
 * @param confidence Confidence level
 * @param source Source ("explicit" or "inferred")
 * @param prov Provenance; NULL or conv_id==0 = no provenance
 * @return MEMORY_DB_SUCCESS or MEMORY_DB_FAILURE
 */
int memory_db_pref_upsert(int user_id,
                          const char *category,
                          const char *value,
                          float confidence,
                          const char *source,
                          const memory_provenance_t *prov);

/**
 * @brief Get a preference by category
 *
 * @param user_id User ID
 * @param category Category to look up
 * @param out_pref Output: populated preference
 * @return MEMORY_DB_SUCCESS, MEMORY_DB_NOT_FOUND, or MEMORY_DB_FAILURE
 */
int memory_db_pref_get(int user_id, const char *category, memory_preference_t *out_pref);

/**
 * @brief List all preferences for a user
 *
 * @param user_id User ID
 * @param out_prefs Output: array of preferences
 * @param max_prefs Maximum to return
 * @param offset Starting offset for pagination
 * @param count_out Output: number of preferences
 * @return MEMORY_DB_SUCCESS or MEMORY_DB_FAILURE
 */
int memory_db_pref_list(int user_id,
                        memory_preference_t *out_prefs,
                        int max_prefs,
                        int offset,
                        int *count_out);

/**
 * @brief List a user's preferences fit for the session-start block: none whose
 *        value came from a batch that read outside text
 *        (memory_preferences.outside tainted)
 *
 * The @p max_prefs most useful (stated by the user before inferred, then the
 * most reinforced, then the latest), returned in category order.
 */
int memory_db_pref_list_untainted(int user_id,
                                  memory_preference_t *out_prefs,
                                  int max_prefs,
                                  int offset,
                                  int *count_out);

/**
 * @brief Search preferences by keyword (LIKE on category and value)
 *
 * @param user_id User ID
 * @param keywords Search terms (will be wrapped in %...%)
 * @param out_prefs Output: array of matching preferences
 * @param max_prefs Maximum to return
 * @param count_out Output: number of matches
 * @return MEMORY_DB_SUCCESS or MEMORY_DB_FAILURE
 */
int memory_db_pref_search(int user_id,
                          const char *keywords,
                          memory_preference_t *out_prefs,
                          int max_prefs,
                          int *count_out);

/**
 * @brief Delete a preference
 *
 * @param user_id User ID
 * @param category Category to delete
 * @return MEMORY_DB_SUCCESS, MEMORY_DB_NOT_FOUND, or MEMORY_DB_FAILURE
 */
int memory_db_pref_delete(int user_id, const char *category);

/* =============================================================================
 * Summary Operations
 * ============================================================================= */

/**
 * @brief Create a conversation summary
 *
 * @param user_id User ID
 * @param session_id Session identifier
 * @param summary Summary text
 * @param topics Comma-separated topics
 * @param sentiment Overall sentiment
 * @param message_count Number of messages in conversation
 * @param duration_seconds Session duration
 * @param prov Provenance; NULL or conv_id==0 = no provenance
 * @param id_out Output: summary ID on success (may be NULL)
 * @return MEMORY_DB_SUCCESS or MEMORY_DB_FAILURE
 */
int memory_db_summary_create(int user_id,
                             const char *session_id,
                             const char *summary,
                             const char *topics,
                             const char *sentiment,
                             int message_count,
                             int duration_seconds,
                             const memory_provenance_t *prov,
                             int64_t *id_out);

/**
 * @brief Create a summary with an explicit created_at timestamp.
 *
 * Same semantics as memory_db_summary_create except the caller controls the
 * created_at value.  Used by extraction paths so a full reextract preserves
 * the natural temporal spread that recency-based retrieval relies on
 * (LIMIT-by-recency in semantic + keyword scans, weight_recency tiebreaks).
 *
 * @param created_at_override Unix epoch seconds. 0 = use time(NULL).
 *
 * @return MEMORY_DB_SUCCESS or MEMORY_DB_FAILURE.
 */
int memory_db_summary_create_at(int user_id,
                                const char *session_id,
                                const char *summary,
                                const char *topics,
                                const char *sentiment,
                                int message_count,
                                int duration_seconds,
                                const memory_provenance_t *prov,
                                int64_t created_at_override,
                                int64_t *id_out);

/**
 * @brief List a user's recent summaries fit for the session-start block
 *
 * Non-consolidated, newest first, and none of a batch that read outside text
 * (memory_summaries.outside tainted): the block sits in each conversation's
 * frozen prefix.
 *
 * @param user_id User ID
 * @param out_summaries Output: array of summaries
 * @param max_summaries Maximum to return
 * @param offset Starting offset for pagination
 * @param count_out Output: number of summaries
 * @return MEMORY_DB_SUCCESS or MEMORY_DB_FAILURE
 */
int memory_db_summary_list_untainted(int user_id,
                                     memory_summary_t *out_summaries,
                                     int max_summaries,
                                     int offset,
                                     int *count_out);

/**
 * @brief List recent (non-consolidated) summaries with an explicit sort order.
 *
 * Facts-only orders (there is no confidence) collapse to DEFAULT; only CREATED_ASC
 * changes the order (oldest first).
 *
 * @param sort MEMORY_SORT_DEFAULT / CREATED_DESC (both newest first) or CREATED_ASC
 * @return MEMORY_DB_SUCCESS or MEMORY_DB_FAILURE
 */
int memory_db_summary_list_sorted(int user_id,
                                  memory_list_sort_t sort,
                                  memory_summary_t *out_summaries,
                                  int max_summaries,
                                  int offset,
                                  int *count_out);

/**
 * @brief Mark a summary as consolidated
 *
 * @param summary_id Summary ID
 * @param user_id    User ID (ownership check — SQL filter, defense-in-depth)
 * @return MEMORY_DB_SUCCESS or MEMORY_DB_FAILURE
 */
int memory_db_summary_mark_consolidated(int64_t summary_id, int user_id);

/**
 * @brief Search summaries by keyword
 *
 * Searches both summary text and topics.
 *
 * @param user_id User ID
 * @param keywords Search terms
 * @param out_summaries Output: array of matching summaries
 * @param max_summaries Maximum to return
 * @param count_out Output: number of matches
 * @return MEMORY_DB_SUCCESS or MEMORY_DB_FAILURE
 */
int memory_db_summary_search(int user_id,
                             const char *keywords,
                             memory_summary_t *out_summaries,
                             int max_summaries,
                             int *count_out);

/**
 * @brief Delete a summary
 *
 * @param summary_id Summary ID
 * @param user_id User ID (for ownership check)
 * @return MEMORY_DB_SUCCESS, MEMORY_DB_NOT_FOUND, or MEMORY_DB_FAILURE
 */
int memory_db_summary_delete(int64_t summary_id, int user_id);

/* =============================================================================
 * Summary Embedding Operations (v45 — semantic summary adapter)
 * ============================================================================= */

/**
 * @brief Store an embedding vector for a summary row.
 *
 * Mirrors memory_db_fact_update_embedding.  The norm is not stored on
 * summaries — it's recomputed inside the semantic scan because the
 * per-user summary count is small enough that the saving isn't worth
 * an extra column.
 *
 * @param user_id     owning user ID (ownership filter)
 * @param summary_id  summary row ID
 * @param embedding   float vector to store
 * @param dims        vector dimensions (must be > 0)
 * @return MEMORY_DB_SUCCESS, MEMORY_DB_FAILURE
 */
int memory_db_summary_update_embedding(int user_id,
                                       int64_t summary_id,
                                       const float *embedding,
                                       int dims);

/* Default scan cap for memory_db_summary_search_semantic.  Sized so a
 * single full reextract event (which clusters every summary's created_at
 * into a narrow window) cannot drop oldest-extracted summaries outside
 * the cosine ranking pool — the original 256 cap broke specifically
 * because of this.  At 4096 × 384-float vectors per row the scan stays
 * sub-millisecond on Jetson; corpora past this size should bump
 * memory.focus_injection.summary_max_scan in config rather than the
 * compile-time default. */
#define MEMORY_SUMMARY_SEMANTIC_SCAN_CAP_DEFAULT 4096

/** The summaries a semantic search scored: for relevance measured from the
 * pool's mean (embedding_corpus_relevance). */
typedef struct {
   int scored;        /**< rows with a current-dimension embedding scored */
   double cosine_sum; /**< sum of their cosines to the query */
} memory_summary_pool_t;

/**
 * @brief Semantic top-N search over user's embedded summaries.
 *
 * Locked single-pass scan: loads each row with an embedding of matching
 * dimensions, scores it against @p query_vec by cosine similarity, and
 * keeps the top-N by score.  Caller passes the embedded query vector;
 * dimension mismatches are silently skipped (the recompute worker will
 * eventually rewrite them on a model swap).
 *
 * Designed for hybrid + keyword merging — the adapter combines this
 * output with the keyword search and re-ranks.
 *
 * @param user_id        owning user ID
 * @param query_vec      pre-computed query embedding (caller owns)
 * @param query_dims     query embedding dimensions
 * @param since_ts       lower bound on created_at (0 = no bound)
 * @param max_summaries  cap on returned summaries.  Internally clamped to
 *                       MEMORY_SUMMARY_SEMANTIC_TOPK_CAP (16) to keep the
 *                       stack-resident ranking buffer small enough for
 *                       the per-turn focus-injection path.
 * @param max_scan       cap on rows actually inspected by the scan
 *                       (defense against pathological per-user counts).
 *                       Pass 0 to use MEMORY_SUMMARY_SEMANTIC_SCAN_CAP_DEFAULT.
 * @param out_summaries  output array of memory_summary_t (caller allocates)
 * @param out_scores     output array of cosine scores aligned with out_summaries
 * @param count_out      number of returned matches
 * @param pool_out       [out] the rows actually scored and their cosine sum,
 *                       for relevance measured from the pool's mean
 *                       (embedding_corpus_relevance); may be NULL
 * @return MEMORY_DB_SUCCESS / MEMORY_DB_FAILURE
 */
int memory_db_summary_search_semantic(int user_id,
                                      const float *query_vec,
                                      int query_dims,
                                      time_t since_ts,
                                      int max_summaries,
                                      int max_scan,
                                      memory_summary_t *out_summaries,
                                      float *out_scores,
                                      int *count_out,
                                      memory_summary_pool_t *pool_out);

/**
 * @brief List summaries missing an embedding (or with stale dimensions).
 *
 * The embedding backfill's summary pass: returns the row id and summary
 * text, in id order after @p after_id (pass the last id seen to page past a
 * summary that couldn't be embedded); the caller embeds the text
 * (memory_embeddings_embed_and_store_summary).
 *
 * @param user_id        owning user ID
 * @param expected_dims  the dimensions the active engine produces
 * @param after_id       only summaries with id > after_id (0: from the start)
 * @param out_ids        output array of summary IDs (caller allocates)
 * @param out_texts      output array of summary text strings;
 *                       caller-allocated `char[max_count][MEMORY_SUMMARY_MAX]`
 * @param max_count      cap on returned rows
 * @param count_out      number of returned rows
 * @return MEMORY_DB_SUCCESS / MEMORY_DB_FAILURE
 */
int memory_db_summary_list_without_embedding(int user_id,
                                             int expected_dims,
                                             int64_t after_id,
                                             int64_t *out_ids,
                                             char (*out_texts)[MEMORY_SUMMARY_MAX],
                                             int max_count,
                                             int *count_out);

/* =============================================================================
 * Utility Operations
 * ============================================================================= */

/**
 * @brief Delete all memories for a user
 *
 * Used when a user requests to be forgotten.  Also marks every conversation of
 * the user extracted, so memory recovery doesn't learn it all again; call it
 * through memory_forget_all(), which holds the user's extraction meanwhile.
 *
 * @param user_id User ID
 * @return MEMORY_DB_SUCCESS or MEMORY_DB_FAILURE
 */
int memory_db_delete_user_memories(int user_id);

/** memory_db_delete_user_memories_ex(): the forget records stay. */
#define MEMORY_DELETE_KEEP_FORGOTTEN 0x1u
/** memory_db_delete_user_memories_ex(): conversations are not marked extracted. */
#define MEMORY_DELETE_KEEP_MARKS 0x2u

/**
 * @brief Delete all of a user's memories, keeping what @p flags names
 *
 * Every memory row of the user goes in one transaction: consolidation
 * records, relations, alias records, facts with their keyword-index rows,
 * entities (their contacts and merge proposals with them), preferences,
 * summaries; and, unless @p flags keeps them, the forget records, after which
 * every conversation of the user is marked extracted.  Other users' rows are
 * never touched.  The embedding caches are dropped.  Takes the lock.
 *
 * @param user_id User ID
 * @param flags   MEMORY_DELETE_KEEP_FORGOTTEN, MEMORY_DELETE_KEEP_MARKS (or 0:
 *                memory_db_delete_user_memories)
 * @return MEMORY_DB_SUCCESS or MEMORY_DB_FAILURE (nothing deleted)
 */
int memory_db_delete_user_memories_ex(int user_id, unsigned flags);

/**
 * @brief Get memory statistics for a user
 *
 * @param user_id User ID
 * @param out_stats Output: statistics
 * @return MEMORY_DB_SUCCESS or MEMORY_DB_FAILURE
 */
int memory_db_get_stats(int user_id, memory_stats_t *out_stats);

/* =============================================================================
 * Extraction Tracking
 * ============================================================================= */

/**
 * @brief Get last extracted message count for a conversation
 *
 * Used to track which messages have already been processed for
 * memory extraction, enabling incremental extraction.
 *
 * @param conversation_id Conversation ID
 * @param count_out Output: last extracted message count (0 if never extracted)
 * @return MEMORY_DB_SUCCESS or MEMORY_DB_FAILURE
 */
int memory_db_get_last_extracted(int64_t conversation_id, int *count_out);

/**
 * @brief Set last extracted message count and message-ID cursor for a conversation
 *
 * Atomically clears the recovery counters (`extraction_attempts = 0`,
 * `extraction_last_attempt_at = 0`) and advances `last_extracted_msg_id`
 * to the caller-supplied value (0 = leave unchanged, used on early-skip paths).
 * Pass the highest row the batch's history held, so a row saved meanwhile is
 * read next time.  In the same statement, the conversation's outside floor is
 * raised to @p outside when that is tainted and the floor isn't yet: the rows
 * the cursor passes are never read again.
 *
 * @param conversation_id Conversation ID
 * @param message_count Message count to record when @p last_msg_id is 0; an
 *        advance records the conversation's rows through @p last_msg_id
 * @param last_msg_id Highest message ID processed; 0 = do not advance cursor
 * @param outside What the rows passed read (outside_kind_t; OUTSIDE_NONE: nothing)
 * @return MEMORY_DB_SUCCESS or MEMORY_DB_FAILURE
 */
int memory_db_set_last_extracted(int64_t conversation_id,
                                 int message_count,
                                 int64_t last_msg_id,
                                 int outside);

/**
 * @brief Roll back an extraction_attempts stamp for a conversation.
 *
 * Decrements `conversations.extraction_attempts` to `MAX(0, ... - 1)` and
 * resets `extraction_last_attempt_at` to 0.  Called by the recovery /
 * reextract orchestrator when an extraction failed for a transient reason
 * (cloud unreachable, etc.) — without rollback, the attempt counter would
 * keep climbing on transient errors and shelve the conversation after
 * `max_attempts` hits even though the LLM never actually rejected the
 * request.
 *
 * @param conversation_id Conversation ID to roll back
 * @return MEMORY_DB_SUCCESS or MEMORY_DB_FAILURE
 */
int memory_db_undo_extraction_attempt(int64_t conversation_id);

/**
 * @brief Get the last-extracted message ID cursor for a conversation (v40).
 *
 * Returns the highest message.id that was included in the most recent successful
 * extraction.  0 = never extracted.  Role-agnostic (counts all message types).
 *
 * @param conversation_id Conversation ID
 * @param msg_id_out Output: last extracted message ID (0 if never extracted)
 * @return MEMORY_DB_SUCCESS or MEMORY_DB_FAILURE
 */
int memory_db_get_last_extracted_msg_id(int64_t conversation_id, int64_t *msg_id_out);

/* memory_db_facts_get_sources / memory_db_fact_get_source — see
 * memory/memory_db_provenance.h.  Phase B (May 2026) split provenance readers
 * into their own module so future relation/summary/preference variants live
 * alongside the fact variants. */

#ifdef __cplusplus
}
#endif

/* Phase 1a (May 2026) sub-headers — pulled in transitively so existing
 * callers that `#include "memory/memory_db.h"` see the full surface
 * unchanged.  Sub-headers may also be included directly when a file
 * uses only one slice (entity-graph or fact-embedding storage).
 *
 * Note: the includes deliberately sit OUTSIDE the `extern "C" { ... }` block
 * above — each sub-header carries its own `extern "C"` linkage guard, so
 * nesting them here would produce redundant (legal but noisy) extern blocks.
 *
 * `memory_db_provenance.h` is intentionally NOT in this umbrella — provenance
 * readers are an opt-in module, not part of the core memory_db surface. */
#include "memory/memory_db_embeddings.h"
#include "memory/memory_db_entities.h"

#endif /* MEMORY_DB_H */
