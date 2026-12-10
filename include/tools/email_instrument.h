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
 * Email IMAP login instrumentation + guarded circuit breaker.
 *
 * This is diagnostic scaffolding that answers the "test-connection succeeds but
 * search gets Login denied" mystery on HostGator shared hosting: it captures the
 * server's actual tagged rejection text on CURLE_LOGIN_DENIED, counts on-wire
 * logins per account (ground truth — a reused connection skips LOGIN), and adds
 * a cPHulk-safe single retry that fires ONLY for capacity/temporary rejections.
 *
 * Thread-safety: the per-account counter/breaker store is guarded by an internal
 * leaf mutex (no other lock is acquired while it is held, and no I/O or sleep
 * happens under it). The per-op ctx is owned by one op on one handle and needs
 * no lock.
 */

#ifndef EMAIL_INSTRUMENT_H
#define EMAIL_INSTRUMENT_H

#include <curl/curl.h>
#include <stdbool.h>
#include <stdint.h>

#include "core/curl_buffer.h"
#include "tools/email_parse.h" /* email_copyuid_t */

/**
 * Per-operation debug-capture context. Stack-allocate one per email op and wire
 * it to the handle with email_instrument_attach() before the first perform; it
 * must outlive every curl_easy_perform() on that op's handle (including the
 * batch FETCH), so fold it with email_instrument_op_done() only at op end.
 */
typedef struct {
   char last_reject[256]; /* most recent tagged "NO"/"BAD"/"BYE" server line, sanitized + trimmed */
   int login_seen;        /* on-wire LOGIN/AUTHENTICATE commands sent (ground-truth login count) */
   /* SELECT/EXAMINE commands sent.  libcurl sends one only after the login succeeded,
    * so a login-denied perform that sent one was refused at the folder
    * (email_imap_select_failed). */
   int select_seen;
   int retries; /* guarded retries taken this op (each adds one extra on-wire login) */
   /* Mailbox epoch from the SELECT/EXAMINE response's "* OK [UIDVALIDITY n]" (0 =
    * not seen).  LOAD-BEARING for IMAP paging, not just diagnostics: the paging
    * cursor pins this epoch (email_client.c), so the capture must stay attached
    * to every IMAP op that pages. */
   uint32_t uidvalidity;
   /* Message count from the same SELECT response's "* <n> EXISTS" (also required by
    * RFC 3501).  Load-bearing too: IMAP searches run in sequence-number windows
    * counted down from it, so no single SEARCH reply outgrows libcurl's line limit. */
   uint32_t exists;
   bool exists_seen; /* 0 is a valid count (empty mailbox), so presence is tracked apart */
   /* The last command sent was SELECT/EXAMINE (the capture window).  Each SELECT sent
    * resets uidvalidity and exists, so an op that selects several mailboxes reads
    * each one's own; libcurl sends no SELECT for the mailbox already selected, and the
    * values captured for it then still apply. */
   bool in_select;
   /* The last command sent was LOGOUT: its "* BYE" is expected and isn't kept in
    * last_reject, where it would hide the refusal that came before it. */
   bool in_logout;
   /* The last command sent was UID MOVE or UID COPY: its answers may carry COPYUID,
    * recorded into copyuid when the op set it (NULL: not wanted).  Same trust rule
    * as in_select: only lines answering that command count. */
   bool in_copymove;
   char copymove_tag[16]; /* that command's tag: only its tagged reply, or untagged lines */
   email_copyuid_t *copyuid;
   /* While set: every line answering a UID FETCH, as the server sent it (literals'
    * octets included, which libcurl doesn't write to the body), appended here;
    * bounded by the buffer's own cap (truncated then).  NULL: not wanted. */
   curl_buffer_t *capture;
   bool in_fetch; /* the last command sent was UID FETCH */
} email_instrument_ctx_t;

/**
 * @brief Turn on VERBOSE + a private DEBUGFUNCTION so server rejections and
 *        on-wire logins are captured into @p ctx.
 *
 * Call right after create_imap_handle()/create_smtp_handle() and before the
 * first perform. A private DEBUGFUNCTION replaces curl's stderr debug handler,
 * so this adds no log spew. The callback never logs or stores outbound command
 * text (which contains the password), only counts the login verb.
 */
void email_instrument_attach(CURL *curl, email_instrument_ctx_t *ctx);

/**
 * @brief Perform an auth-bearing, READ-ONLY IMAP op with the guarded breaker.
 *
 * On CURLE_LOGIN_DENIED: logs the captured rejection + account at WARNING,
 * classifies it, and permits at most ONE guarded retry (2-4 s jitter) — only
 * when the rejection is affirmatively capacity/temporary-shaped AND the
 * account's cooldown has elapsed. Credential-shaped and unclassified rejections
 * are never retried (cPHulk-safe: a wrong password or a lockout must not be
 * hammered). Any other CURLcode is returned unchanged with no side effects.
 *
 * Use ONLY for the first (auth-bearing) perform of a read-only IMAP op. SMTP and
 * mutating ops (COPY/STORE/EXPUNGE) must NOT call this — use
 * email_instrument_note_denied() for their diagnosis instead.
 *
 * @return the final CURLcode (of the retry if one was taken, else the original).
 */
CURLcode email_instrument_perform(CURL *curl,
                                  email_instrument_ctx_t *ctx,
                                  const char *account,
                                  const char *op);

/**
 * @brief Fold this op's on-wire login count into the per-account totals and,
 *        for the first op of an account or an op that logged in more than once
 *        (intra-op reuse not happening), emit one INFO summary line.
 *
 * Healthy single-login ops stay silent to keep normal operation quiet.
 */
void email_instrument_op_done(const char *account,
                              const char *op,
                              CURL *curl,
                              const email_instrument_ctx_t *ctx);

/**
 * @brief Log a captured login rejection for a NON-retried path (SMTP send,
 *        test-connection). Bumps the denial counter; no retry, no cooldown.
 */
void email_instrument_note_denied(const char *account,
                                  const email_instrument_ctx_t *ctx,
                                  const char *op);

/**
 * @brief Whether @p account on @p server (its IMAP URL) has refused STATUS in
 *        the last 24 hours (so a listing skips it: a refused command costs the
 *        connection, and a second login)
 */
bool email_instrument_status_refused(const char *server, const char *account);

/** Remember that @p account on @p server refused STATUS, for 24 hours; logged once. */
void email_instrument_note_status_refused(const char *server, const char *account);

#endif /* EMAIL_INSTRUMENT_H */
