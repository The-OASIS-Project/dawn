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
 * What a user forgot, as an extraction of a batch said before the forget sees
 * it (memory_forgotten, written by memory_db_fact_forget).  Extraction runs as
 * usual; then the consolidator checks what it returned against the forgotten
 * facts: the same words are never stored (memory_forgotten_names), and those
 * close to one (memory_forgotten_near) are shown to the model with it.  Not
 * listed in the extraction prompt: a list there made the model drop what else
 * the conversation said about the same people and topics.
 */

#ifndef MEMORY_FORGOTTEN_H
#define MEMORY_FORGOTTEN_H

#include <stdbool.h>
#include <stdint.h>

#include "memory/memory_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Cosine at or above which a returned fact is close to a forgotten one
 * (bge-small: a fact re-extracted from its own conversation scores 0.76 at its
 * 5th percentile).  Without embeddings every returned fact is close.
 */
#define MEMORY_FORGOTTEN_CANDIDATE 0.70f

/**
 * Cosine at or above which a live fact still says a forgotten one (a copy kept
 * while another was deleted), so it isn't checked.  High on purpose: a changed
 * value scores up to 0.911 against the old one ("favorite animal is a cat" /
 * "... dog", bge-small), a copy with an added clause 0.979.
 */
#define MEMORY_FORGOTTEN_STILL_KNOWN 0.96f

typedef struct {
   int64_t id;
   int64_t forget_msg_id; /* the newest row id when it was forgotten */
   char text[MEMORY_FACT_TEXT_MAX];
   bool embedded;    /* tried (embedding NULL: couldn't be) */
   bool asked;       /* close to a fact this batch returned (memory_forgotten_near) */
   bool known;       /* a live fact still says it (another copy kept) */
   float *embedding; /* made on the first check that needs it */
   int dims;
   float norm;
} memory_forgotten_t;

typedef struct {
   memory_forgotten_t *items; /* every one the batch is checked against (heap) */
   int user_id;               /* whose (memory_forgotten_load) */
   int count;
} memory_forgotten_list_t;

/**
 * @brief The user's forgotten facts a batch starting at row id @p first_id
 *        was said before
 *
 * Those forgotten after the batch began: one forgotten before it is the user
 * saying it again.  @p first_id 0 (a history without row ids): the batch is
 * @p conversation_id's rows not extracted yet, or with no conversation (a
 * history never saved), those forgotten since @p since (epoch s; 0: none).
 *
 * @param out Filled, the latest forget first (by forget_msg_id; count 0 when
 *            none); release with memory_forgotten_free
 * @return MEMORY_DB_SUCCESS or MEMORY_DB_FAILURE (out empty)
 */
int memory_forgotten_load(int user_id,
                          int64_t conversation_id,
                          int64_t first_id,
                          int64_t since,
                          memory_forgotten_list_t *out);

/** Release what memory_forgotten_load and memory_forgotten_prepare allocated. */
void memory_forgotten_free(memory_forgotten_list_t *list);

/** Whether @p text is, word for word (case and spacing aside), one of @p list's
 *  forgotten facts. */
bool memory_forgotten_names(const memory_forgotten_list_t *list, const char *text);

/**
 * @brief Make @p list ready for memory_forgotten_near: each forgotten fact
 *        embedded once, and one a live fact still says (another copy kept,
 *        at MEMORY_FORGOTTEN_STILL_KNOWN) set aside as still known
 */
void memory_forgotten_prepare(memory_forgotten_list_t *list);

/**
 * @brief Whether @p text is close to a forgotten fact not still known: at
 *        MEMORY_FORGOTTEN_CANDIDATE cosine, or any one without embeddings.
 *        Marks those it is close to as asked about.
 */
bool memory_forgotten_near(memory_forgotten_list_t *list, const char *text);

/**
 * @brief A voice session's conversation @p conv_id was just saved: the user's
 *        forgets since it began (@p since, epoch s) were made after what it
 *        says, so they move past its rows and its extraction is checked
 *        against them (wherever the forget was made)
 */
void memory_forgotten_saved(int user_id, int64_t since, int64_t conv_id);

/** Age (seconds) before memory_forgotten_sweep may take a record: a voice
 *  session that saves later may still move it past its rows. */
#define MEMORY_FORGOTTEN_SWEEP_AGE_SEC 86400

/**
 * @brief Remove the records no extraction reads any more: made before
 *        @p older_than (epoch s), and none of their user's messages is from
 *        before the forget (those conversations deleted).  Run with memory
 *        recovery's pass (so not when recovery is off).
 * @return How many were removed
 */
int memory_forgotten_sweep(int64_t older_than);

#ifdef __cplusplus
}
#endif

#endif /* MEMORY_FORGOTTEN_H */
