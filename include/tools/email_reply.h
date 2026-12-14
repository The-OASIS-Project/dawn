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
 * Replies that thread (RFC 5322 section 3.6.4): what a reply carries from the
 * message it answers, the "Re:" subject and the quoted original; and the
 * outgoing message every send builds, reply or not (email_compose_message).
 * The msg-id parsing they use is in email_parse.h.  Pure; no I/O.
 */

#ifndef EMAIL_REPLY_H
#define EMAIL_REPLY_H

#include <stdbool.h>
#include <stddef.h>

#include "tools/email_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* A sender as shown: "Name <addr>" (email_display_mailbox), name and address
 * whole. */
#define EMAIL_SENDER_SHOWN_MAX 384
/* sender, "subject", date: the sender, a whole subject, a Date header and the
 * punctuation between. */
#define EMAIL_REPLY_SHOWN_MAX (EMAIL_SENDER_SHOWN_MAX + 256 + 32 + 32)

/* What a reply to a message carries, taken from the message when the reply is
 * drafted and sent with it. */
typedef struct {
   char message_id[EMAIL_ID_MAX];     /* DAWN's id of the original (to mark it answered) */
   char in_reply_to[EMAIL_MSGID_MAX]; /* the original's Message-ID; "" when it had none */
   char references[EMAIL_REFS_MAX];   /* the original's chain plus its Message-ID */
   char thread_id[EMAIL_ID_MAX];      /* Gmail threadId; "" on IMAP */
   char shown[EMAIL_REPLY_SHOWN_MAX]; /* sender, "subject", date: for the read-backs */
   char redirected_from[256];         /* the original's From when the reply goes elsewhere (its
                                       * Reply-To, or an own message's To); "" otherwise */
   char send_as[256];     /* Gmail: the send-as alias an own message went from, which the
                           * reply goes from too; "" = the account's own address */
   char send_as_name[64]; /* that alias's display name, as the message gave it */
} email_reply_ref_t;

/**
 * @brief "Re: " + @p subject, or @p subject as is when it already starts with
 *        "Re:" (any case, after leading spaces); cut on a UTF-8 boundary to fit
 * @param subject  The original's subject (NULL reads as "")
 * @param out      Receives the reply's subject; "" when @p out_size can't hold "Re:"
 * @param out_size Size of @p out
 */
void email_reply_subject(const char *subject, char *out, size_t out_size);

/**
 * @brief Fill @p ref from @p orig, the message being answered (read in full)
 *
 * In-Reply-To is the original's Message-ID; References is the original's
 * References (or In-Reply-To when it has none, as read) plus that Message-ID.
 * redirected_from is left "": the caller sets it once it knows the recipient.
 *
 * @param orig The message read (non-NULL)
 * @param date When it was sent, as shown to the user (NULL or "": left out)
 * @param ref  Receives what the reply carries (non-NULL; cleared first)
 */
void email_reply_ref_fill(const email_message_t *orig, const char *date, email_reply_ref_t *ref);

/**
 * @brief @p reply, then "On <date>, <sender> wrote:" and @p original quoted
 *        line by line ("> "), in at most @p max_len bytes
 *
 * A quote that doesn't fit is cut at a line (or UTF-8) boundary and ends with
 * "> [...]".  An original with no text (an attachment or an invitation only)
 * is not quoted: @p out is the reply alone.
 *
 * @param reply    The user's words (non-NULL)
 * @param date     When the original was sent, as shown to the user (NULL or "": left out)
 * @param sender   The original's sender as shown (NULL reads as "")
 * @param original The original's text (NULL or "": nothing quoted)
 * @param out      Receives the body; holds @p max_len + 1 bytes (non-NULL)
 * @param max_len  The longest body allowed
 * @return false (@p out is "") when @p reply itself is longer than @p max_len
 */
bool email_reply_quote(const char *reply,
                       const char *date,
                       const char *sender,
                       const char *original,
                       char *out,
                       size_t max_len);

/**
 * @brief A mailbox for a From or To header: "Name <addr>", the name quoted when
 *        it is ASCII and written as RFC 2047 encoded words (UTF-8) when it isn't,
 *        so a Chinese or accented name reaches every server and client intact
 *
 * A name too long to encode leaves just the address, never a cut one.
 *
 * @param name    The display name (NULL or "": the address alone; CR/LF already removed)
 * @param addr    The address (CR/LF already removed)
 * @param dst     Receives the mailbox
 * @param dst_len Size of @p dst
 */
void email_header_mailbox(const char *name, const char *addr, char *dst, size_t dst_len);

/* An outgoing plain-text message (with html_part, the text and its HTML as
 * multipart/alternative, both base64).  date and from are header-ready (the
 * caller sanitized them; from through email_header_mailbox); the To and Cc
 * lines are built here from rcpts, each recipient sanitized, folded between
 * addresses; the subject has CR/LF removed and is encoded here when it isn't
 * ASCII; in_reply_to and references are checked here.  A body with non-ASCII
 * text, or a line longer than SMTP carries, goes base64. */
typedef struct {
   const char *date;
   const char *from;
   const email_rcpt_t *rcpts; /* its recipients, at least one To */
   int rcpt_count;
   const char *subject;
   const char *message_id;  /* "<id@domain>", or NULL / "" for none (the server adds one) */
   const char *in_reply_to; /* NULL or "" for a new message */
   const char *references;  /* NULL or "" for a new message */
   const char *body;
   /* Also send the text as an HTML part (multipart/alternative): the Gmail API
    * rewraps plain text near 76 columns, and clients show the HTML part instead. */
   bool html_part;
} email_compose_t;

/**
 * @brief Add a recipient to @p list (@p *n of EMAIL_MAX_RECIPIENTS), unless its
 *        address is already on it (either line; case ignored) or it is empty
 * @return false when the list is full (it isn't added)
 */
bool email_rcpt_add(email_rcpt_t *list, int *n, const char *addr, const char *name, bool cc);

/**
 * @brief The recipients on one line for a read-back or a confirm: each address
 *        (with @p names, then its name in parentheses when it has one), comma
 *        separated, the Cc ones after "cc: "; CR/LF removed
 * @return false when they don't all fit @p size (none is ever cut)
 */
bool email_rcpt_list_shown(const email_rcpt_t *rcpts, int n, bool names, char *out, size_t size);

/* Room for email_rcpt_list_shown of EMAIL_MAX_RECIPIENTS recipients, with names. */
#define EMAIL_RCPT_SHOWN_MAX (EMAIL_MAX_RECIPIENTS * 340)

/**
 * @brief The RFC 5322 message: Date, From, To, Cc, Subject, Message-ID, In-Reply-To
 *        and References (when given and well-formed), MIME headers, then the body,
 *        every line ending CRLF
 * @param m The message (non-NULL; every member but message_id, in_reply_to and
 *          references non-NULL)
 * @return a malloc'd string the caller frees, or NULL when out of memory or the
 *         recipients have no To
 */
char *email_compose_message(const email_compose_t *m);

#ifdef __cplusplus
}
#endif

#endif /* EMAIL_REPLY_H */
