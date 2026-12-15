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
 * Links to the user's own conversations in a reply:
 * [words](conversation:ID) or [words](conversation:ID#MSG).
 *
 * Every text a model writes is checked when it is saved, a reply and what it
 * says before a tool call alike (conv_refs_vet, from the finaliser): a link
 * the turn's user may not open becomes its words, so the saved text holds only
 * links to the user's own, existing, non-private conversations.  A reply that
 * is spoken or sent to a messaging channel keeps none.  Nothing is stored
 * beside the text: when a row is sent, its links are read again and checked
 * again (conv_refs_derive), giving the client the list it may offer as "open
 * conversation" controls, each with its link's words and its conversation's
 * current title.
 *
 * conv_refs.c is the parse and rewrite (no database); conv_refs_check.c reads
 * the database.
 */

#ifndef CONV_REFS_H
#define CONV_REFS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct json_object;

/* What a link's target starts with, after its "]": the gate every reply
 * passes for nothing when it holds none. */
#define CONV_REFS_GATE "](conversation:"

/* Distinct (conversation, message) links one reply may keep: a reply is about
 * a few past conversations, and each costs a row of controls on the client.
 * Past this, a link becomes its words. */
#define CONV_REFS_MAX 8

/* Longest link words, in bytes: a few words in prose.  Bounds the scan back
 * from a "](" to its "[", and the words a client is sent as the label of the
 * link's entry: the same cap, so words a link was parsed with are never cut. */
#define CONV_REFS_WORDS_MAX 200

/* A cleaned words buffer: the words, the "..." of a cut one and the NUL. */
#define CONV_REFS_WORDS_SIZE (CONV_REFS_WORDS_MAX + 4)

/* Longest id, in digits: every int64 of up to 18 digits fits without overflow. */
#define CONV_REFS_ID_DIGITS_MAX 18

/* Longest title sent with a link, in bytes before "...": a label, not text. */
#define CONV_REFS_TITLE_MAX 120

/* A cleaned title's buffer: the title, the "..." of a cut one and the NUL. */
#define CONV_REFS_LABEL_SIZE (CONV_REFS_TITLE_MAX + 4)

/** One well-formed link, by byte offsets into the text it was found in. */
typedef struct {
   size_t start;     /**< its "[" */
   size_t words;     /**< its words (start + 1) */
   size_t words_len; /**< bytes of words */
   size_t msg_at;    /**< its "#", 0 when it names no message */
   size_t end;       /**< one past its ")" */
   int64_t conv_id;  /**< > 0 */
   int64_t msg_id;   /**< > 0, or 0 */
} conv_ref_link_t;

/** Where a scan stands: code fences and spans are skipped. */
typedef struct {
   size_t pos;
   size_t line_start;      /**< start of the line pos is on */
   size_t floor;           /**< no link's "[" lies before this (a code span's end, a link's end) */
   size_t span_run;        /**< length of the open code span's backtick run, 0 for none */
   uint32_t span_no_close; /**< bit n: a run of n backticks closes nowhere in this paragraph */
   char fence;             /**< '`' or '~' while in a fenced block, else 0 */
   int fence_len;          /**< the opening fence's run: a closing one is at least as long */
} conv_ref_scan_t;

/** @brief Whether @p text may hold a link (it holds CONV_REFS_GATE). */
bool conv_refs_gate(const char *text);

/** @brief Start a scan of a text from its beginning. */
void conv_refs_scan_init(conv_ref_scan_t *scan);

/**
 * @brief The next well-formed link of @p text after @p scan, outside code
 *
 * Grammar: "[" WORDS "](conversation:" ID ["#" MSG] ")"; ID and MSG 1 to
 * CONV_REFS_ID_DIGITS_MAX digits with no leading zero; the scheme lowercase;
 * WORDS bracket-balanced, 1 to CONV_REFS_WORDS_MAX bytes on one line, not an
 * image ("!["), not crossing a code span; a bracket after an odd number of
 * backslashes is escaped, so it neither opens nor closes the words.  Anything else is no link.
 * Skipped: a fenced block (a line starting, after up to three spaces, with ``` or ~~~, to a line
 * starting with the same character) and an inline code span (a backtick run to the next run of the
 * same length before a blank line; a run with none is literal text).  Linear in the text's length.
 *
 * @return true with @p out filled, false when there are no more
 */
bool conv_refs_next(const char *text, conv_ref_scan_t *scan, conv_ref_link_t *out);

/** What becomes of a link in a rewrite. */
typedef enum {
   CONV_REF_KEEP = 0, /**< as written */
   CONV_REF_DROP_MSG, /**< without its "#MSG" */
   CONV_REF_WORDS,    /**< only its words */
} conv_ref_action_t;

/** Decides a link's fate in conv_refs_rewrite. */
typedef conv_ref_action_t (*conv_ref_decide_fn)(const conv_ref_link_t *link, void *ctx);

/**
 * @brief @p text with each link rewritten as @p decide says (the text only
 *        shrinks); everything else byte for byte
 * @return New string (caller frees), or NULL on OOM
 */
char *conv_refs_rewrite(const char *text, conv_ref_decide_fn decide, void *ctx);

/**
 * @brief A conversation title fit to send as a label, in @p out: control
 *        characters (C0, DEL, C1), bidi embeddings, overrides and isolates,
 *        zero-width space, word joiner and BOM removed, a run of white space
 *        one space and none at either end, invalid UTF-8 repaired, capped at
 *        CONV_REFS_TITLE_MAX bytes on a character, "..." when cut
 * @param size At least CONV_REFS_LABEL_SIZE
 */
void conv_refs_title_clean(const char *title, char *out, size_t size);

/**
 * @brief A link's words (@p len bytes at @p words) as plain text to send as
 *        its entry's label, in @p out: cleaned as conv_refs_title_clean cleans
 *        a title, and the inline Markdown markers that would show as symbols
 *        removed (every "*" and backtick, and a "_" at either end of a word),
 *        capped at CONV_REFS_WORDS_MAX bytes; "" when nothing is left
 * @param size At least CONV_REFS_WORDS_SIZE
 */
void conv_refs_words_clean(const char *words, size_t len, char *out, size_t size);

/**
 * @brief Check the links of a reply for @p user_id, rewriting in place
 *
 * A link stays when its conversation is the user's, exists and isn't private;
 * its "#MSG" stays when that message is a shown row of that conversation, and
 * is dropped otherwise.  Every other link becomes its words: all of them for a
 * turn with no user (@p user_id <= 0), or when the database can't be read; and
 * every link past the first CONV_REFS_MAX distinct (conversation, message)
 * pairs.  The result holds only checked links: a link that turning another
 * into its words made (its words held that other link) is checked in a
 * further pass.  A text without CONV_REFS_GATE costs one strstr.
 *
 * @param text In: an owned reply; out: the same or a rewritten one (old freed)
 * @locks the auth_db lock, once a pass; call with no session lock held
 * @return SUCCESS, or FAILURE on OOM (@p text still the caller's, not to be
 *         saved: its links may not all be checked)
 */
int conv_refs_vet(int user_id, char **text);

/**
 * @brief The links of saved row @p text its owner @p user_id may still open,
 *        as the `conversation_refs` array a client is sent
 *
 * [{"conversation_id": N, "msg_id": M (when the link has one), "title": "...",
 *   "words": "..." (the first such link's words, conv_refs_words_clean; absent
 *   when nothing is left of them)}],
 * one entry per distinct (conversation, message) pair in order of first
 * appearance, at most CONV_REFS_MAX; a conversation since deleted, made private
 * or no longer the user's is left out (its words stay in the text).  The
 * message id is not checked again.  A text without CONV_REFS_GATE costs one
 * strstr and no read.
 *
 * @locks the auth_db lock, once; call with it not held
 * @return New array (caller puts), or NULL when there are none
 */
struct json_object *conv_refs_derive(int user_id, const char *text);

/**
 * @brief Add `conversation_refs` (conv_refs_derive) to each assistant row of
 *        @p rows, a message list as a client is sent it ({"role", "content"})
 *
 * The conversations every row links are checked together, in one read.
 *
 * @locks the auth_db lock, once, and only when a row holds CONV_REFS_GATE
 */
void conv_refs_rows_add(struct json_object *rows, int user_id);

#ifdef __cplusplus
}
#endif

#endif /* CONV_REFS_H */
