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
 * What a user forgot, for an extraction of a batch said before the forget:
 * loaded (memory_forgotten_load), then what the extraction returned is checked
 * against it by the consolidator (memory_forgotten_near, memory_forgotten_names).
 * Written by memory_db_fact_forget.
 */

#define AUTH_DB_INTERNAL_ALLOWED

#include "memory/memory_forgotten.h"

#include <stdlib.h>
#include <string.h>

#include "auth/auth_db_internal.h"
#include "dawn_error.h"
#include "logging.h"
#include "memory/memory_db.h"
#include "memory/memory_embeddings.h"
#include "memory/memory_similarity.h"
#include "utils/string_utils.h"

int memory_forgotten_load(int user_id,
                          int64_t conversation_id,
                          int64_t first_id,
                          int64_t since,
                          memory_forgotten_list_t *out) {
   memset(out, 0, sizeof(*out));
   if (user_id <= 0 || (first_id <= 0 && conversation_id <= 0 && since <= 0)) {
      return MEMORY_DB_SUCCESS; /* nothing saved: nothing said before a forget */
   }
   AUTH_DB_LOCK_OR_RETURN(MEMORY_DB_FAILURE);
   sqlite3_stmt *st = NULL;
   int rc = SQLITE_ERROR;
   int cap = 0;
   bool ok = true;
   if (sqlite3_prepare_v2(s_db.db,
                          "SELECT id, fact_text, forget_msg_id FROM memory_forgotten WHERE "
                          "user_id = ?1 AND CASE WHEN ?3 > 0 THEN forget_msg_id >= ?3 "
                          "WHEN ?2 > 0 THEN "
                          /* A history without row ids: its conversation's rows not
                           * extracted yet (none: nothing is loaded)... */
                          "forget_msg_id >= (SELECT MIN(m.id) FROM messages m JOIN conversations "
                          "c ON c.id = m.conversation_id WHERE c.id = ?2 AND c.user_id = ?1 AND "
                          "m.kind IS NULL AND m.id > c.last_extracted_msg_id) "
                          /* ...or, with no conversation (never saved), what was
                           * forgotten since it began. */
                          "ELSE created_at >= ?4 END ORDER BY forget_msg_id DESC, id DESC",
                          -1, &st, NULL) == SQLITE_OK) {
      sqlite3_bind_int(st, 1, user_id);
      sqlite3_bind_int64(st, 2, conversation_id);
      sqlite3_bind_int64(st, 3, first_id > 0 ? first_id : 0);
      sqlite3_bind_int64(st, 4, since > 0 ? since : INT64_MAX);
      while (ok && (rc = sqlite3_step(st)) == SQLITE_ROW) {
         if (out->count == cap) {
            const int grown = cap ? cap * 2 : 16;
            memory_forgotten_t *more = realloc(out->items, (size_t)grown * sizeof(*more));
            ok = more != NULL;
            if (!ok) {
               break;
            }
            out->items = more;
            cap = grown;
         }
         memory_forgotten_t *f = &out->items[out->count++];
         memset(f, 0, sizeof(*f));
         f->id = sqlite3_column_int64(st, 0);
         const char *text = (const char *)sqlite3_column_text(st, 1);
         safe_strscpy(f->text, text ? text : "");
         f->forget_msg_id = sqlite3_column_int64(st, 2);
      }
   }
   sqlite3_finalize(st);
   AUTH_DB_UNLOCK();
   out->user_id = user_id;
   if (!ok || rc != SQLITE_DONE) {
      OLOG_ERROR("memory_db: loading forgotten facts for user %d failed", user_id);
      free(out->items);
      memset(out, 0, sizeof(*out));
      return MEMORY_DB_FAILURE;
   }
   return MEMORY_DB_SUCCESS;
}

void memory_forgotten_free(memory_forgotten_list_t *list) {
   if (!list) {
      return;
   }
   for (int i = 0; i < list->count; i++) {
      free(list->items[i].embedding);
   }
   free(list->items);
   list->items = NULL;
   list->count = 0;
}

static bool same_text(const char *a, const char *b) {
   char *fa = memory_text_fold(a);
   char *fb = memory_text_fold(b);
   const bool same = fa && fb && strcmp(fa, fb) == 0;
   free(fa);
   free(fb);
   return same;
}

/* Whether @p text is, word for word, a forgotten fact. */
static bool names_forgotten(const memory_forgotten_list_t *list, const char *text) {
   for (int i = 0; text && i < list->count; i++) {
      if (!list->items[i].known && same_text(text, list->items[i].text)) {
         return true;
      }
   }
   return false;
}

/* @p f's embedding, made on first use (the provider may be remote). */
static void embed_item(memory_forgotten_t *f) {
   if (f->embedded) {
      return;
   }
   f->embedded = true;
   float vec[MAX_EMBEDDING_DIMS];
   int dims = 0;
   if (memory_embeddings_embed(f->text, vec, &dims) != SUCCESS || dims <= 0) {
      return;
   }
   f->embedding = malloc((size_t)dims * sizeof(float));
   if (f->embedding) {
      memcpy(f->embedding, vec, (size_t)dims * sizeof(float));
      f->dims = dims;
      f->norm = memory_embeddings_l2_norm(vec, dims);
   }
}

/* Whether @p text is close to a forgotten fact (any, without embeddings);
 * marks the ones it is close to as asked about. */
static bool is_candidate(memory_forgotten_list_t *list, const char *text) {
   float vec[MAX_EMBEDDING_DIMS];
   int dims = 0;
   const bool embedded = memory_embeddings_available() &&
                         memory_embeddings_embed(text, vec, &dims) == SUCCESS && dims > 0;
   const float norm = embedded ? memory_embeddings_l2_norm(vec, dims) : 0.0f;
   bool close = false;
   for (int i = 0; i < list->count; i++) {
      memory_forgotten_t *f = &list->items[i];
      if (f->known) {
         continue;
      }
      if (embedded && norm > 0.0f) {
         embed_item(f);
      }
      /* Without a vector on either side there is nothing to rule it out. */
      if (!embedded || norm <= 0.0f || !f->embedding || f->dims != dims || f->norm <= 0.0f ||
          memory_embeddings_cosine_with_norms(vec, f->embedding, dims, norm, f->norm) >=
              MEMORY_FORGOTTEN_CANDIDATE) {
         f->asked = true;
         close = true;
      }
   }
   return close;
}

void memory_forgotten_prepare(memory_forgotten_list_t *list) {
   /* One copy of a fact deleted while another is kept: still known, so what
    * says it isn't dropped. */
   for (int i = 0; list && i < list->count; i++) {
      memory_forgotten_t *f = &list->items[i];
      f->asked = false;
      if (!f->embedded && memory_embeddings_available()) {
         embed_item(f);
         int64_t live = 0;
         float score = 0.0f;
         if (f->embedding) {
            memory_embeddings_nearest_fact(list->user_id, f->embedding, f->dims,
                                           MEMORY_FORGOTTEN_STILL_KNOWN, &live, &score);
         }
         f->known = live > 0;
      }
   }
}

bool memory_forgotten_near(memory_forgotten_list_t *list, const char *text) {
   return list && text && list->count > 0 && is_candidate(list, text);
}

bool memory_forgotten_names(const memory_forgotten_list_t *list, const char *text) {
   return list && names_forgotten(list, text);
}

void memory_forgotten_saved(int user_id, int64_t since, int64_t conv_id) {
   if (user_id <= 0 || conv_id <= 0) {
      return;
   }
   AUTH_DB_LOCK_OR_RETURN_VOID();
   sqlite3_stmt *st = NULL;
   if (sqlite3_prepare_v2(s_db.db,
                          "UPDATE memory_forgotten SET forget_msg_id = MAX(forget_msg_id, "
                          "(SELECT COALESCE(MAX(m.id), 0) FROM messages m WHERE "
                          "m.conversation_id = ?3 AND m.kind IS NULL)) WHERE user_id = ?1 AND "
                          "created_at >= ?2",
                          -1, &st, NULL) == SQLITE_OK) {
      sqlite3_bind_int(st, 1, user_id);
      sqlite3_bind_int64(st, 2, since);
      sqlite3_bind_int64(st, 3, conv_id);
      if (sqlite3_step(st) != SQLITE_DONE) {
         OLOG_WARNING("memory: moving forgets past conversation %lld failed: %s",
                      (long long)conv_id, sqlite3_errmsg(s_db.db));
      }
   }
   sqlite3_finalize(st);
   AUTH_DB_UNLOCK();
}

int memory_forgotten_sweep(int64_t older_than) {
   AUTH_DB_LOCK_OR_RETURN(0);
   /* Read by no extraction any more: none of the user's messages is from
    * before the forget (those conversations deleted).  A young one may still
    * be moved past a voice session's save (memory_forgotten_saved). */
   sqlite3_stmt *st = NULL;
   int removed = 0;
   int rc = sqlite3_prepare_v2(s_db.db,
                               "DELETE FROM memory_forgotten WHERE created_at < ?1 AND "
                               "forget_msg_id < COALESCE((SELECT MIN(m.id) FROM conversations c "
                               "JOIN messages m ON m.conversation_id = c.id WHERE c.user_id = "
                               "memory_forgotten.user_id AND m.kind IS NULL), forget_msg_id + 1)",
                               -1, &st, NULL);
   if (rc == SQLITE_OK) {
      sqlite3_bind_int64(st, 1, older_than);
      rc = sqlite3_step(st);
      removed = rc == SQLITE_DONE ? sqlite3_changes(s_db.db) : 0;
   }
   if (rc != SQLITE_DONE) {
      OLOG_WARNING("memory: sweeping forgotten-fact records failed: %s", sqlite3_errmsg(s_db.db));
   }
   sqlite3_finalize(st);
   AUTH_DB_UNLOCK();
   if (removed > 0) {
      OLOG_INFO("memory: %d forgotten fact record(s) no conversation reads removed", removed);
   }
   return removed;
}
