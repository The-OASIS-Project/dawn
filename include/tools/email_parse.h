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
 * Pure header-field utilities shared by both email backends (IMAP + Gmail):
 * RFC 2822 Date / IMAP INTERNALDATE parsing, IMAP FLAGS membership, quote-aware
 * paren matching, ENVELOPE parsing, the FETCH-response message iterator, RFC 2047
 * encoded-word decoding, and CR/LF header sanitization.  A libc-only leaf, so
 * the logic is independently unit-testable.
 */

#ifndef EMAIL_PARSE_H
#define EMAIL_PARSE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Parse an RFC 2822 Date header into a UTC epoch.
 *
 * Handles the "Thu, 13 Mar 2026 10:30:00 +0000" and day-of-week-less
 * "13 Mar 2026 10:30:00 +0000" forms.  A numeric timezone offset (`%z`) is
 * honored so the result is a true UTC instant regardless of the sender's zone,
 * as is an RFC 5322 obsolete zone name (UT, UTC, GMT, EST/EDT, CST/CDT, MST/MDT,
 * PST/PDT); with neither, the local timezone is assumed (best effort).  Returns 0 (NOT a negative
 * value, and NOT a local-epoch guess) when the string is missing or unparseable, so callers can
 * treat 0 as "unknown" rather than a bogus 1970 timestamp.
 */
time_t email_parse_rfc822_date(const char *date_str);

/**
 * Parse an IMAP INTERNALDATE ("10-Sep-2026 15:45:00 +0000") into a UTC epoch.
 * INTERNALDATE always carries a zone offset per RFC 3501.  Returns 0 on a
 * missing/unparseable value.  This is the reliable server-side receive time,
 * preferred over the free-form Date header when both are available.
 */
time_t email_parse_imap_internaldate(const char *idate);

/**
 * True iff @p iso is exactly a valid YYYY-MM-DD calendar date (the format the
 * email search `since`/`before` params use).  Requires the whole string to be
 * consumed, so trailing junk is rejected.  NULL/empty -> false.  Shared by both
 * the IMAP and Gmail search backends so an invalid date is dropped identically.
 */
bool email_parse_valid_iso_date(const char *iso);

/**
 * Append @p value to @p buf as an IMAP quoted string ("...") for safe
 * interpolation into a SEARCH command, tracking the running offset/remaining in
 * @p off / @p rem (BUF_PRINTF convention).  Control chars are dropped, `"` and
 * `\` are backslash-escaped, and — because libcurl URL-DECODES the built
 * CUSTOMREQUEST before sending — every literal `%` is escaped as `%25`.  This is
 * the sole injection defense for LLM-supplied search terms; see the CRITICAL note
 * at the definition.  NULL @p value is treated as empty.
 */
void email_imap_append_quoted(char *buf, size_t *off, size_t *rem, const char *value);

/**
 * Append ` KEY "value"` (KEY quoted via email_imap_append_quoted) to an IMAP
 * SEARCH command, or nothing when @p value is NULL/empty or reduces to empty
 * after control-char stripping (avoids KEY "" = match-all).
 */
void email_imap_append_search_key(char *buf,
                                  size_t *off,
                                  size_t *rem,
                                  const char *key,
                                  const char *value);

/**
 * Case-insensitive, whole-token test for an IMAP system flag within a FLAGS
 * group.  `flags_group` is the text of a "FLAGS (...)" list (with or without
 * the surrounding parens); `flag` is the flag name to find (e.g. "\\Seen",
 * "\\Answered").  Matches only a complete token bounded by whitespace or
 * parens, so "\\Seen" does not match "\\SeenLater".  NULL-safe (returns false).
 */
bool email_imap_flags_contains(const char *flags_group, const char *flag);

/**
 * Copy @p src to @p dst (NUL-terminated, bounded by @p dst_len) with CR and LF
 * removed, to prevent SMTP header injection via a user-supplied header value.
 * Shared by both backends' send paths.  NULL-safe.
 */
void email_sanitize_header_value(const char *src, char *dst, size_t dst_len);

/**
 * "Name" <addr> (RFC 5322 quoted display name; " and \ escaped), just the
 * address with no name, or just "Name" with no address: a name with a comma
 * ("Smith, Bob") can't split the header into two recipients, and a shown
 * sender's name can't pass for an address.  Both are already free of CR/LF
 * (email_sanitize_header_value).  Cut to fit on a whole character.
 */
void email_format_mailbox(const char *name, const char *addr, char *dst, size_t dst_len);

/**
 * A sender as shown to the user or the model (never a header): as
 * email_format_mailbox, except a name containing '@' that isn't the address
 * itself is dropped (it would pass for the sender's address), and a sender
 * with no address says "(no address)".
 */
void email_display_mailbox(const char *name, const char *addr, char *dst, size_t dst_len);

/**
 * Find the ')' matching the '(' at @p open, honoring IMAP quoted strings (so a
 * '(' , ')' or '"' inside a quoted string does not affect nesting; a backslash
 * escapes the next char inside a quote).  Returns the matching ')' or NULL if
 * @p open is not '(' or the group is unterminated.  Used to bound one message's
 * FETCH response robustly (a subject containing "* " or ")" cannot truncate it).
 */
const char *email_imap_match_paren(const char *open);

/**
 * Parse an IMAP ENVELOPE structure out of a FETCH response segment.
 *
 * Extracts the Subject (RFC 3501 field 2) and the FIRST From address (field 3:
 * name + mailbox@host).  The returned subject and from_name are the RAW envelope
 * strings — still RFC 2047-encoded if the sender encoded them — for the caller
 * to decode; from_addr is assembled plain as "mailbox@host".  A NIL field yields
 * an empty output.  A value delivered as an IMAP literal ({N}) — which libcurl's
 * custom-command path leaves out of the body; the listing inlines literals first
 * (email_imap_inline_literals) — is treated as unavailable (empty), never a
 * misparse.  Returns true if an ENVELOPE was found and parsed through the subject
 * field; false if no ENVELOPE is present OR the envelope is malformed before the
 * subject (missing '(', or an unterminated date/subject).
 *
 * @param seg          NUL-terminated FETCH response text containing "ENVELOPE (".
 * @param subject      RAW subject out (may be NULL to skip).
 * @param subject_sz   Size of the subject buffer.
 * @param from_name    RAW first-From display name out (may be NULL to skip).
 * @param from_name_sz Size of the from_name buffer.
 * @param from_addr    First-From "mailbox@host" out (may be NULL to skip).
 * @param from_addr_sz Size of the from_addr buffer.
 * @return true if parsed through the subject field, else false.
 */
bool email_parse_envelope(const char *seg,
                          char *subject,
                          size_t subject_sz,
                          char *from_name,
                          size_t from_name_sz,
                          char *from_addr,
                          size_t from_addr_sz);

/**
 * Iterate the messages in an IMAP FETCH response buffer.
 *
 * Given cursor @p p into a NUL-terminated response, locate the next
 * "* <seq> FETCH (...)" untagged message.  On success sets @p out_seg to the
 * message text (from "* "), @p out_seg_len to its length bounded to just this
 * message, and @p out_uid to its UID, and returns the pointer to resume from.
 * Returns NULL when no further message is found.
 *
 * Each message is bounded at its item-list's matching ')' (quote-aware).  When
 * that paren never closes — the ENVELOPE carried an IMAP literal ({N}) the
 * transport discarded (the listing's fallback; it inlines literals first), dropping the rest of the
 * line and jumping straight to the next "* <seq> FETCH" — it RESYNCS to that next "* " (searched
 * after the literal marker so a "* " inside an earlier quoted field can't false-match), so a
 * literal-bearing message never swallows the rest of the batch.  Every returned
 * pointer is strictly past @p p (forward progress guaranteed).
 *
 * @param p            NUL-terminated response cursor (NULL yields NULL).
 * @param out_seg      Set to the message start (may be NULL).
 * @param out_seg_len  Set to the message length (may be NULL).
 * @param out_uid      Set to the message UID (may be NULL).
 * @return Pointer to resume scanning from, or NULL when no message remains.
 */
const char *email_imap_next_fetch(const char *p,
                                  const char **out_seg,
                                  size_t *out_seg_len,
                                  uint32_t *out_uid);

/* A literal longer than this (a sender's subject or name) is inlined as "". */
#define EMAIL_IMAP_LITERAL_MAX (16 * 1024)

/**
 * @brief An IMAP reply with each literal ({N} CRLF and N octets, outside a quoted
 *        string) rewritten as a quoted string: '"' and '\' escaped, CR, LF and
 *        NUL dropped (which unfolds a folded header), so the reply's lines are
 *        its own again and a string's text can't start a line
 * @param in   The reply as the server sent it (@p len bytes)
 * @param out  Receives it, NUL-terminated (@p cap bytes; 2 * @p len + 1 always fits)
 * @return false when it can't be done whole (a literal running past @p len, or no
 *         room); a literal over EMAIL_IMAP_LITERAL_MAX becomes ""
 */
bool email_imap_inline_literals(const char *in, size_t len, char *out, size_t cap);

/**
 * @brief Select the @p wanted newest (largest) UIDs from an IMAP UID SEARCH response.
 *
 * RFC 3501/9051 give no ordering guarantee for "* SEARCH" results, and some
 * servers/proxies split a long result across several "* SEARCH" lines, so this
 * scans EVERY such line and keeps the N largest UIDs order-independently (a
 * size-N min-heap).  Zero and out-of-range values are skipped.
 *
 * @param response   NUL-terminated raw UID SEARCH response (NULL = no results).
 * @param out        Receives the selected UIDs in ASCENDING order (>= @p wanted slots).
 * @param wanted     Maximum UIDs to select (<= 0 selects none).
 * @param total_out  Receives the total number of UIDs the server matched (may be NULL).
 * @return Number of UIDs written to @p out (min(total, wanted)).
 */
int email_imap_select_newest_uids(const char *response, uint32_t *out, int wanted, int *total_out);

/**
 * @brief Format an IMAP paging cursor ("return UIDs below @p before_uid").
 *
 * Grammar: "u<before_uid>" or, when @p uidvalidity is non-zero,
 * "u<before_uid>.<uidvalidity>" so the next page can assert the mailbox's
 * UIDVALIDITY epoch hasn't changed underneath the cursor.
 *
 * @return true on success; false if @p before_uid < 2 or @p out is too small.
 */
bool email_imap_page_token_format(uint32_t before_uid,
                                  uint32_t uidvalidity,
                                  char *out,
                                  size_t out_len);

/**
 * @brief Strictly parse an IMAP paging cursor produced by email_imap_page_token_format().
 *
 * Accepts only "u" + 1-10 digits (value 2..UINT32_MAX, no leading zero), optionally
 * followed by "." + 1-10 digits (value 1..UINT32_MAX, no leading zero), with the
 * whole string consumed.  Anything else — including a Gmail page token handed to an
 * IMAP account — is rejected.
 *
 * @param uidvalidity  Receives the epoch, or 0 when the token carries none.
 * @return true when @p tok is a valid cursor.
 */
bool email_imap_page_token_parse(const char *tok, uint32_t *before_uid, uint32_t *uidvalidity);

/**
 * @brief Extract the mailbox epoch from a SELECT/EXAMINE "* OK [UIDVALIDITY n]" line.
 *
 * Anchored at the start of the line, case-insensitive, 1-10 digits, value
 * 1..UINT32_MAX.  Line anchoring alone is NOT enough to trust the value: libcurl
 * also delivers the lines inside IMAP literals (e.g. a subject containing CRLF), so
 * callers must only apply this to lines answering a SELECT/EXAMINE.
 *
 * @param line  Raw server line (need not be NUL-terminated).
 * @param len   Bytes available at @p line.
 * @return true and sets @p out when the line carries a valid UIDVALIDITY.
 */
bool email_imap_parse_uidvalidity(const char *line, size_t len, uint32_t *out);

/**
 * @brief Extract the message count from a SELECT/EXAMINE "* <n> EXISTS" line.
 *
 * Anchored at the start of the line, 1-10 digits (0 allowed: an empty mailbox),
 * followed by " EXISTS" and then end of line.  Same trust rule as
 * email_imap_parse_uidvalidity: apply only to lines answering a SELECT/EXAMINE.
 *
 * @return true and sets @p out when the line is a valid EXISTS response.
 */
bool email_imap_parse_exists(const char *line, size_t len, uint32_t *out);

/**
 * @brief Split an IMAP message id, "folder:uid" or "folder:uid.uidvalidity"
 *        (a bare uid means INBOX).
 *
 * Splits at the last colon; the ".uidvalidity" pin, when present, is after
 * it (a folder name may hold dots).  Refuses a folder too long for @p folder
 * rather than cutting it or falling back to INBOX: either would act on a
 * message in another mailbox.  The folder name itself is the caller's to
 * validate.
 *
 * @param uidvalidity The mailbox epoch the id was issued under, 0 when it
 *                    carries none (may be NULL)
 * @return true and fills @p folder and @p uid when the id is one; false when
 *         the folder doesn't fit, the uid isn't a decimal 1..UINT32_MAX, or a
 *         pin is present but isn't one ("5.", "5.0", "5.x").
 */
bool email_imap_id_parse(const char *message_id,
                         char *folder,
                         size_t folder_size,
                         uint32_t *uid,
                         uint32_t *uidvalidity);

/** A folder name's room in an IMAP URL path: every byte may become "%XX". */
#define EMAIL_IMAP_FOLDER_URL_MAX (256 * 3 + 1)

/**
 * @brief @p folder percent-encoded for an IMAP URL path, as every IMAP call
 *        addresses it (libcurl maps it to modified UTF-7 itself)
 * @return false when it doesn't fit @p out: a cut name could address another
 *         folder, so the caller must not use it (@p out is empty then)
 */
bool email_imap_url_encode_folder(const char *folder, char *out, size_t out_len);

/**
 * @brief An IMAP message id as DAWN issues it: "folder:uid.uidvalidity", or
 *        "folder:uid" when the epoch is unknown (@p uidvalidity 0)
 * @return false when it doesn't fit @p out (never a cut id)
 */
bool email_imap_id_format(const char *folder,
                          uint32_t uid,
                          uint32_t uidvalidity,
                          char *out,
                          size_t out_size);

/* The longest uid set one COPYUID occurrence may carry, and how many
 * occurrences one command's reply may hold (a MOVE may answer in pieces). */
#define EMAIL_COPYUID_SET_MAX 640
#define EMAIL_COPYUID_OCC_MAX 8

/* The COPYUID answers of one UID MOVE or UID COPY (RFC 4315 / RFC 6851). */
typedef struct {
   int count;
   bool overflow; /* more occurrences, or a longer set, than fit: don't trust any */
   struct {
      uint32_t uidvalidity; /* the destination's */
      char src[EMAIL_COPYUID_SET_MAX];
      char dst[EMAIL_COPYUID_SET_MAX];
   } occ[EMAIL_COPYUID_OCC_MAX];
} email_copyuid_t;

/**
 * @brief Recognize a COPYUID answer line: "* OK [COPYUID v src dst]..." or
 *        "<tag> OK [COPYUID v src dst]...", and add it to @p cap
 *
 * Only the line's own shape is checked here; the caller applies it only to
 * lines answering a UID MOVE or UID COPY it sent (libcurl also hands over the
 * lines inside IMAP literals, which a sender controls).  A set too long for
 * the capture, or one occurrence too many, marks @p cap overflowed.
 *
 * @return true when the line was a COPYUID answer (recorded or overflowed)
 */
bool email_imap_copyuid_line(const char *line, size_t len, email_copyuid_t *cap);

/**
 * @brief Whether a server line is untagged ("* ...") or tagged with @p tag (the
 *        command's own): the only lines answering that command
 */
bool email_imap_reply_tag_ok(const char *line, size_t len, const char *tag);

/**
 * @brief Map the UIDs a MOVE or COPY sent to where they landed
 *
 * Walks each occurrence's source and destination sets side by side without
 * expanding ranges ("a:b" either way round reads ascending; '*' and 0 are
 * refused), at most 100 terms per set.  Every source UID must be one of
 * @p sent, none twice, and the two sets of an occurrence must be the same
 * size; all occurrences must name one destination epoch.  Anything else maps
 * nothing.
 *
 * @param dest   Per @p sent index: its destination UID, 0 when it wasn't moved
 * @param dest_v The destination's UIDVALIDITY
 * @return EMAIL_COPYUID_MAPPED with @p dest filled, EMAIL_COPYUID_NONE when there
 *         was no COPYUID at all, EMAIL_COPYUID_UNTRUSTED when what came back can't
 *         be trusted (@p dest all 0)
 */
typedef enum {
   EMAIL_COPYUID_NONE = 0,
   EMAIL_COPYUID_MAPPED = 1,
   EMAIL_COPYUID_UNTRUSTED = 2,
} email_copyuid_rc_t;
email_copyuid_rc_t email_imap_copyuid_map(const email_copyuid_t *cap,
                                          const uint32_t *sent,
                                          int n,
                                          uint32_t *dest,
                                          uint32_t *dest_v);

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

#ifdef __cplusplus
}
#endif

#endif /* EMAIL_PARSE_H */
