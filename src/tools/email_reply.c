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
 * Replies that thread — see email_reply.h.
 */

#include "tools/email_reply.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "tools/email_parse.h"

/* Ends the quote when the rest doesn't fit. */
#define QUOTE_CUT_MARK "> [...]\n"
/* "On <date>, <sender> wrote:" with its blank line: the sent time as shown and
 * a sender as shown (EMAIL_SENDER_SHOWN_MAX) fit. */
#define QUOTE_HEAD_MAX 512
/* The fixed header text email_compose_message writes around the values. */
#define COMPOSE_HEADER_SLACK 1024
/* Raw bytes per RFC 2047 encoded word: 52 base64 characters, a 64-character
 * word, so "Subject: " and the word stay within a 78-character line (RFC 5322
 * section 2.1.1; the word's own limit is 75, RFC 2047 section 2). */
#define EW_BYTES_MAX 39
/* Encoded words of a subject or a display name: a whole subject (255 bytes)
 * takes 6 words of 78 characters with their folds. */
#define EW_TEXT_MAX 1024
/* Longest line SMTP carries (RFC 5321 section 4.5.3.1.6), without its CRLF.
 * (The Gmail API rebuilds what it is sent: plain ASCII text comes out wrapped
 * near 76 columns whatever the encoding, so a lower limit here buys nothing.) */
#define BODY_LINE_MAX 998
/* A base64 body's line length (RFC 2045 section 6.8). */
#define B64_LINE_CHARS 76

/* Longest prefix of @p s (@p len bytes), at most @p max bytes, that doesn't
 * end inside a UTF-8 character. */
static size_t utf8_fit(const char *s, size_t len, size_t max) {
   if (len <= max)
      return len;
   size_t n = max;
   while (n > 0 && ((unsigned char)s[n] & 0xC0) == 0x80)
      n--;
   return n;
}

void email_reply_subject(const char *subject, char *out, size_t out_size) {
   if (!out || out_size == 0)
      return;
   const char *s = subject ? subject : "";
   while (*s == ' ' || *s == '\t')
      s++;
   const char *prefix = strncasecmp(s, "re:", 3) == 0 ? "" : (*s ? "Re: " : "Re:");
   const size_t plen = strlen(prefix);
   if (plen >= out_size) {
      out[0] = '\0';
      return;
   }
   const size_t n = utf8_fit(s, strlen(s), out_size - 1 - plen);
   memcpy(out, prefix, plen);
   memcpy(out + plen, s, n);
   out[plen + n] = '\0';
}

void email_reply_ref_fill(const email_message_t *orig, const char *date, email_reply_ref_t *ref) {
   memset(ref, 0, sizeof(*ref));
   snprintf(ref->message_id, sizeof(ref->message_id), "%s", orig->message_id);
   snprintf(ref->thread_id, sizeof(ref->thread_id), "%s", orig->thread_id);
   email_msgid_first(orig->header_msgid, ref->in_reply_to, sizeof(ref->in_reply_to));
   email_msgid_list(orig->references, ref->in_reply_to, ref->references, sizeof(ref->references));

   char sender[EMAIL_SENDER_SHOWN_MAX];
   email_display_mailbox(orig->from_name, orig->from_addr, sender, sizeof(sender));
   snprintf(ref->shown, sizeof(ref->shown), "%s, \"%s\"%s%s", sender, orig->subject,
            (date && date[0]) ? ", " : "", date ? date : "");
}

bool email_reply_quote(const char *reply,
                       const char *date,
                       const char *sender,
                       const char *original,
                       char *out,
                       size_t max_len) {
   const size_t rlen = strlen(reply);
   if (rlen > max_len) {
      out[0] = '\0';
      return false;
   }
   memcpy(out, reply, rlen);
   size_t pos = rlen;
   out[pos] = '\0';
   if (!original || !original[0])
      return true; /* nothing to quote: an "On ... wrote:" over no text says otherwise */

   const bool dated = date && date[0];
   char head[QUOTE_HEAD_MAX];
   const int hn = snprintf(head, sizeof(head), "\n\nOn %s%s%s wrote:\n", dated ? date : "",
                           dated ? ", " : "", sender ? sender : "");
   const size_t mark = strlen(QUOTE_CUT_MARK);
   if (hn <= 0 || (size_t)hn >= sizeof(head) || pos + (size_t)hn + mark > max_len)
      return true; /* no room for any quote: the reply alone */
   memcpy(out + pos, head, (size_t)hn);
   pos += (size_t)hn;

   /* Each line as "> line" (">line" when it is already quoted), CR dropped. */
   const char *p = original;
   while (*p) {
      const char *eol = strchr(p, '\n');
      const size_t n = eol ? (size_t)(eol - p) : strlen(p);
      size_t content = n;
      if (content > 0 && p[content - 1] == '\r')
         content--;
      const char *prefix = (content > 0 && p[0] == '>') ? ">" : (content > 0 ? "> " : ">");
      const size_t plen = strlen(prefix);
      if (pos + plen + content + 1 + mark > max_len) {
         /* What of this line fits, then the mark. */
         const size_t room = max_len - mark - pos;
         const size_t fit = room > plen + 1 ? utf8_fit(p, content, room - plen - 1) : 0;
         if (fit > 0) {
            memcpy(out + pos, prefix, plen);
            memcpy(out + pos + plen, p, fit);
            pos += plen + fit;
            out[pos++] = '\n';
         }
         memcpy(out + pos, QUOTE_CUT_MARK, mark);
         pos += mark;
         break;
      }
      memcpy(out + pos, prefix, plen);
      memcpy(out + pos + plen, p, content);
      pos += plen + content;
      out[pos++] = '\n';
      p += n + (eol ? 1 : 0);
   }
   out[pos] = '\0';
   return true;
}

static const char k_b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

/* Base64 of @p n bytes at @p in into @p out (4 * ceil(n / 3) characters, no
 * NUL); returns the characters written. */
static size_t b64_encode(const unsigned char *in, size_t n, char *out) {
   size_t o = 0;
   for (size_t i = 0; i < n; i += 3) {
      const unsigned v = (unsigned)in[i] << 16 | (i + 1 < n ? (unsigned)in[i + 1] << 8 : 0) |
                         (i + 2 < n ? in[i + 2] : 0);
      out[o++] = k_b64[(v >> 18) & 0x3F];
      out[o++] = k_b64[(v >> 12) & 0x3F];
      out[o++] = i + 1 < n ? k_b64[(v >> 6) & 0x3F] : '=';
      out[o++] = i + 2 < n ? k_b64[v & 0x3F] : '=';
   }
   return o;
}

static bool is_ascii(const char *s) {
   for (; *s; s++) {
      if ((unsigned char)*s >= 0x80)
         return false;
   }
   return true;
}

/* @p text as RFC 2047 "B" encoded words in UTF-8, each cut between whole
 * characters and folded onto its own line ("\r\n "), into @p out.  False when
 * it doesn't fit. */
static bool encode_words(const char *text, char *out, size_t out_size) {
   size_t o = 0;
   size_t left = strlen(text);
   const char *p = text;
   while (left > 0) {
      size_t n = utf8_fit(p, left, EW_BYTES_MAX);
      if (n == 0)
         n = left < EW_BYTES_MAX ? left : EW_BYTES_MAX; /* not UTF-8: cut by bytes */
      const size_t need = (o ? 3 : 0) + 12 + 4 * ((n + 2) / 3) + 1;
      if (o + need > out_size)
         return false;
      if (o) {
         memcpy(out + o, "\r\n ", 3);
         o += 3;
      }
      memcpy(out + o, "=?UTF-8?B?", 10);
      o += 10;
      o += b64_encode((const unsigned char *)p, n, out + o);
      memcpy(out + o, "?=", 2);
      o += 2;
      p += n;
      left -= n;
   }
   out[o] = '\0';
   return true;
}

void email_header_mailbox(const char *name, const char *addr, char *dst, size_t dst_len) {
   if (!dst || dst_len == 0)
      return;
   char words[EW_TEXT_MAX];
   if (!name || !name[0] || is_ascii(name) || !encode_words(name, words, sizeof(words))) {
      email_format_mailbox(name, addr, dst, dst_len);
      return;
   }
   const int n = snprintf(dst, dst_len, "%s <%s>", words, addr ? addr : "");
   if (n < 0 || (size_t)n >= dst_len)
      email_format_mailbox(NULL, addr, dst, dst_len); /* never a cut address */
}

/* True when @p body can't go as 7-bit text: a byte over 0x7F, or a line
 * longer than SMTP carries. */
static bool body_needs_b64(const char *body) {
   size_t line = 0;
   for (const char *p = body; *p; p++) {
      if ((unsigned char)*p >= 0x80)
         return true;
      line = (*p == '\n') ? 0 : line + 1;
      if (line > BODY_LINE_MAX)
         return true;
   }
   return false;
}

/* @p body with its line breaks made CRLF (the canonical form of text, and
 * what SMTP and an IMAP APPEND carry): a malloc'd string, its length in *len. */
static char *body_crlf(const char *body, size_t *len) {
   size_t n = 0;
   for (const char *p = body; *p; p++)
      n += (*p == '\n' && (p == body || p[-1] != '\r')) ? 2 : 1;
   char *out = malloc(n + 1);
   if (!out)
      return NULL;
   size_t c = 0;
   for (const char *p = body; *p; p++) {
      if (*p == '\n' && (p == body || p[-1] != '\r'))
         out[c++] = '\r';
      out[c++] = *p;
   }
   out[c] = '\0';
   *len = n;
   return out;
}

/* @p body in base64 (its line breaks made CRLF first), in lines of
 * B64_LINE_CHARS: a malloc'd string, or NULL. */
static char *body_b64(const char *body) {
   size_t len = 0;
   unsigned char *crlf = (unsigned char *)body_crlf(body, &len);
   if (!crlf)
      return NULL;
   const size_t chars = 4 * ((len + 2) / 3);
   char *out = malloc(chars + 2 * (chars / B64_LINE_CHARS + 1) + 1);
   if (!out) {
      free(crlf);
      return NULL;
   }
   size_t o = 0;
   const size_t per_line = B64_LINE_CHARS / 4 * 3; /* 57 bytes a line */
   for (size_t i = 0; i < len; i += per_line) {
      o += b64_encode(crlf + i, len - i < per_line ? len - i : per_line, out + o);
      out[o++] = '\r';
      out[o++] = '\n';
   }
   out[o] = '\0';
   free(crlf);
   return out;
}

/* The multipart/alternative boundary: "=_" never occurs in base64, and both
 * parts go as base64, so neither can contain it. */
#define ALT_BOUNDARY "=_dawn_alt"

/* @p body as HTML for the alternative part: &, <, >, " escaped, each line
 * ended with <br>, a space that starts a line or follows another as &nbsp;,
 * and a tab as four, so indentation and runs of spaces stay: the lines as
 * written, never rewrapped.  A malloc'd string. */
static char *body_html(const char *body) {
   static const char head[] = "<div dir=\"auto\">";
   static const char tail[] = "</div>\n";
   size_t tabs = 0;
   for (const char *p = body; *p; p++)
      tabs += *p == '\t';
   /* 6 bytes a character at most ("&quot;"), a tab 24 */
   char *out = malloc(strlen(body) * 6 + tabs * 18 + sizeof(head) + sizeof(tail));
   if (!out)
      return NULL;
   char *o = out;
   o += sprintf(o, "%s", head);
   bool space_kept = true; /* at a line's start, or after a space */
   for (const char *p = body; *p; p++) {
      if (*p == '\t') {
         o += sprintf(o, "&nbsp;&nbsp;&nbsp;&nbsp;");
         space_kept = true;
         continue;
      }
      if (*p == ' ') {
         if (space_kept)
            o += sprintf(o, "&nbsp;");
         else
            *o++ = ' ';
         space_kept = true;
         continue;
      }
      space_kept = *p == '\n' || (*p == '\r' && space_kept);
      switch (*p) {
         case '&':
            o += sprintf(o, "&amp;");
            break;
         case '<':
            o += sprintf(o, "&lt;");
            break;
         case '>':
            o += sprintf(o, "&gt;");
            break;
         case '"':
            o += sprintf(o, "&quot;");
            break;
         case '\r':
            break;
         case '\n':
            o += sprintf(o, "<br>\n");
            break;
         default:
            *o++ = *p;
      }
   }
   sprintf(o, "%s", tail);
   return out;
}

/* The message's content: one plain part, or with @p html the plain text and
 * its HTML as multipart/alternative.  Its Content-Type (and transfer encoding)
 * header lines go in @p type.  A malloc'd string, or NULL. */
static char *compose_content(const char *text, bool html, char *type, size_t type_size) {
   if (!html) {
      const bool b64 = body_needs_b64(text);
      size_t len = 0;
      snprintf(type, type_size, "Content-Type: text/plain; charset=UTF-8\r\n%s",
               b64 ? "Content-Transfer-Encoding: base64\r\n" : "");
      return b64 ? body_b64(text) : body_crlf(text, &len);
   }
   char *plain = body_b64(text);
   char *markup = body_html(text);
   char *hb64 = markup ? body_b64(markup) : NULL;
   free(markup);
   char *out = NULL;
   if (plain && hb64) {
      static const char part[] = "--" ALT_BOUNDARY "\r\n"
                                 "Content-Type: text/%s; charset=UTF-8\r\n"
                                 "Content-Transfer-Encoding: base64\r\n\r\n";
      const size_t size = strlen(plain) + strlen(hb64) + 2 * sizeof(part) + 64;
      out = malloc(size);
      if (out) {
         int n = snprintf(out, size, part, "plain");
         n += snprintf(out + n, size - (size_t)n, "%s", plain);
         n += snprintf(out + n, size - (size_t)n, part, "html");
         snprintf(out + n, size - (size_t)n, "%s--" ALT_BOUNDARY "--\r\n", hb64);
      }
      snprintf(type, type_size,
               "Content-Type: multipart/alternative; boundary=\"" ALT_BOUNDARY "\"\r\n");
   }
   free(plain);
   free(hb64);
   return out;
}

/* Room for a To or Cc header of up to EMAIL_MAX_RECIPIENTS recipients. */
#define RCPT_HEADER_MAX (EMAIL_MAX_RECIPIENTS * 600)

/* The To (or with @p cc, the Cc) header value: each recipient as
 * email_header_mailbox writes it (CR/LF removed here), comma separated and
 * folded onto a line each.  False when they don't fit (none is ever cut). */
static bool header_mailbox_list(const email_rcpt_t *rcpts, int n, bool cc, char *out, size_t size) {
   if (!out || size == 0)
      return false;
   out[0] = '\0';
   size_t o = 0;
   for (int i = 0; i < n; i++) {
      if (rcpts[i].cc != cc)
         continue;
      char name[sizeof(rcpts[i].mbox.name)], addr[sizeof(rcpts[i].mbox.addr)];
      email_sanitize_header_value(rcpts[i].mbox.name, name, sizeof(name));
      email_sanitize_header_value(rcpts[i].mbox.addr, addr, sizeof(addr));
      char one[EW_TEXT_MAX + 300];
      email_header_mailbox(name, addr, one, sizeof(one));
      const int w = snprintf(out + o, size - o, "%s%s", o ? ",\r\n " : "", one);
      if (w < 0 || (size_t)w >= size - o) {
         out[0] = '\0';
         return false;
      }
      o += (size_t)w;
   }
   return true;
}

bool email_rcpt_add(email_rcpt_t *list, int *n, const char *addr, const char *name, bool cc) {
   if (!addr || !addr[0])
      return true;
   for (int i = 0; i < *n; i++) {
      if (strcasecmp(list[i].mbox.addr, addr) == 0)
         return true;
   }
   if (*n >= EMAIL_MAX_RECIPIENTS)
      return false;
   email_rcpt_t *r = &list[(*n)++];
   memset(r, 0, sizeof(*r));
   snprintf(r->mbox.addr, sizeof(r->mbox.addr), "%s", addr);
   snprintf(r->mbox.name, sizeof(r->mbox.name), "%s", name ? name : "");
   r->cc = cc;
   return true;
}

bool email_rcpt_list_shown(const email_rcpt_t *rcpts, int n, bool names, char *out, size_t size) {
   if (!out || size == 0)
      return false;
   out[0] = '\0';
   size_t o = 0;
   bool cc_started = false;
   for (int pass = 0; pass < 2; pass++) { /* To, then Cc */
      for (int i = 0; i < n; i++) {
         if (rcpts[i].cc != (pass == 1))
            continue;
         char name[sizeof(rcpts[i].mbox.name)], addr[sizeof(rcpts[i].mbox.addr)];
         email_sanitize_header_value(names ? rcpts[i].mbox.name : "", name, sizeof(name));
         email_sanitize_header_value(rcpts[i].mbox.addr, addr, sizeof(addr));
         const char *sep = ", ";
         if (pass == 1 && !cc_started)
            sep = o == 0 ? "cc: " : "; cc: ";
         else if (o == 0)
            sep = "";
         cc_started = cc_started || pass == 1;
         const int w = snprintf(out + o, size - o, "%s%s%s%s%s", sep, addr, name[0] ? " (" : "",
                                name, name[0] ? ")" : "");
         if (w < 0 || (size_t)w >= size - o) {
            out[0] = '\0';
            return false;
         }
         o += (size_t)w;
      }
   }
   return true;
}

char *email_compose_message(const email_compose_t *m) {
   /* The To and Cc lines, from the recipients: at least one To. */
   char *to = malloc(RCPT_HEADER_MAX);
   char *cc = malloc(RCPT_HEADER_MAX);
   if (!to || !cc || !m->rcpts || m->rcpt_count <= 0 ||
       !header_mailbox_list(m->rcpts, m->rcpt_count, false, to, RCPT_HEADER_MAX) ||
       !header_mailbox_list(m->rcpts, m->rcpt_count, true, cc, RCPT_HEADER_MAX) || !to[0]) {
      free(to);
      free(cc);
      return NULL;
   }
   char in_reply_to[EMAIL_MSGID_MAX];
   char references[EMAIL_REFS_MAX];
   email_msgid_first(m->in_reply_to, in_reply_to, sizeof(in_reply_to));
   email_msgid_list(m->references, NULL, references, sizeof(references));

   /* Non-ASCII goes as encoded words, which every server and client reads.  A
    * subject too long to encode (it can't be: one is at most 255 bytes) is left
    * out rather than sent raw. */
   char subject[EW_TEXT_MAX];
   if (is_ascii(m->subject) || !encode_words(m->subject, subject, sizeof(subject)))
      snprintf(subject, sizeof(subject), "%s", is_ascii(m->subject) ? m->subject : "");

   char type[128];
   char *b64 = compose_content(m->body, m->html_part, type, sizeof(type));
   if (!b64) {
      free(to);
      free(cc);
      return NULL;
   }
   const char *body = b64;

   char message_id[EMAIL_MSGID_MAX];
   email_msgid_first(m->message_id, message_id, sizeof(message_id));

   const size_t size = strlen(body) + strlen(in_reply_to) + strlen(references) +
                       strlen(message_id) + COMPOSE_HEADER_SLACK + strlen(m->from) + strlen(to) +
                       strlen(cc) + strlen(subject);
   char *msg = malloc(size);
   if (!msg) {
      free(b64);
      free(to);
      free(cc);
      return NULL;
   }
   snprintf(msg, size,
            "Date: %s\r\n"
            "From: %s\r\n"
            "To: %s\r\n"
            "%s%s%s"
            "Subject: %s\r\n"
            "%s%s%s"
            "%s%s%s"
            "%s%s%s"
            "%s"
            "MIME-Version: 1.0\r\n"
            "\r\n"
            "%s",
            m->date, m->from, to, cc[0] ? "Cc: " : "", cc, cc[0] ? "\r\n" : "", subject,
            message_id[0] ? "Message-ID: " : "", message_id, message_id[0] ? "\r\n" : "",
            in_reply_to[0] ? "In-Reply-To: " : "", in_reply_to, in_reply_to[0] ? "\r\n" : "",
            references[0] ? "References: " : "", references, references[0] ? "\r\n" : "", type,
            body);
   free(b64);
   free(to);
   free(cc);
   return msg;
}
