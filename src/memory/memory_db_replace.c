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
 * A Replace's hold of the database: one lock hold and one transaction from
 * begin to end.  Begin reads what is there (counts, the copy to save, the
 * entities' photos) and deletes it; the import writes the file's rows inside
 * the same transaction (memory_db_import.c, given the session); end commits,
 * or rolls back to the store as it was.  The session owns the lock and the
 * transaction, so no path can leave either behind.
 */

#define AUTH_DB_INTERNAL_ALLOWED
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "auth/auth_db_internal.h"
#include "logging.h"
#include "memory/memory_db.h"
#include "memory/memory_db_export.h"
#include "memory/memory_db_import.h"
#include "memory/memory_db_internal.h"

#define REPLACE_TAG "memory_replace"
#define MS_PER_SEC 1000
#define NS_PER_MS 1000000

/* An entity's photo, carried to the entity of the same canonical name. */
typedef struct {
   char *canonical;
   char *photo_id;
} replace_photo_t;

struct memory_db_import_session {
   int user_id;
   struct timespec locked_at; /* when the lock was taken (the hold's start) */
   replace_photo_t *photos;
   int n_photos;
};

static const char COUNTS_SQL[] =
    "SELECT (SELECT COUNT(*) FROM memory_facts WHERE user_id = ?1 AND superseded_by IS NULL "
    "AND note_doc_id IS NULL), "
    "(SELECT COUNT(*) FROM memory_preferences WHERE user_id = ?1), "
    "(SELECT COUNT(*) FROM memory_entities WHERE user_id = ?1), "
    "(SELECT COUNT(*) FROM memory_relations WHERE user_id = ?1), "
    "(SELECT COUNT(*) FROM memory_summaries WHERE user_id = ?1 AND created_at >= ?2), "
    "(SELECT COUNT(*) FROM contacts WHERE user_id = ?1)";
static const char PHOTOS_SQL[] = "SELECT canonical_name, photo_id FROM memory_entities "
                                 "WHERE user_id = ?1 AND photo_id IS NOT NULL";
static const char PHOTO_BACK_SQL[] =
    "UPDATE memory_entities SET photo_id = ?3 WHERE user_id = ?1 AND canonical_name = ?2 AND "
    "photo_id IS NULL";

/* A user's copy mark: system_metadata (daemon state as key and value), one
 * key per user, there only from a Replace's commit until its copy is in
 * place (or the next start). */
#define COPY_MARK_KEY_FMT "memory_replace_copy_u%d"
#define COPY_MARK_KEY_MAX 48
#define COPY_MARK_LIKE "memory_replace_copy_u%"

static void copy_mark_key(int user_id, char *key, size_t size) {
   snprintf(key, size, COPY_MARK_KEY_FMT, user_id);
}

static bool counts_locked(int user_id, memory_replace_counts_t *out) {
   memset(out, 0, sizeof(*out));
   sqlite3_stmt *st = NULL;
   if (sqlite3_prepare_v2(s_db.db, COUNTS_SQL, -1, &st, NULL) != SQLITE_OK) {
      return false;
   }
   sqlite3_bind_int(st, 1, user_id);
   /* As the copy holds them: summaries past the retention aren't in it. */
   sqlite3_bind_int64(st, 2, memory_db_export_summary_cutoff());
   const bool ok = sqlite3_step(st) == SQLITE_ROW;
   if (ok) {
      out->facts = sqlite3_column_int(st, 0);
      out->preferences = sqlite3_column_int(st, 1);
      out->entities = sqlite3_column_int(st, 2);
      out->relations = sqlite3_column_int(st, 3);
      out->summaries = sqlite3_column_int(st, 4);
      out->contacts = sqlite3_column_int(st, 5);
   }
   sqlite3_finalize(st);
   return ok;
}

int memory_db_replace_counts(int user_id, memory_replace_counts_t *out) {
   if (user_id <= 0 || !out) {
      return MEMORY_DB_FAILURE;
   }
   AUTH_DB_LOCK_OR_FAIL();
   const bool ok = counts_locked(user_id, out);
   AUTH_DB_UNLOCK();
   return ok ? MEMORY_DB_SUCCESS : MEMORY_DB_FAILURE;
}

static void session_free(memory_db_import_session_t *s) {
   for (int i = 0; i < s->n_photos; i++) {
      free(s->photos[i].canonical);
      free(s->photos[i].photo_id);
   }
   free(s->photos);
   free(s);
}

/* The user's entities' photos, by canonical name, into @p s. */
static bool read_photos_locked(memory_db_import_session_t *s) {
   sqlite3_stmt *st = NULL;
   if (sqlite3_prepare_v2(s_db.db, PHOTOS_SQL, -1, &st, NULL) != SQLITE_OK) {
      return false;
   }
   sqlite3_bind_int(st, 1, s->user_id);
   bool ok = true;
   int rc = SQLITE_DONE;
   while (ok && (rc = sqlite3_step(st)) == SQLITE_ROW) {
      replace_photo_t *more = realloc(s->photos, (size_t)(s->n_photos + 1) * sizeof(*more));
      ok = more != NULL;
      if (!ok) {
         break;
      }
      s->photos = more;
      replace_photo_t *p = &s->photos[s->n_photos];
      p->canonical = strdup((const char *)sqlite3_column_text(st, 0));
      p->photo_id = strdup((const char *)sqlite3_column_text(st, 1));
      ok = p->canonical && p->photo_id;
      s->n_photos++; /* freed with the session either way */
   }
   sqlite3_finalize(st);
   return ok && rc == SQLITE_DONE; /* a read that stopped on an error is no list */
}

int memory_db_replace_begin(int user_id,
                            memory_export_snapshot_t *before,
                            memory_replace_counts_t *removes,
                            memory_db_import_session_t **out) {
   *out = NULL;
   if (before) {
      memset(before, 0, sizeof(*before));
   }
   memory_db_import_session_t *s = user_id > 0 ? calloc(1, sizeof(*s)) : NULL;
   if (!s) {
      return MEMORY_DB_FAILURE;
   }
   s->user_id = user_id;
   pthread_mutex_lock(&s_db.mutex);
   clock_gettime(CLOCK_MONOTONIC, &s->locked_at);
   if (!s_db.initialized || auth_db_txn_begin_locked(REPLACE_TAG) != AUTH_DB_SUCCESS) {
      AUTH_DB_UNLOCK();
      session_free(s);
      return MEMORY_DB_FAILURE;
   }
   /* What is there, read in the same hold as its delete: nothing stored in
    * between can be missed by the copy and then deleted. */
   bool ok = (!removes || counts_locked(user_id, removes)) &&
             (!before || memory_db_export_snapshot_locked(user_id, before) == MEMORY_DB_SUCCESS) &&
             read_photos_locked(s) &&
             memory_db_internal_delete_user_memories_locked(
                 user_id, MEMORY_DELETE_KEEP_FORGOTTEN | MEMORY_DELETE_KEEP_MARKS) ==
                 MEMORY_DB_SUCCESS;
   if (!ok) {
      OLOG_ERROR(REPLACE_TAG ": user %d's memory couldn't be read and cleared", user_id);
      (void)auth_db_txn_end_locked(AUTH_DB_FAILURE, REPLACE_TAG);
      AUTH_DB_UNLOCK();
      if (before) {
         memory_db_export_snapshot_free(before);
      }
      session_free(s);
      return MEMORY_DB_FAILURE;
   }
   *out = s; /* the lock and the transaction are the session's now */
   return MEMORY_DB_SUCCESS;
}

int memory_db_replace_mark_copy(memory_db_import_session_t *s, const char *token) {
   if (!s || !token || memory_db_import_session_lost(s)) {
      return MEMORY_DB_FAILURE;
   }
   char key[COPY_MARK_KEY_MAX];
   copy_mark_key(s->user_id, key, sizeof(key));
   sqlite3_stmt *st = NULL;
   bool ok = sqlite3_prepare_v2(
                 s_db.db, "INSERT OR REPLACE INTO system_metadata (key, value) VALUES (?1, ?2)", -1,
                 &st, NULL) == SQLITE_OK;
   if (ok) {
      sqlite3_bind_text(st, 1, key, -1, SQLITE_STATIC);
      sqlite3_bind_text(st, 2, token, -1, SQLITE_STATIC);
      ok = sqlite3_step(st) == SQLITE_DONE;
   }
   sqlite3_finalize(st);
   return ok && !memory_db_import_session_lost(s) ? MEMORY_DB_SUCCESS : MEMORY_DB_FAILURE;
}

int memory_db_replace_copy_mark(int user_id, char *token, size_t size) {
   token[0] = '\0';
   char key[COPY_MARK_KEY_MAX];
   copy_mark_key(user_id, key, sizeof(key));
   AUTH_DB_LOCK_OR_RETURN(MEMORY_DB_FAILURE);
   sqlite3_stmt *st = NULL;
   int rc = sqlite3_prepare_v2(s_db.db, "SELECT value FROM system_metadata WHERE key = ?1", -1, &st,
                               NULL);
   if (rc == SQLITE_OK) {
      sqlite3_bind_text(st, 1, key, -1, SQLITE_STATIC);
      rc = sqlite3_step(st);
      if (rc == SQLITE_ROW) {
         const unsigned char *v = sqlite3_column_text(st, 0);
         snprintf(token, size, "%s", v ? (const char *)v : "");
      }
   }
   sqlite3_finalize(st);
   AUTH_DB_UNLOCK();
   return rc == SQLITE_ROW || rc == SQLITE_DONE ? MEMORY_DB_SUCCESS : MEMORY_DB_FAILURE;
}

int memory_db_replace_clear_marks(int user_id) {
   char key[COPY_MARK_KEY_MAX];
   copy_mark_key(user_id, key, sizeof(key));
   AUTH_DB_LOCK_OR_RETURN(MEMORY_DB_FAILURE);
   sqlite3_stmt *st = NULL;
   int rc = sqlite3_prepare_v2(s_db.db,
                               user_id > 0 ? "DELETE FROM system_metadata WHERE key = ?1"
                                           : "DELETE FROM system_metadata WHERE key LIKE ?1",
                               -1, &st, NULL);
   if (rc == SQLITE_OK) {
      sqlite3_bind_text(st, 1, user_id > 0 ? key : COPY_MARK_LIKE, -1, SQLITE_STATIC);
      rc = sqlite3_step(st);
   }
   sqlite3_finalize(st);
   AUTH_DB_UNLOCK();
   return rc == SQLITE_DONE ? MEMORY_DB_SUCCESS : MEMORY_DB_FAILURE;
}

int memory_db_replace_pictured(int user_id,
                               const char *const *canonical,
                               const char *const *photo,
                               int n,
                               bool *out) {
   if (user_id <= 0 || n < 0) {
      return MEMORY_DB_FAILURE;
   }
   AUTH_DB_LOCK_OR_RETURN(MEMORY_DB_FAILURE);
   sqlite3_stmt *by_name = NULL;
   sqlite3_stmt *image = NULL;
   int rc = sqlite3_prepare_v2(s_db.db,
                               "SELECT 1 FROM memory_entities WHERE user_id = ?1 AND "
                               "canonical_name = ?2 AND photo_id IS NOT NULL",
                               -1, &by_name, NULL);
   if (rc == SQLITE_OK) {
      rc = sqlite3_prepare_v2(s_db.db, "SELECT 1 FROM images WHERE id = ?2 AND user_id = ?1", -1,
                              &image, NULL);
   }
   for (int i = 0; rc == SQLITE_OK && i < n; i++) {
      out[i] = false;
      sqlite3_stmt *const pick[2] = { photo[i] ? image : NULL, by_name };
      const char *const value[2] = { photo[i], canonical[i] };
      for (int k = 0; k < 2 && !out[i] && rc == SQLITE_OK; k++) {
         if (!pick[k] || !value[k]) {
            continue;
         }
         sqlite3_reset(pick[k]);
         sqlite3_bind_int(pick[k], 1, user_id);
         sqlite3_bind_text(pick[k], 2, value[k], -1, SQLITE_STATIC);
         const int step = sqlite3_step(pick[k]);
         out[i] = step == SQLITE_ROW;
         rc = step == SQLITE_ROW || step == SQLITE_DONE ? SQLITE_OK : step;
      }
   }
   sqlite3_finalize(by_name);
   sqlite3_finalize(image);
   AUTH_DB_UNLOCK();
   return rc == SQLITE_OK ? MEMORY_DB_SUCCESS : MEMORY_DB_FAILURE;
}

bool memory_db_import_session_lost(const memory_db_import_session_t *s) {
   /* With the session's transaction open the connection isn't in autocommit;
    * when it is, SQLite ended the transaction (an I/O error, a full disk, a
    * ROLLBACK a trigger raised) and undid all of it. */
   return s && sqlite3_get_autocommit(s_db.db);
}

int memory_db_replace_photos(memory_db_import_session_t *s, int *carried) {
   *carried = 0;
   sqlite3_stmt *st = NULL;
   if (memory_db_import_session_lost(s)) {
      return MEMORY_DB_FAILURE;
   }
   if (s->n_photos == 0) {
      return MEMORY_DB_SUCCESS;
   }
   if (sqlite3_prepare_v2(s_db.db, PHOTO_BACK_SQL, -1, &st, NULL) != SQLITE_OK) {
      return MEMORY_DB_FAILURE;
   }
   bool ok = true;
   for (int i = 0; ok && i < s->n_photos && !memory_db_import_session_lost(s); i++) {
      sqlite3_reset(st);
      sqlite3_bind_int(st, 1, s->user_id);
      sqlite3_bind_text(st, 2, s->photos[i].canonical, -1, SQLITE_STATIC);
      sqlite3_bind_text(st, 3, s->photos[i].photo_id, -1, SQLITE_STATIC);
      ok = sqlite3_step(st) == SQLITE_DONE;
      *carried += ok ? sqlite3_changes(s_db.db) : 0;
   }
   sqlite3_finalize(st);
   return ok && !memory_db_import_session_lost(s) ? MEMORY_DB_SUCCESS : MEMORY_DB_FAILURE;
}

int memory_db_replace_end(memory_db_import_session_t *s, bool commit, int64_t *held_ms) {
   if (held_ms) {
      *held_ms = 0;
   }
   if (!s) {
      return MEMORY_DB_FAILURE;
   }
   const int user_id = s->user_id;
   /* A transaction SQLite already ended is never committed (there is none:
    * COMMIT would fail, and nothing after it is the Replace's). */
   const bool lost = memory_db_import_session_lost(s);
   const int rc = lost ? AUTH_DB_FAILURE
                       : auth_db_txn_end_locked(commit ? AUTH_DB_SUCCESS : AUTH_DB_FAILURE,
                                                REPLACE_TAG);
   AUTH_DB_UNLOCK();
   struct timespec now;
   clock_gettime(CLOCK_MONOTONIC, &now);
   if (held_ms) {
      *held_ms = (int64_t)(now.tv_sec - s->locked_at.tv_sec) * MS_PER_SEC +
                 (now.tv_nsec - s->locked_at.tv_nsec) / NS_PER_MS;
   }
   session_free(s);
   if (commit && rc != AUTH_DB_SUCCESS) {
      OLOG_ERROR(REPLACE_TAG ": user %d's Replace didn't commit%s; memory as it was", user_id,
                 lost ? " (the database ended its transaction)" : "");
   }
   return commit && rc == AUTH_DB_SUCCESS ? MEMORY_DB_SUCCESS : MEMORY_DB_FAILURE;
}
