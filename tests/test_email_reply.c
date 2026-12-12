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
 * Unit tests for tools/email_reply.c: msg-id checks, the References chain,
 * the "Re:" subject, the quoted original, and the outgoing header block.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "tools/email_parse.h"
#include "tools/email_reply.h"
#include "unity.h"

void setUp(void) {
}
void tearDown(void) {
}

/* ============================================================================
 * email_msgid_first
 * ============================================================================ */

static void test_msgid_first(void) {
   char out[EMAIL_MSGID_MAX];
   TEST_ASSERT_TRUE(email_msgid_first("<a.b@example.com>", out, sizeof(out)));
   TEST_ASSERT_EQUAL_STRING("<a.b@example.com>", out);
   /* Folding, comments and junk around it are skipped. */
   TEST_ASSERT_TRUE(email_msgid_first(" (note) \r\n\t<x@y>  ", out, sizeof(out)));
   TEST_ASSERT_EQUAL_STRING("<x@y>", out);
   /* A malformed token is passed over for the next good one. */
   TEST_ASSERT_TRUE(email_msgid_first("<bad id@x> <good@x>", out, sizeof(out)));
   TEST_ASSERT_EQUAL_STRING("<good@x>", out);
   TEST_ASSERT_FALSE(email_msgid_first(NULL, out, sizeof(out)));
   TEST_ASSERT_EQUAL_STRING("", out);
   TEST_ASSERT_FALSE(email_msgid_first("", out, sizeof(out)));
   TEST_ASSERT_FALSE(email_msgid_first("<>", out, sizeof(out)));
   TEST_ASSERT_FALSE(email_msgid_first("<unterminated@x", out, sizeof(out)));
}

/* Nothing that could end the header line or start another gets through. */
static void test_msgid_injection(void) {
   char out[EMAIL_MSGID_MAX];
   TEST_ASSERT_FALSE(email_msgid_first("<a@b\r\nBcc: victim@x>", out, sizeof(out)));
   TEST_ASSERT_FALSE(email_msgid_first("<a@b\nBcc: x>", out, sizeof(out)));
   TEST_ASSERT_FALSE(email_msgid_first("<a@b\x01>", out, sizeof(out)));
   TEST_ASSERT_FALSE(email_msgid_first("<a@\xC3\xA9>", out, sizeof(out)));
   /* A stray '<' starts the id over. */
   TEST_ASSERT_TRUE(email_msgid_first("<a<b@c>", out, sizeof(out)));
   TEST_ASSERT_EQUAL_STRING("<b@c>", out);
   /* Too long for one id: refused, not cut. */
   char big[EMAIL_MSGID_MAX + 8];
   big[0] = '<';
   memset(big + 1, 'a', EMAIL_MSGID_MAX);
   big[EMAIL_MSGID_MAX + 1] = '>';
   big[EMAIL_MSGID_MAX + 2] = '\0';
   TEST_ASSERT_FALSE(email_msgid_first(big, out, sizeof(out)));
}

/* ============================================================================
 * email_msgid_list / email_reply_chain — the References chain
 * ============================================================================ */

static void test_references_chain(void) {
   char out[EMAIL_REFS_MAX];
   /* The parent's References plus the parent's Message-ID (RFC 5322 3.6.4). */
   email_msgid_list("<1@x> <2@x>", "<3@x>", out, sizeof(out));
   TEST_ASSERT_EQUAL_STRING("<1@x> <2@x> <3@x>", out);
   /* A parent with no References: just its Message-ID. */
   email_msgid_list(NULL, "<3@x>", out, sizeof(out));
   TEST_ASSERT_EQUAL_STRING("<3@x>", out);
   email_msgid_list("", "", out, sizeof(out));
   TEST_ASSERT_EQUAL_STRING("", out);
   /* Not added twice. */
   email_msgid_list("<1@x> <3@x>", "<3@x>", out, sizeof(out));
   TEST_ASSERT_EQUAL_STRING("<1@x> <3@x>", out);
   /* Malformed tokens and line breaks dropped. */
   email_msgid_list("<1@x>\r\n <bad id>\r\n\t<2@x>", "<3@x>\r\nBcc: z@z", out, sizeof(out));
   TEST_ASSERT_EQUAL_STRING("<1@x> <2@x> <3@x>", out);
}

static void test_reply_chain_fallback(void) {
   char out[EMAIL_REFS_MAX];
   email_reply_chain("<1@x> <2@x>", "<2@x>", out, sizeof(out));
   TEST_ASSERT_EQUAL_STRING("<1@x> <2@x>", out);
   email_reply_chain(NULL, "<2@x> (a comment)", out, sizeof(out));
   TEST_ASSERT_EQUAL_STRING("<2@x>", out);
   email_reply_chain("garbage", NULL, out, sizeof(out));
   TEST_ASSERT_EQUAL_STRING("", out);
}

/* A chain too long for the line keeps its root and its newest ids. */
static void test_references_trimmed(void) {
   char src[8192] = "";
   for (int i = 0; i < 100; i++) {
      char one[64];
      snprintf(one, sizeof(one), "<%03d.longish-message-identifier@example.com> ", i);
      strcat(src, one);
   }
   char out[EMAIL_REFS_MAX];
   email_msgid_list(src, "<new@example.com>", out, sizeof(out));
   TEST_ASSERT_TRUE(strlen(out) < EMAIL_REFS_MAX);
   TEST_ASSERT_EQUAL_INT(0, strncmp(out, "<000.longish", 12));
   const char *tail = " <099.longish-message-identifier@example.com> <new@example.com>";
   TEST_ASSERT_EQUAL_STRING(tail, out + strlen(out) - strlen(tail));
   TEST_ASSERT_NULL(strstr(out, "<001.")); /* the oldest after the root went first */
   TEST_ASSERT_NULL(strchr(out, '\r'));
   TEST_ASSERT_NULL(strchr(out, '\n'));
}

/* ============================================================================
 * email_reply_subject
 * ============================================================================ */

static void test_reply_subject(void) {
   char out[EMAIL_REFS_MAX];
   email_reply_subject("Lunch?", out, sizeof(out));
   TEST_ASSERT_EQUAL_STRING("Re: Lunch?", out);
   email_reply_subject("Re: Lunch?", out, sizeof(out));
   TEST_ASSERT_EQUAL_STRING("Re: Lunch?", out);
   email_reply_subject("RE: Lunch?", out, sizeof(out));
   TEST_ASSERT_EQUAL_STRING("RE: Lunch?", out);
   email_reply_subject("re:Lunch?", out, sizeof(out));
   TEST_ASSERT_EQUAL_STRING("re:Lunch?", out);
   email_reply_subject("  Re: Lunch?", out, sizeof(out));
   TEST_ASSERT_EQUAL_STRING("Re: Lunch?", out);
   email_reply_subject("Regarding lunch", out, sizeof(out));
   TEST_ASSERT_EQUAL_STRING("Re: Regarding lunch", out);
   email_reply_subject("", out, sizeof(out));
   TEST_ASSERT_EQUAL_STRING("Re:", out);
   email_reply_subject(NULL, out, sizeof(out));
   TEST_ASSERT_EQUAL_STRING("Re:", out);
   /* Cut to fit, never inside a UTF-8 character. */
   char small[9];
   email_reply_subject("ab\xC3\xA9\xC3\xA9", small, sizeof(small));
   TEST_ASSERT_EQUAL_STRING("Re: ab\xC3\xA9", small);
}

/* ============================================================================
 * email_reply_ref_fill
 * ============================================================================ */

static void test_ref_fill(void) {
   email_message_t m;
   memset(&m, 0, sizeof(m));
   snprintf(m.message_id, sizeof(m.message_id), "INBOX:42");
   snprintf(m.thread_id, sizeof(m.thread_id), "18c0ffee");
   snprintf(m.header_msgid, sizeof(m.header_msgid), "<3@x>");
   snprintf(m.references, sizeof(m.references), "<1@x> <2@x>");
   snprintf(m.from_name, sizeof(m.from_name), "Ann");
   snprintf(m.from_addr, sizeof(m.from_addr), "ann@example.com");
   snprintf(m.subject, sizeof(m.subject), "Lunch?");
   snprintf(m.date_str, sizeof(m.date_str), "Thu, 1 Oct 2026 10:00:00 +0000");
   email_reply_ref_t r;
   email_reply_ref_fill(&m, "Thu, 01 Oct 2026 06:00", &r);
   TEST_ASSERT_EQUAL_STRING("INBOX:42", r.message_id);
   TEST_ASSERT_EQUAL_STRING("18c0ffee", r.thread_id);
   TEST_ASSERT_EQUAL_STRING("<3@x>", r.in_reply_to);
   TEST_ASSERT_EQUAL_STRING("<1@x> <2@x> <3@x>", r.references);
   TEST_ASSERT_EQUAL_STRING("\"Ann\" <ann@example.com>, \"Lunch?\", Thu, 01 Oct 2026 06:00",
                            r.shown);

   /* An original without a Message-ID: no threading headers, still a reply. */
   m.header_msgid[0] = '\0';
   m.references[0] = '\0';
   m.date_str[0] = '\0';
   email_reply_ref_fill(&m, NULL, &r);
   TEST_ASSERT_EQUAL_STRING("", r.in_reply_to);
   TEST_ASSERT_EQUAL_STRING("", r.references);
   TEST_ASSERT_EQUAL_STRING("\"Ann\" <ann@example.com>, \"Lunch?\"", r.shown);
}

/* ============================================================================
 * email_reply_quote
 * ============================================================================ */

static void test_quote(void) {
   char out[512];
   TEST_ASSERT_TRUE(email_reply_quote("Sure.", "Thu, 1 Oct 2026", "Ann",
                                      "Lunch?\r\n\r\n> earlier\r\n", out, 511));
   TEST_ASSERT_EQUAL_STRING("Sure.\n\nOn Thu, 1 Oct 2026, Ann wrote:\n"
                            "> Lunch?\n>\n>> earlier\n",
                            out);
   /* No date: the line still reads. */
   TEST_ASSERT_TRUE(email_reply_quote("Ok", "", "Ann", "x", out, 511));
   TEST_ASSERT_EQUAL_STRING("Ok\n\nOn Ann wrote:\n> x\n", out);
   /* An original with no text (an attachment or an invitation): no quote at all. */
   TEST_ASSERT_TRUE(email_reply_quote("Got it.", "D", "Ann", "", out, 511));
   TEST_ASSERT_EQUAL_STRING("Got it.", out);
   TEST_ASSERT_TRUE(email_reply_quote("Got it.", "D", "Ann", NULL, out, 511));
   TEST_ASSERT_EQUAL_STRING("Got it.", out);
}

static void test_quote_cut(void) {
   char original[4096] = "";
   for (int i = 0; i < 100; i++)
      strcat(original, "line of the original\n");
   char out[201];
   TEST_ASSERT_TRUE(email_reply_quote("Yes.", "D", "Ann", original, out, 200));
   TEST_ASSERT_TRUE(strlen(out) <= 200);
   const char *mark = "> [...]\n";
   TEST_ASSERT_EQUAL_STRING(mark, out + strlen(out) - strlen(mark));
   TEST_ASSERT_EQUAL_INT(0, strncmp(out, "Yes.\n\nOn D, Ann wrote:\n> line of the original\n", 46));

   /* A single long line is cut on a UTF-8 boundary. */
   char wide[600] = "";
   for (int i = 0; i < 250; i++)
      strcat(wide, "\xC3\xA9");
   TEST_ASSERT_TRUE(email_reply_quote("Yes.", "D", "Ann", wide, out, 100));
   TEST_ASSERT_TRUE(strlen(out) <= 100);
   const char *q = strstr(out, "> \xC3\xA9");
   TEST_ASSERT_NOT_NULL(q);
   const char *nl = strchr(q, '\n');
   TEST_ASSERT_NOT_NULL(nl);
   TEST_ASSERT_EQUAL_INT(0, (int)((nl - (q + 2)) % 2)); /* whole characters only */

   /* No room for a quote at all: the reply alone. */
   TEST_ASSERT_TRUE(email_reply_quote("Yes.", "D", "Ann", original, out, 10));
   TEST_ASSERT_EQUAL_STRING("Yes.", out);
   /* The reply itself too long. */
   TEST_ASSERT_FALSE(email_reply_quote("Too long a reply", "D", "Ann", original, out, 5));
}

/* One-recipient lists for compose. */
static const email_rcpt_t ANN[] = { { .mbox = { "", "ann@example.com" } } };
static const email_rcpt_t AX[] = { { .mbox = { "", "a@x" } } };
static const email_rcpt_t ZW[] = { { .mbox = { "\xE5\xBC\xA0\xE4\xBC\x9F", "zw@example.com" } } };
static const email_rcpt_t ANN_CC_BOB[] = { { .mbox = { "", "ann@example.com" } },
                                           { .mbox = { "", "bob@example.com" }, .cc = true } };

/* ============================================================================
 * email_compose_message
 * ============================================================================ */

static void test_compose_new(void) {
   const email_compose_t c = { .date = "Thu, 1 Oct 2026 10:00:00 +0000",
                               .from = "\"Me\" <me@example.com>",
                               .rcpts = ANN,
                               .rcpt_count = 1,
                               .subject = "Hi",
                               .body = "Body\n" };
   char *msg = email_compose_message(&c);
   TEST_ASSERT_NOT_NULL(msg);
   TEST_ASSERT_EQUAL_STRING("Date: Thu, 1 Oct 2026 10:00:00 +0000\r\n"
                            "From: \"Me\" <me@example.com>\r\n"
                            "To: ann@example.com\r\n"
                            "Subject: Hi\r\n"
                            "Content-Type: text/plain; charset=UTF-8\r\n"
                            "MIME-Version: 1.0\r\n"
                            "\r\n"
                            "Body\r\n",
                            msg);
   free(msg);
}

/* Our Message-ID goes in after the subject; one that isn't a well-formed
 * msg-id is left out, never sent to end a header line.  Every line ends CRLF. */
static void test_compose_message_id_and_crlf(void) {
   email_compose_t c = { .date = "D",
                         .from = "me@example.com",
                         .rcpts = ANN,
                         .rcpt_count = 1,
                         .subject = "Hi",
                         .message_id = "<abc123@example.com>",
                         .body = "one\ntwo\r\nthree" };
   char *msg = email_compose_message(&c);
   TEST_ASSERT_NOT_NULL(strstr(msg, "Subject: Hi\r\nMessage-ID: <abc123@example.com>\r\n"));
   TEST_ASSERT_NOT_NULL(strstr(msg, "\r\n\r\none\r\ntwo\r\nthree"));
   for (const char *p = msg; *p; p++) {
      if (*p == '\n')
         TEST_ASSERT_TRUE(p > msg && p[-1] == '\r');
   }
   free(msg);
   c.message_id = "<bad\r\nBcc: x@evil>";
   msg = email_compose_message(&c);
   TEST_ASSERT_NULL(strstr(msg, "Message-ID"));
   TEST_ASSERT_NULL(strstr(msg, "Bcc"));
   free(msg);
}

/* "Zhang Wei" and a meeting-time subject, in Chinese: UTF-8 bytes. */
#define ZH_NAME "\xE5\xBC\xA0\xE4\xBC\x9F"
#define ZH_WORDS "\xE4\xBC\x9A\xE8\xAE\xAE\xE6\x97\xB6\xE9\x97\xB4"

/* Every line of @p s (CRLF-separated, up to the blank line) is at most @p max. */
static void assert_header_lines_within(const char *s, size_t max) {
   const char *end = strstr(s, "\r\n\r\n");
   for (const char *p = s; p < end;) {
      const char *eol = strstr(p, "\r\n");
      TEST_ASSERT_TRUE((size_t)(eol - p) <= max);
      p = eol + 2;
   }
}

static void test_header_mailbox(void) {
   char out[512];
   email_header_mailbox("Ann", "ann@example.com", out, sizeof(out));
   TEST_ASSERT_EQUAL_STRING("\"Ann\" <ann@example.com>", out);
   email_header_mailbox(NULL, "ann@example.com", out, sizeof(out));
   TEST_ASSERT_EQUAL_STRING("ann@example.com", out);
   /* Non-ASCII: one encoded word, UTF-8 base64 of the name. */
   email_header_mailbox(ZH_NAME, "zw@example.com", out, sizeof(out));
   TEST_ASSERT_EQUAL_STRING("=?UTF-8?B?5byg5Lyf?= <zw@example.com>", out);
   /* A long name (60 bytes, near the 63 a display name holds): two words of at
    * most 75 characters, never a split character. */
   char name[64] = "";
   for (int i = 0; i < 5; i++)
      strcat(name, ZH_WORDS);
   email_header_mailbox(name, "zw@example.com", out, sizeof(out));
   TEST_ASSERT_EQUAL_INT(0, strncmp(out, "=?UTF-8?B?", 10));
   for (const char *w = strstr(out, "=?"); w; w = strstr(w + 2, "=?")) {
      const char *e = strstr(w + 10, "?=");
      TEST_ASSERT_NOT_NULL(e);
      TEST_ASSERT_TRUE(e + 2 - w <= 75);
      w = e;
   }
   /* No room: the address alone, never a cut one. */
   char small[24];
   email_header_mailbox(name, "zw@example.com", small, sizeof(small));
   TEST_ASSERT_EQUAL_STRING("zw@example.com", small);
}

static void test_compose_non_ascii(void) {
   char subject[160] = "Re: ";
   for (int i = 0; i < 8; i++)
      strcat(subject, ZH_WORDS);
   const email_compose_t c = { .date = "D",
                               .from = "me@example.com",
                               .rcpts = ZW,
                               .rcpt_count = 1,
                               .subject = subject,
                               .body = ZH_WORDS "\nok\n" };
   char *msg = email_compose_message(&c);
   TEST_ASSERT_NOT_NULL(msg);
   TEST_ASSERT_NOT_NULL(strstr(msg, "Subject: =?UTF-8?B?"));
   TEST_ASSERT_NOT_NULL(strstr(msg, "Content-Transfer-Encoding: base64\r\n"));
   assert_header_lines_within(msg, 78);
   /* CRLF line breaks, then base64: "\xE4\xBC\x9A..." begins "5Lya". */
   TEST_ASSERT_NOT_NULL(strstr(msg, "\r\n\r\n5Lya"));
   for (const unsigned char *p = (const unsigned char *)msg; *p; p++)
      TEST_ASSERT_TRUE(*p < 0x80); /* 7-bit on the wire */
   free(msg);

   /* ASCII with a line longer than SMTP carries: base64 too. */
   char *body = malloc(1200);
   memset(body, 'a', 1199);
   body[1199] = '\0';
   const email_compose_t l = { .date = "D",
                               .from = "me@x",
                               .rcpts = AX,
                               .rcpt_count = 1,
                               .subject = "Hi",
                               .body = body };
   msg = email_compose_message(&l);
   TEST_ASSERT_NOT_NULL(strstr(msg, "Content-Transfer-Encoding: base64\r\n"));
   TEST_ASSERT_NOT_NULL(strstr(msg, "Subject: Hi\r\n"));
   free(msg);
   free(body);
}

static void test_compose_reply(void) {
   const email_compose_t c = { .date = "D",
                               .from = "me@example.com",
                               .rcpts = ANN,
                               .rcpt_count = 1,
                               .subject = "Re: Hi",
                               .in_reply_to = "<3@x>",
                               .references = "<1@x> <3@x>",
                               .body = "Ok" };
   char *msg = email_compose_message(&c);
   TEST_ASSERT_NOT_NULL(msg);
   TEST_ASSERT_NOT_NULL(strstr(msg, "\r\nSubject: Re: Hi\r\nIn-Reply-To: <3@x>\r\n"
                                    "References: <1@x> <3@x>\r\nContent-Type: "));
   free(msg);
}

/* Threading values are re-checked where the header is written: a bad one is
 * left out, never written raw. */
static void test_compose_sanitizes(void) {
   const email_compose_t c = { .date = "D",
                               .from = "me@example.com",
                               .rcpts = ANN,
                               .rcpt_count = 1,
                               .subject = "Re: Hi",
                               .in_reply_to = "<a@b\r\nBcc: victim@example.com>",
                               .references = "<1@x>\r\nBcc: victim@example.com <2@x>",
                               .body = "Ok" };
   char *msg = email_compose_message(&c);
   TEST_ASSERT_NOT_NULL(msg);
   TEST_ASSERT_NULL(strstr(msg, "Bcc"));
   TEST_ASSERT_NULL(strstr(msg, "In-Reply-To"));
   TEST_ASSERT_NOT_NULL(strstr(msg, "\r\nReferences: <1@x> <2@x>\r\n"));
   free(msg);
}

/* The Gmail API's message: plain text and its HTML (escaped, a <br> per line,
 * leading and repeated spaces kept as &nbsp;, a tab as four), both base64, as
 * multipart/alternative. */
static void test_compose_html_part(void) {
   const email_compose_t c = { .date = "D",
                               .from = "me@example.com",
                               .rcpts = ANN,
                               .rcpt_count = 1,
                               .subject = "Hi",
                               .body = "a<b\n  c &  \"d\"\n\tt",
                               .html_part = true };
   char *msg = email_compose_message(&c);
   TEST_ASSERT_NOT_NULL(msg);
   TEST_ASSERT_NOT_NULL(strstr(
       msg, "Content-Type: multipart/alternative; boundary=\"=_dawn_alt\"\r\n"
            "MIME-Version: 1.0\r\n\r\n--=_dawn_alt\r\n"
            "Content-Type: text/plain; charset=UTF-8\r\n"
            "Content-Transfer-Encoding: base64\r\n\r\n"
            "YTxiDQogIGMgJiAgImQiDQoJdA==\r\n"
            "--=_dawn_alt\r\n"
            "Content-Type: text/html; charset=UTF-8\r\n"
            "Content-Transfer-Encoding: base64\r\n\r\n"
            "PGRpdiBkaXI9ImF1dG8iPmEmbHQ7Yjxicj4NCiZuYnNwOyZuYnNwO2MgJmFtcDsgJm5ic3A7JnF1\r\n"
            "b3Q7ZCZxdW90Ozxicj4NCiZuYnNwOyZuYnNwOyZuYnNwOyZuYnNwO3Q8L2Rpdj4NCg==\r\n"
            "--=_dawn_alt--\r\n"));
   /* One Content-Type in the header block, none of the old single-part one. */
   TEST_ASSERT_NULL(strstr(msg, "Subject: Hi\r\nContent-Type: text/plain"));
   free(msg);
}

/* ============================================================================
 * Several recipients: the list, the To/Cc headers, the read-back line
 * ============================================================================ */

static void test_rcpt_add_dedupes_and_caps(void) {
   email_rcpt_t list[EMAIL_MAX_RECIPIENTS];
   int n = 0;
   TEST_ASSERT_TRUE(email_rcpt_add(list, &n, "ann@example.com", "Ann", false));
   TEST_ASSERT_TRUE(email_rcpt_add(list, &n, "ANN@example.com", "Ann again", true)); /* same */
   TEST_ASSERT_TRUE(email_rcpt_add(list, &n, "", "nobody", false));                  /* empty */
   TEST_ASSERT_EQUAL_INT(1, n);
   TEST_ASSERT_FALSE(list[0].cc);
   char addr[32];
   for (int i = 1; i < EMAIL_MAX_RECIPIENTS; i++) {
      snprintf(addr, sizeof(addr), "p%d@example.com", i);
      TEST_ASSERT_TRUE(email_rcpt_add(list, &n, addr, NULL, false));
   }
   TEST_ASSERT_EQUAL_INT(EMAIL_MAX_RECIPIENTS, n);
   TEST_ASSERT_FALSE(email_rcpt_add(list, &n, "one-more@example.com", NULL, false));
   TEST_ASSERT_TRUE(email_rcpt_add(list, &n, "p3@example.com", NULL, true)); /* already on */
   TEST_ASSERT_EQUAL_INT(EMAIL_MAX_RECIPIENTS, n);
}

static void test_rcpt_headers_and_shown(void) {
   email_rcpt_t list[EMAIL_MAX_RECIPIENTS];
   int n = 0;
   email_rcpt_add(list, &n, "ann@example.com", "Ann", false);
   email_rcpt_add(list, &n, "bob@example.com", "", false);
   email_rcpt_add(list, &n, "cy@example.com", "Cy\r\nBcc: x@evil", true);
   const email_compose_t c = { .date = "D",
                               .from = "me@x",
                               .rcpts = list,
                               .rcpt_count = n,
                               .subject = "Hi",
                               .body = "x" };
   char *msg = email_compose_message(&c);
   TEST_ASSERT_NOT_NULL(msg);
   /* Folded between addresses; a name's CR/LF removed, never a header of its own. */
   TEST_ASSERT_NOT_NULL(strstr(msg, "To: \"Ann\" <ann@example.com>,\r\n bob@example.com\r\nCc: "));
   TEST_ASSERT_NULL(strstr(msg, "\r\nBcc"));
   TEST_ASSERT_NOT_NULL(strstr(msg, "cy@example.com"));
   free(msg);
   char line[1024];
   TEST_ASSERT_TRUE(email_rcpt_list_shown(list, n, true, line, sizeof(line)));
   TEST_ASSERT_EQUAL_INT(0, strncmp(line, "ann@example.com (Ann), bob@example.com; cc: cy@", 47));
   TEST_ASSERT_NULL(strchr(line, '\n'));
   TEST_ASSERT_TRUE(email_rcpt_list_shown(list, n, false, line, sizeof(line)));
   TEST_ASSERT_EQUAL_STRING("ann@example.com, bob@example.com; cc: cy@example.com", line);
   /* Too small: nothing cut, just refused. */
   char small[24];
   TEST_ASSERT_FALSE(email_rcpt_list_shown(list, n, true, small, sizeof(small)));
   TEST_ASSERT_EQUAL_STRING("", small);
   /* Only Cc: the line starts with it, and compose refuses a message with no To. */
   email_rcpt_t only_cc[1];
   int m = 0;
   email_rcpt_add(only_cc, &m, "dee@example.com", NULL, true);
   TEST_ASSERT_TRUE(email_rcpt_list_shown(only_cc, m, true, line, sizeof(line)));
   TEST_ASSERT_EQUAL_STRING("cc: dee@example.com", line);
   const email_compose_t no_to = { .date = "D",
                                   .from = "me@x",
                                   .rcpts = only_cc,
                                   .rcpt_count = m,
                                   .subject = "Hi",
                                   .body = "x" };
   TEST_ASSERT_NULL(email_compose_message(&no_to));
}

static void test_compose_cc(void) {
   const email_compose_t c = { .date = "D",
                               .from = "me@example.com",
                               .rcpts = ANN_CC_BOB,
                               .rcpt_count = 2,
                               .subject = "Hi",
                               .body = "x" };
   char *msg = email_compose_message(&c);
   TEST_ASSERT_NOT_NULL(strstr(msg, "To: ann@example.com\r\nCc: bob@example.com\r\nSubject: Hi"));
   free(msg);
}

int main(void) {
   UNITY_BEGIN();
   RUN_TEST(test_msgid_first);
   RUN_TEST(test_msgid_injection);
   RUN_TEST(test_references_chain);
   RUN_TEST(test_reply_chain_fallback);
   RUN_TEST(test_references_trimmed);
   RUN_TEST(test_reply_subject);
   RUN_TEST(test_ref_fill);
   RUN_TEST(test_quote);
   RUN_TEST(test_quote_cut);
   RUN_TEST(test_compose_new);
   RUN_TEST(test_rcpt_add_dedupes_and_caps);
   RUN_TEST(test_rcpt_headers_and_shown);
   RUN_TEST(test_compose_cc);
   RUN_TEST(test_compose_html_part);
   RUN_TEST(test_compose_message_id_and_crlf);
   RUN_TEST(test_header_mailbox);
   RUN_TEST(test_compose_non_ascii);
   RUN_TEST(test_compose_reply);
   RUN_TEST(test_compose_sanitizes);
   return UNITY_END();
}
