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
 * Which conversations a user may open by a link: theirs, existing and not
 * private, with their titles; and which messages are shown rows of a
 * conversation.  One read for a whole set, under one hold of the lock.
 */

#ifndef AUTH_DB_CONV_REFS_H
#define AUTH_DB_CONV_REFS_H

#include <stdbool.h>
#include <stdint.h>

#include "auth/auth_db.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Which of @p n conversations @p user_id may open (the user's, existing,
 *        not private), with their titles; and, for each pair with a message id,
 *        whether that message is a shown row of its conversation
 *
 * @param user_id   The user (<= 0: none may be opened, nothing is read)
 * @param n         Entries in every array
 * @param conv_ids  Conversation ids
 * @param msg_ids   Message ids beside @p conv_ids (<= 0 for none), or NULL to
 *                  check no messages
 * @param conv_ok   Out: whether each conversation may be opened
 * @param titles    Out: each openable conversation's title ("" otherwise)
 * @param msg_ok    Out: whether each message is a shown row of its
 *                  conversation; NULL when @p msg_ids is
 * @locks the auth_db lock, once
 * @return AUTH_DB_SUCCESS, or AUTH_DB_FAILURE with every output false
 */
int conv_db_refs_lookup(int user_id,
                        int n,
                        const int64_t *conv_ids,
                        const int64_t *msg_ids,
                        bool *conv_ok,
                        char (*titles)[CONV_TITLE_MAX],
                        bool *msg_ok);

#ifdef __cplusplus
}
#endif

#endif /* AUTH_DB_CONV_REFS_H */
