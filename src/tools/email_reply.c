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

/* The most ids a References value is built from; a longer chain keeps its root
 * and its newest. */
#define MSGID_LIST_MAX 64

/* Ends the quote when the rest doesn't fit. */
#define QUOTE_CUT_MARK "> [...]\n"

/* Length of the msg-id starting at @p s ('<'), brackets included, or 0. */
static size_t msgid_len(const char *s) {
   if (*s != '<')
      return 0;
   size_t n = 1;
   for (; s[n] && s[n] != '>'; n++) {
      const unsigned char c = (unsigned char)s[n];
      if (c <= 0x20 || c >= 0x7f || c == '<' || n >= EMAIL_MSGID_MAX - 2)
         return 0;
   }
   return (s[n] == '>' && n > 1) ? n + 1 : 0;
}

bool email_msgid_first(const char *src, char *out, size_t out_size) {
   if (!out || out_size == 0)
      return false;
   out[0] = '\0';
   for (const char *p = src ? strchr(src, '<') : NULL; p; p = strchr(p + 1, '<')) {
      const size_t n = msgid_len(p);
      if (n > 0 && n < out_size) {
         memcpy(out, p, n);
         out[n] = '\0';
         return true;
      }
   }
   return false;
}

/* Adds the id at @p p (@p n bytes) to the list, keeping the root and the
 * newest when it is full. */
static void list_add(const char **ids, size_t *lens, int *count, const char *p, size_t n) {
   if (*count == MSGID_LIST_MAX) {
      memmove(&ids[1], &ids[2], (MSGID_LIST_MAX - 2) * sizeof(*ids));
      memmove(&lens[1], &lens[2], (MSGID_LIST_MAX - 2) * sizeof(*lens));
      (*count)--;
   }
   ids[*count] = p;
   lens[*count] = n;
   (*count)++;
}

void email_msgid_list(const char *src, const char *append, char *out, size_t out_size) {
   if (!out || out_size == 0)
      return;
   out[0] = '\0';
   if (out_size > EMAIL_REFS_MAX)
      out_size = EMAIL_REFS_MAX;

   const char *ids[MSGID_LIST_MAX];
   size_t lens[MSGID_LIST_MAX];
   int count = 0;
   for (const char *p = src ? strchr(src, '<') : NULL; p; p = strchr(p + 1, '<')) {
      const size_t n = msgid_len(p);
      if (n > 0)
         list_add(ids, lens, &count, p, n);
   }
   const char *a = append ? strchr(append, '<') : NULL;
   const size_t an = a ? msgid_len(a) : 0;
   if (an > 0 && !(count > 0 && lens[count - 1] == an && memcmp(ids[count - 1], a, an) == 0))
      list_add(ids, lens, &count, a, an);
   if (count == 0)
      return;

   /* The root, then the newest that fit after it. */
   const size_t room = out_size - 1;
   int from = count; /* first of the newest kept */
   size_t used = lens[0];
   if (used > room)
      return;
   while (from > 1 && used + 1 + lens[from - 1] <= room) {
      used += 1 + lens[from - 1];
      from--;
   }
   size_t pos = 0;
   memcpy(out, ids[0], lens[0]);
   pos = lens[0];
   for (int i = from; i < count; i++) {
      out[pos++] = ' ';
      memcpy(out + pos, ids[i], lens[i]);
      pos += lens[i];
   }
   out[pos] = '\0';
}

void email_reply_chain(const char *references,
                       const char *in_reply_to,
                       char *out,
                       size_t out_size) {
   email_msgid_list(references, NULL, out, out_size);
   if (out_size > 0 && !out[0])
      email_msgid_first(in_reply_to, out, out_size);
}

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

void email_reply_ref_fill(const email_message_t *orig, email_reply_ref_t *ref) {
   memset(ref, 0, sizeof(*ref));
   snprintf(ref->message_id, sizeof(ref->message_id), "%s", orig->message_id);
   snprintf(ref->thread_id, sizeof(ref->thread_id), "%s", orig->thread_id);
   email_msgid_first(orig->header_msgid, ref->in_reply_to, sizeof(ref->in_reply_to));
   email_msgid_list(orig->references, ref->in_reply_to, ref->references, sizeof(ref->references));

   char sender[384];
   email_display_mailbox(orig->from_name, orig->from_addr, sender, sizeof(sender));
   snprintf(ref->shown, sizeof(ref->shown), "%s, \"%s\"%s%s", sender, orig->subject,
            orig->date_str[0] ? ", " : "", orig->date_str);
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

   const bool dated = date && date[0];
   char head[512];
   const int hn = snprintf(head, sizeof(head), "\n\nOn %s%s%s wrote:\n", dated ? date : "",
                           dated ? ", " : "", sender ? sender : "");
   const size_t mark = strlen(QUOTE_CUT_MARK);
   if (hn <= 0 || (size_t)hn >= sizeof(head) || pos + (size_t)hn + mark > max_len)
      return true; /* no room for any quote: the reply alone */
   memcpy(out + pos, head, (size_t)hn);
   pos += (size_t)hn;

   /* Each line as "> line" (">line" when it is already quoted), CR dropped. */
   const char *p = original ? original : "";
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

char *email_compose_message(const email_compose_t *m) {
   char in_reply_to[EMAIL_MSGID_MAX];
   char references[EMAIL_REFS_MAX];
   email_msgid_first(m->in_reply_to, in_reply_to, sizeof(in_reply_to));
   email_msgid_list(m->references, NULL, references, sizeof(references));

   const size_t size = strlen(m->body) + strlen(in_reply_to) + strlen(references) + 1024 +
                       strlen(m->from) + strlen(m->to) + strlen(m->subject);
   char *msg = malloc(size);
   if (!msg)
      return NULL;
   snprintf(msg, size,
            "Date: %s\r\n"
            "From: %s\r\n"
            "To: %s\r\n"
            "Subject: %s\r\n"
            "%s%s%s"
            "%s%s%s"
            "Content-Type: text/plain; charset=UTF-8\r\n"
            "MIME-Version: 1.0\r\n"
            "\r\n"
            "%s",
            m->date, m->from, m->to, m->subject, in_reply_to[0] ? "In-Reply-To: " : "", in_reply_to,
            in_reply_to[0] ? "\r\n" : "", references[0] ? "References: " : "", references,
            references[0] ? "\r\n" : "", m->body);
   return msg;
}
