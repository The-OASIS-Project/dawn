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
 * A messaging turn that ended with no reply: a failed one marks its question
 * and tells the sender, in words that never invite repeating something that
 * may already have happened.
 */

#define MESSAGING_ENGINE_INTERNAL_ALLOWED

#include "auth/auth_db_messages.h"
#include "core/session_turn_failed.h"
#include "logging.h"
#include "messaging/messaging_engine_internal.h"

/* What the sender is told when the turn failed. */
static const char *failure_text(session_turn_failure_t failure, bool tools_ran) {
   if (tools_ran) {
      return "Sorry, something went wrong before I could reply. Some steps may already have "
             "run, so check before asking again.";
   }
   switch (failure) {
      case SESSION_TURN_FAILURE_UNAVAILABLE:
         return "Sorry, I couldn't reach the model to answer that. Please try again in a "
                "moment.";
      case SESSION_TURN_FAILURE_ERROR:
         return "Sorry, the request failed and I couldn't answer that.";
      case SESSION_TURN_FAILURE_NO_REPLY:
      default: /* never SESSION_TURN_FAILURE_NONE: the caller tells only a failure */
         return "Sorry, I ended up without an answer to that.";
   }
}

const char *messaging_noreply_record(session_t *session,
                                     const inbound_item_t *item,
                                     int64_t conv_id,
                                     bool tools_ran,
                                     bool code_ran) {
   const session_turn_failure_t failure = session->turn_failure;
   const char *text = NULL;
   if (failure != SESSION_TURN_FAILURE_NONE) {
      if (item->kind == INBOUND_CODE) {
         /* The approved action already ran (or didn't): its outcome is the
          * answer, and asking again must not look like the way forward. */
         text = engine_reply_code_outcome(code_ran);
      } else {
         /* The thinking of a wordless ending: the tool loop's stash, read on
          * this thread after dispatch. */
         const char *reasoning = failure == SESSION_TURN_FAILURE_NO_REPLY
                                     ? session->final_answer.reasoning_json
                                     : NULL;
         const char *reason = session_turn_failure_reason(failure);
         const int64_t row = session_turn_mark_failed(session);
         if (row > 0 &&
             conv_db_mark_failed(row, item->ref.user_id, reason, reasoning) != AUTH_DB_SUCCESS) {
            OLOG_WARNING("messaging: could not mark question %lld of conv %lld as unanswered",
                         (long long)row, (long long)conv_id);
         }
         text = failure_text(failure, tools_ran);
      }
      /* An exchange, as a reply is: the SMS window slides, so the retry the
       * text invites still reaches the model without the wake word. */
      touch_channel_last_used(item->ref.channel_id);
   }
   /* The viewer hasn't seen the question at all: tell it the conversation
    * changed, whether or not the mark was saved. */
   if (conv_id > 0) {
      webui_broadcast_conversation_messages_appended(item->ref.user_id, conv_id);
   }
   return text;
}

void messaging_noreply_tell(const inbound_item_t *item, const char *refusal, const char *failure) {
   const char *text = refusal && refusal[0] ? refusal : failure;
   const messaging_driver_t *drv = text ? find_driver(item->provider) : NULL;
   if (drv && drv->send_text) {
      char address_json[MESSAGING_ADDRESS_JSON_BUF_SIZE];
      build_address_json_for(item->provider, item->provider_address, address_json,
                             sizeof(address_json));
      (void)messaging_deliver(drv, item->ref.user_id, item->provider_address, address_json, text);
   }
   engine_send_reply_code(item);
}
