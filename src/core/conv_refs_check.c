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
 * Conversation links: the checks against the database (conv_refs.h).
 */

#include <json-c/json.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "auth/auth_db.h"
#include "auth/auth_db_conv_refs.h"
#include "core/conv_refs.h"
#include "dawn_error.h"
#include "logging.h"

/* The distinct (conversation, message) pairs of a text, in order, and what
 * the database says of each. */
typedef struct {
   int n;
   int64_t conv[CONV_REFS_MAX];
   int64_t msg[CONV_REFS_MAX];
   bool conv_ok[CONV_REFS_MAX]; /* the user's, exists, not private */
   bool msg_ok[CONV_REFS_MAX];  /* the message is a shown row of that conversation */
   char title[CONV_REFS_MAX][CONV_TITLE_MAX];
   size_t words[CONV_REFS_MAX];     /* the first link's words: offset into the text */
   size_t words_len[CONV_REFS_MAX]; /* and length */
   bool refused;                    /* a rewrite turned a link into its words */
} refs_t;

/* Whether (@p conv, @p msg) is in @p r, at @p *at. */
static bool find_pair(const refs_t *r, int64_t conv, int64_t msg, int *at) {
   for (int i = 0; i < r->n; i++) {
      if (r->conv[i] == conv && r->msg[i] == msg) {
         *at = i;
         return true;
      }
   }
   return false;
}

/* The first CONV_REFS_MAX distinct pairs of @p text's links. */
static void collect(const char *text, refs_t *r) {
   memset(r, 0, sizeof(*r));
   conv_ref_scan_t scan;
   conv_refs_scan_init(&scan);
   conv_ref_link_t link;
   int at = 0;
   while (r->n < CONV_REFS_MAX && conv_refs_next(text, &scan, &link)) {
      if (!find_pair(r, link.conv_id, link.msg_id, &at)) {
         r->conv[r->n] = link.conv_id;
         r->msg[r->n] = link.msg_id;
         r->words[r->n] = link.words;
         r->words_len[r->n] = link.words_len;
         r->n++;
      }
   }
}

static conv_ref_action_t vet_decide(const conv_ref_link_t *link, void *ctx) {
   refs_t *r = ctx;
   int i = 0;
   if (!find_pair(r, link->conv_id, link->msg_id, &i) || !r->conv_ok[i]) {
      r->refused = true;
      return CONV_REF_WORDS; /* past the cap, or not the user's to open */
   }
   return (link->msg_id > 0 && !r->msg_ok[i]) ? CONV_REF_DROP_MSG : CONV_REF_KEEP;
}

/* One check of @p *text's links (conv_refs_vet); @p refused says whether a
 * link became its words. */
static int vet_pass(int user_id, char **text, bool *refused) {
   *refused = false;
   refs_t *r = malloc(sizeof(*r));
   if (r == NULL) {
      return FAILURE;
   }
   collect(*text, r);
   if (r->n == 0) {
      free(r);
      return SUCCESS;
   }
   /* A failed read leaves every pair refused: the links become words. */
   (void)conv_db_refs_lookup(user_id, r->n, r->conv, r->msg, r->conv_ok, r->title, r->msg_ok);
   char *out = conv_refs_rewrite(*text, vet_decide, r);
   *refused = r->refused;
   free(r);
   if (out == NULL) {
      return FAILURE;
   }
   if (strcmp(out, *text) != 0) {
      OLOG_INFO("conv_refs: a reply's conversation links were narrowed to what the user may open");
   }
   free(*text);
   *text = out;
   return SUCCESS;
}

int conv_refs_vet(int user_id, char **text) {
   /* A link turned into its words can leave brackets around it that now make
    * a link no check has seen ([[x](conversation:5)](conversation:9) with 5
    * refused reads [x](conversation:9)), so the check runs again on its own
    * result until a pass turns no link into words.  Each repeat follows a pass
    * that removed a link, so there are never more passes than links. */
   bool refused = text != NULL;
   while (refused && conv_refs_gate(*text)) {
      if (vet_pass(user_id, text, &refused) != SUCCESS) {
         return FAILURE;
      }
   }
   return SUCCESS;
}

/* The `conversation_refs` array of @p r's openable pairs, collected from
 * @p text: NULL for none, or on OOM (the row is then sent without it). */
static json_object *refs_json(const refs_t *r, const char *text) {
   json_object *arr = NULL;
   for (int i = 0; i < r->n; i++) {
      if (!r->conv_ok[i]) {
         continue;
      }
      if (arr == NULL && (arr = json_object_new_array()) == NULL) {
         return NULL;
      }
      json_object *e = json_object_new_object();
      if (e == NULL) {
         json_object_put(arr);
         return NULL;
      }
      char title[CONV_REFS_LABEL_SIZE];
      conv_refs_title_clean(r->title[i], title, sizeof(title));
      json_object_object_add(e, "conversation_id", json_object_new_int64(r->conv[i]));
      if (r->msg[i] > 0) {
         json_object_object_add(e, "msg_id", json_object_new_int64(r->msg[i]));
      }
      json_object_object_add(e, "title", json_object_new_string(title));
      char words[CONV_REFS_WORDS_SIZE];
      conv_refs_words_clean(text + r->words[i], r->words_len[i], words, sizeof(words));
      if (words[0] != '\0') {
         json_object_object_add(e, "words", json_object_new_string(words));
      }
      json_object_array_add(arr, e);
   }
   return arr;
}

struct json_object *conv_refs_derive(int user_id, const char *text) {
   if (user_id <= 0 || !conv_refs_gate(text)) {
      return NULL;
   }
   refs_t *r = malloc(sizeof(*r));
   if (r == NULL) {
      return NULL;
   }
   collect(text, r);
   json_object *arr = NULL;
   if (r->n > 0 && conv_db_refs_lookup(user_id, r->n, r->conv, NULL, r->conv_ok, r->title, NULL) ==
                       AUTH_DB_SUCCESS) {
      arr = refs_json(r, text);
   }
   free(r);
   return arr;
}

/* Row @p i of @p rows: its text when it is an assistant's that may hold a
 * link, else NULL. */
static const char *row_linked_text(json_object *rows, size_t i) {
   json_object *row = json_object_array_get_idx(rows, i);
   json_object *role = NULL;
   json_object *content = NULL;
   if (!json_object_object_get_ex(row, "role", &role) ||
       strcmp(json_object_get_string(role), "assistant") != 0 ||
       !json_object_object_get_ex(row, "content", &content)) {
      return NULL;
   }
   const char *text = json_object_get_string(content);
   return conv_refs_gate(text) ? text : NULL;
}

/* The distinct conversations a load links, and what the database says of each. */
typedef struct {
   int n;
   int cap;
   int64_t *ids;
   bool *ok;
   char (*titles)[CONV_TITLE_MAX];
} load_convs_t;

/* The index of @p id in @p c, or @p c->n when it isn't there. */
static int load_find(const load_convs_t *c, int64_t id) {
   int j = 0;
   while (j < c->n && c->ids[j] != id) {
      j++;
   }
   return j;
}

/* Add @p r's conversations to @p c; false on OOM. */
static bool load_add(load_convs_t *c, const refs_t *r) {
   for (int i = 0; i < r->n; i++) {
      if (load_find(c, r->conv[i]) < c->n) {
         continue;
      }
      if (c->n == c->cap) {
         const int cap = c->cap > 0 ? c->cap * 2 : CONV_REFS_MAX;
         int64_t *ids = realloc(c->ids, (size_t)cap * sizeof(*ids));
         if (ids == NULL) {
            return false;
         }
         c->ids = ids;
         c->cap = cap;
      }
      c->ids[c->n++] = r->conv[i];
   }
   return true;
}

void conv_refs_rows_add(json_object *rows, int user_id) {
   const size_t n = json_object_is_type(rows, json_type_array) ? json_object_array_length(rows) : 0;
   if (user_id <= 0 || n == 0) {
      return;
   }
   refs_t *r = malloc(sizeof(*r));
   load_convs_t c = { 0 };
   bool ok = r != NULL;
   for (size_t i = 0; ok && i < n; i++) {
      const char *text = row_linked_text(rows, i);
      if (text != NULL) {
         collect(text, r);
         ok = load_add(&c, r);
      }
   }
   if (ok && c.n > 0) {
      c.ok = calloc((size_t)c.n, sizeof(*c.ok));
      c.titles = calloc((size_t)c.n, sizeof(*c.titles));
      ok = c.ok != NULL && c.titles != NULL &&
           conv_db_refs_lookup(user_id, c.n, c.ids, NULL, c.ok, c.titles, NULL) == AUTH_DB_SUCCESS;
   }
   for (size_t i = 0; ok && c.n > 0 && i < n; i++) {
      const char *text = row_linked_text(rows, i);
      if (text == NULL) {
         continue;
      }
      collect(text, r);
      for (int k = 0; k < r->n; k++) {
         const int j = load_find(&c, r->conv[k]);
         r->conv_ok[k] = c.ok[j];
         memcpy(r->title[k], c.titles[j], sizeof(r->title[k]));
      }
      json_object *refs = refs_json(r, text);
      if (refs != NULL) {
         json_object_object_add(json_object_array_get_idx(rows, i), "conversation_refs", refs);
      }
   }
   free(c.titles);
   free(c.ok);
   free(c.ids);
   free(r);
}
