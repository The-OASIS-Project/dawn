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
 * question (session_turn_failed.h).
 */

#include "core/session_turn_failed.h"

#include <json-c/json.h>
#include <pthread.h>

#include "auth/auth_db_messages.h"
#include "llm/llm_history_kind.h"

const char *session_turn_failure_reason(session_turn_failure_t failure) {
   switch (failure) {
      case SESSION_TURN_FAILURE_UNAVAILABLE:
         return CONV_FAILED_UNAVAILABLE;
      case SESSION_TURN_FAILURE_ERROR:
         return CONV_FAILED_ERROR;
      case SESSION_TURN_FAILURE_NO_REPLY:
         return CONV_FAILED_NO_REPLY;
      case SESSION_TURN_FAILURE_NONE:
      default:
         return NULL;
   }
}

int64_t session_turn_mark_failed(session_t *session) {
   const char *reason = session ? session_turn_failure_reason(session->turn_failure) : NULL;
   if (!reason) {
      return 0;
   }
   int64_t row = 0;
   pthread_mutex_lock(&session->history_mutex);
   struct json_object *question = session->turn_user_msg;
   if (question) {
      json_object_object_add(question, LLM_HISTORY_FAILED_KEY, json_object_new_string(reason));
      struct json_object *id = NULL;
      if (json_object_object_get_ex(question, "id", &id)) {
         row = json_object_get_int64(id);
      }
   }
   pthread_mutex_unlock(&session->history_mutex);
   return row;
}

const char *session_claimed_question_failed(session_t *session) {
   if (!session) {
      return NULL;
   }
   pthread_mutex_lock(&session->history_mutex);
   const char *reason = llm_history_failed_reason(session->claimed_user_msg);
   pthread_mutex_unlock(&session->history_mutex);
   return reason;
}
