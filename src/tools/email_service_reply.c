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
 * A reply drafted from the message it answers: who it goes to, its subject,
 * its threading and the quoted original.
 */

#include <sodium.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include "core/user_tz.h"
#include "tools/email_parse.h"
#include "tools/email_reply.h"
#include "tools/email_service.h"
#include "tools/email_service_internal.h"
#include "tools/gmail_client.h"
#include "tools/oauth_client.h"

/* When @p orig was sent, on the user's clock (as the listings show it), into
 * @p out; the Date header as sent when it can't be read as a time. */
static void sent_when(int user_id, const email_message_t *orig, char *out, size_t out_size) {
   time_t t = email_parse_rfc822_date(orig->date_str);
   if (t <= 0)
      t = orig->internal_date;
   if (t > 0) {
      struct tm tm;
      tz_local(user_tz(user_id), t, &tm);
      if (strftime(out, out_size, "%a, %d %b %Y %H:%M", &tm) > 0)
         return;
   }
   snprintf(out, out_size, "%s", orig->date_str);
}

/* Who a reply goes to by default.  A message the account sent itself (from its
 * Sent folder: "follow up on what I sent Bob") goes to its To recipients, as a
 * mail client's reply does, not back to the account; any other to its
 * Reply-To, else its From.  Its own: in Gmail's Sent (from any send-as alias),
 * or from the account's address. */
static void default_recipient(const email_message_t *orig,
                              const char *own_addr,
                              email_reply_prep_t *out) {
   const bool own = orig->sent || (own_addr[0] && strcasecmp(orig->from_addr, own_addr) == 0);
   out->rcpt_count = 0;
   if (own) {
      /* Everyone it went to but the account itself (its address, or the alias it
       * went from), as a mail client's reply does; only them when no one else. */
      for (int pass = 0; pass < 2 && out->rcpt_count == 0; pass++) {
         for (int i = 0; i < orig->to_count; i++) {
            const char *a = orig->to_list[i].addr;
            const bool self = strcasecmp(a, own_addr) == 0 || strcasecmp(a, orig->from_addr) == 0;
            if (pass == 0 && self)
               continue;
            if (!email_rcpt_add(out->rcpts, &out->rcpt_count, a, orig->to_list[i].name, false))
               out->rcpts_over = true;
         }
      }
      if (orig->to_total > orig->to_count)
         out->rcpts_over = true; /* more than were read */
   } else if (orig->reply_to.addr[0]) {
      email_rcpt_add(out->rcpts, &out->rcpt_count, orig->reply_to.addr, orig->reply_to.name, false);
   } else {
      email_rcpt_add(out->rcpts, &out->rcpt_count, orig->from_addr, orig->from_name, false);
   }
   /* Going anywhere but the From is said in the read-backs: a Reply-To, or the
    * To of a message "from" the account (which a forged From also is).  Not for
    * one in Gmail's Sent: its sender is the user, and no outsider can put it there. */
   for (int i = 0; !orig->sent && i < out->rcpt_count; i++) {
      if (strcasecmp(out->rcpts[i].mbox.addr, orig->from_addr) != 0) {
         snprintf(out->ref.redirected_from, sizeof(out->ref.redirected_from), "%s",
                  orig->from_addr);
         break;
      }
   }
}

/* Whether the Gmail account @p account_name will send as @p alias. */
static bool gmail_alias_ok(int user_id, const char *account_name, const char *alias) {
   email_account_t acct;
   if (email_svc_resolve(user_id, account_name, NULL, &acct) != EMAIL_RC_OK)
      return false;
   bool ok = false;
   char token[OAUTH_TOKEN_BUF_SIZE];
   if (email_svc_is_gmail_api(&acct) &&
       email_svc_gmail_token(&acct, token, sizeof(token), NULL) == 0)
      ok = gmail_send_as_verified(token, alias);
   sodium_memzero(token, sizeof(token));
   sodium_memzero(&acct, sizeof(acct));
   return ok;
}

int email_service_prepare_reply(int user_id,
                                const char *account_name,
                                const char *message_id,
                                const char *body,
                                bool quote,
                                email_reply_prep_t *out,
                                email_err_t *err) {
   email_err_t err_local;
   if (!err)
      err = &err_local;
   *err = EMAIL_ERR_FAILED;
   memset(out, 0, sizeof(*out));
   /* The sending account, by name: its address tells its own mail apart. */
   if (!account_name || !account_name[0]) {
      *err = EMAIL_ERR_NO_ACCOUNT;
      return EMAIL_RC_FAILURE;
   }

   /* The account's own address, to tell its sent mail from mail it received. */
   char own_addr[128] = "";
   email_account_t acct;
   const int find_rc = email_svc_resolve(user_id, account_name, NULL, &acct);
   if (find_rc != EMAIL_RC_OK) {
      *err = email_svc_account_err(find_rc);
      return find_rc;
   }
   snprintf(own_addr, sizeof(own_addr), "%s", acct.username);
   sodium_memzero(&acct, sizeof(acct));

   const email_read_opts_t opts = { .fetch_bytes = EMAIL_READ_FETCH_TOOL,
                                    .max_text_chars = EMAIL_MAX_SEND_BODY_LEN,
                                    .text_as_shown = true,
                                    .mark = EMAIL_MARK_READ };
   email_message_t orig = { 0 };
   const int rc = email_service_read(user_id, account_name, message_id, &opts, &orig, NULL, err);
   if (rc != EMAIL_RC_OK)
      return rc;

   char when[sizeof(orig.date_str)];
   sent_when(user_id, &orig, when, sizeof(when));
   email_reply_ref_fill(&orig, when, &out->ref);
   default_recipient(&orig, own_addr, out);
   /* Mail the account sent from a send-as alias is answered from that alias, as
    * Gmail does: the conversation keeps the identity it started with.  Only one
    * Gmail will send as (else it'd quietly send from another address than the
    * read-back names); its From then isn't someone the reply passes over. */
   if (orig.sent && orig.from_addr[0] && strcasecmp(orig.from_addr, own_addr) != 0 &&
       gmail_alias_ok(user_id, account_name, orig.from_addr)) {
      snprintf(out->ref.send_as, sizeof(out->ref.send_as), "%s", orig.from_addr);
      snprintf(out->ref.send_as_name, sizeof(out->ref.send_as_name), "%s", orig.from_name);
      out->ref.redirected_from[0] = '\0';
   }
   /* The subject as sent, joiners and selectors kept: "Re: ❤️ thanks", not a
    * changed heart, and the match Gmail threads on. */
   email_reply_subject(orig.subject_whole[0] ? orig.subject_whole : orig.subject, out->subject,
                       sizeof(out->subject));
   if (quote) {
      char sender[EMAIL_SENDER_SHOWN_MAX];
      email_display_mailbox(orig.from_name, orig.from_addr, sender, sizeof(sender));
      email_reply_quote(body, when, sender, orig.body, out->body, EMAIL_MAX_SEND_BODY_LEN);
      out->quoted = strcmp(out->body, body) != 0;
   } else {
      snprintf(out->body, sizeof(out->body), "%s", body);
   }
   email_message_free(&orig);
   *err = EMAIL_ERR_NONE;
   return EMAIL_RC_OK;
}
