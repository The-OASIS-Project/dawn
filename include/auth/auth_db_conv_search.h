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
 * Finding where in a conversation something was said: its messages that
 * hold given words, and the ids its messages within a time window run over.
 */

#ifndef AUTH_DB_CONV_SEARCH_H
#define AUTH_DB_CONV_SEARCH_H

#include <stdbool.h>
#include <stdint.h>
#include <time.h>

#include "auth/auth_db.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Most words one search matches on. */
#define CONV_SEARCH_MAX_TERMS 5

/** What to look for in one conversation's messages. */
typedef struct {
   /** Lowercase (ASCII), each matched anywhere in a message. */
   const char *terms[CONV_SEARCH_MAX_TERMS];
   int n_terms;           /**< at least one */
   int64_t start_id;      /**< first message id, or 0 for the first */
   int64_t end_id;        /**< last message id, or 0 for the last */
   time_t since;          /**< earliest created_at, or 0 */
   time_t until;          /**< created_at before this, or 0 for no end */
   int limit;             /**< most messages returned */
   bool include_private;  /**< read a private conversation */
   const char *skip_tool; /**< results of this tool are left out (its own earlier reads) */
} conv_search_t;

/**
 * @brief The messages of conversation @p conv_id (@p user_id's) holding any of
 *        @p s's terms: the ones holding the most first, then the newest.
 *
 * What was said and tool results (kind IS NULL); DAWN's own context rows are
 * not.  @p callback gets id, conversation_id, role, content and created_at,
 * and stops the read by returning non-zero.
 *
 * @return AUTH_DB_SUCCESS, AUTH_DB_FORBIDDEN (not the user's), AUTH_DB_INVALID
 *         or AUTH_DB_FAILURE
 */
int conv_db_search_messages(int64_t conv_id,
                            int user_id,
                            const conv_search_t *s,
                            message_callback_t callback,
                            void *ctx);

/**
 * @brief The first and last message ids of conversation @p conv_id
 *        (@p user_id's) created in [@p since, @p until) (0: unbounded).
 *
 * @return AUTH_DB_SUCCESS (both 0 when none), AUTH_DB_FORBIDDEN or
 *         AUTH_DB_FAILURE
 */
int conv_db_ids_in_window(int64_t conv_id,
                          int user_id,
                          time_t since,
                          time_t until,
                          int64_t *first_out,
                          int64_t *last_out);

#ifdef __cplusplus
}
#endif

#endif /* AUTH_DB_CONV_SEARCH_H */
