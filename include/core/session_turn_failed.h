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
 * A turn that ended with no reply the user didn't stop: the mark on its
 * question.
 */

#ifndef SESSION_TURN_FAILED_H
#define SESSION_TURN_FAILED_H

#include <stdint.h>

#include "core/session_manager.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief The reason saved for a turn's failure
 * @param failure The running turn's session_t.turn_failure
 * @return Its CONV_FAILED_* name (static), or NULL for SESSION_TURN_FAILURE_NONE
 */
const char *session_turn_failure_reason(session_turn_failure_t failure);

/**
 * @brief Mark the running turn's question as one that got no reply
 *
 * When the turn's call ended with no reply (session_t.turn_failure), its
 * question (session_t.turn_user_msg) gets LLM_HISTORY_FAILED_KEY with the
 * reason, so the model is told at the next question.  Nothing when the turn
 * didn't fail or has no question (a refused or envelope-only turn): never
 * another message.  On the turn's thread, before it ends; takes
 * history_mutex.  Marking again is harmless (a writer that saves the question
 * later calls it for the row id).
 *
 * @return The question's row id: the caller marks it (conv_db_mark_failed(),
 *         with no lock held); 0 when it isn't saved yet or nothing was marked
 */
int64_t session_turn_mark_failed(session_t *session);

/**
 * Why the question of the ended turn's exchange being written now
 * (session_bind_created_conversation, session_turn_take_prior) got no reply
 * (CONV_FAILED_*, a static string), or NULL.  Read before its row is written;
 * the claim ends at session_stamp_claimed().
 */
const char *session_claimed_question_failed(session_t *session);

#ifdef __cplusplus
}
#endif

#endif /* SESSION_TURN_FAILED_H */
