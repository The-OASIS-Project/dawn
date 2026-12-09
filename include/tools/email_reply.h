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
 * Replies that thread (RFC 5322 section 3.6.4): msg-id checks, the References
 * chain, the "Re:" subject, the quoted original, and the outgoing message's
 * header block both send paths build.  Pure; no I/O.
 */

#ifndef EMAIL_REPLY_H
#define EMAIL_REPLY_H

#include <stdbool.h>
#include <stddef.h>

#include "tools/email_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* What a reply to a message carries, taken from the message when the reply is
 * drafted and sent with it. */
typedef struct {
   char message_id[192];              /* DAWN's id of the original (to mark it answered) */
   char in_reply_to[EMAIL_MSGID_MAX]; /* the original's Message-ID; "" when it had none */
   char references[EMAIL_REFS_MAX];   /* the original's chain plus its Message-ID */
   char thread_id[192];               /* Gmail threadId; "" on IMAP */
   char shown[704];                   /* sender, "subject", date: for the read-backs */
} email_reply_ref_t;

/**
 * @brief The first well-formed msg-id in @p src, "<...>" brackets included
 *
 * A msg-id here is '<', 1 to EMAIL_MSGID_MAX - 3 printable ASCII characters
 * other than '<' and '>', then '>': no space, control or 8-bit byte, so one
 * can never end a header line or start another.  Anything else in @p src
 * (comments, folding, junk) is skipped.
 *
 * @return true with @p out set, or false with @p out ""
 */
bool email_msgid_first(const char *src, char *out, size_t out_size);

/**
 * @brief The well-formed msg-ids of @p src, then @p append, as one References
 *        value: space-separated, at most @p out_size - 1 bytes
 *
 * Malformed tokens are dropped, and @p append is not added again when it is
 * already the last id.  When the ids don't all fit, the first (the thread's
 * root) and as many of the newest as fit are kept, oldest of those first.
 * @p out_size is capped at EMAIL_REFS_MAX so the header stays one line.
 */
void email_msgid_list(const char *src, const char *append, char *out, size_t out_size);

/**
 * @brief A read message's own chain into @p out (EMAIL_REFS_MAX bytes): the ids
 *        of its References header, or when that has none the first id of its
 *        In-Reply-To (RFC 5322 section 3.6.4); either may be NULL
 */
void email_reply_chain(const char *references, const char *in_reply_to, char *out, size_t out_size);

/**
 * @brief "Re: " + @p subject, or @p subject as is when it already starts with
 *        "Re:" (any case, after leading spaces); cut on a UTF-8 boundary to fit
 */
void email_reply_subject(const char *subject, char *out, size_t out_size);

/**
 * @brief Fill @p ref from @p orig, the message being answered (read in full)
 *
 * In-Reply-To is the original's Message-ID; References is the original's
 * References (or In-Reply-To when it has none, as read) plus that Message-ID.
 */
void email_reply_ref_fill(const email_message_t *orig, email_reply_ref_t *ref);

/**
 * @brief @p reply, then "On <date>, <sender> wrote:" and @p original quoted
 *        line by line ("> "), in at most @p max_len bytes
 *
 * A quote that doesn't fit is cut at a line (or UTF-8) boundary and ends with
 * "> [...]".  @p out must hold @p max_len + 1 bytes.
 *
 * @return false (out is "") when @p reply itself is longer
 *         than @p max_len
 */
bool email_reply_quote(const char *reply,
                       const char *date,
                       const char *sender,
                       const char *original,
                       char *out,
                       size_t max_len);

/* An outgoing plain-text message.  date/from/to/subject are header-ready
 * (the caller sanitized them); in_reply_to and references are checked here. */
typedef struct {
   const char *date;
   const char *from;
   const char *to;
   const char *subject;
   const char *in_reply_to; /* NULL or "" for a new message */
   const char *references;  /* NULL or "" for a new message */
   const char *body;
} email_compose_t;

/**
 * @brief The RFC 5322 message: Date, From, To, Subject, In-Reply-To and
 *        References (when given and well-formed), MIME headers, then the body
 * @return a malloc'd string the caller frees, or NULL when out of memory
 */
char *email_compose_message(const email_compose_t *m);

#ifdef __cplusplus
}
#endif

#endif /* EMAIL_REPLY_H */
