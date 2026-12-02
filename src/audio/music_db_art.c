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
 * Album art in the local scan: a folder's art signature and its record, and
 * the cover each track takes.  Shares the scan's connection and lock
 * (g_music_db_mutex, held in the scan's transaction).
 */

#include <dirent.h>
#include <fcntl.h>
#include <pthread.h>
#include <sqlite3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "audio/audio_decoder.h"
#include "audio/music_art.h"
#include "audio/music_db.h"
#include "audio/music_db_internal.h"
#include "audio/music_source.h"
#include "dawn_error.h"
#include "logging.h"
#include "utils/string_utils.h"

/* Mixing constants for a folder's art signature (splitmix64's) */
#define ART_SIG_MUL_A 0x9E3779B97F4A7C15ULL
#define ART_SIG_MUL_B 0xBF58476D1CE4E5B9ULL
#define ART_SIG_MUL_C 0x94D049BB133111EBULL
#define NSEC_PER_SEC 1000000000LL

static uint64_t art_sig_mix(uint64_t x) {
   x = (x ^ (x >> 30)) * ART_SIG_MUL_B;
   x = (x ^ (x >> 27)) * ART_SIG_MUL_C;
   return x ^ (x >> 31);
}

/* What a folder's art depends on: the name, size and modification time of each
 * track and cover file in it, combined so the order they are listed in doesn't
 * matter.  It changes when a cover is added, removed or replaced in place, or
 * a track is retagged; not for other files (Thumbs.db).  0 if the folder can't
 * be read. */
static uint64_t folder_art_signature(const char *dir_path) {
   DIR *dir = opendir(dir_path);
   if (!dir) {
      return 0;
   }
   uint64_t sig = ART_SIG_MUL_A;
   int dfd = dirfd(dir);
   struct dirent *e;
   while ((e = readdir(dir)) != NULL) {
      struct stat st;
      if (!(music_db_is_audio_name(e->d_name) || music_art_is_cover_name(e->d_name)) || dfd < 0 ||
          fstatat(dfd, e->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0 || !S_ISREG(st.st_mode)) {
         continue;
      }
      uint64_t h = ART_SIG_MUL_A;
      for (const unsigned char *c = (const unsigned char *)e->d_name; *c; c++) {
         h = art_sig_mix(h ^ *c);
      }
      uint64_t mtime_ns = (uint64_t)st.st_mtim.tv_sec * NSEC_PER_SEC + (uint64_t)st.st_mtim.tv_nsec;
      sig += art_sig_mix(h ^ art_sig_mix(mtime_ns ^ art_sig_mix((uint64_t)st.st_size)));
   }
   closedir(dir);
   return sig;
}

/* A folder's art signatures as the last scan recorded them; false if none */
static bool get_folder_record(const char *path, uint64_t *art_sig, uint64_t *album_sig) {
   sqlite3_stmt *stmt = NULL;
   bool found = false;
   if (sqlite3_prepare_v2(g_music_db, "SELECT art_sig, album_sig FROM music_folders WHERE path = ?",
                          -1, &stmt, NULL) != SQLITE_OK) {
      return false;
   }
   sqlite3_bind_text(stmt, 1, path, -1, SQLITE_STATIC);
   if (sqlite3_step(stmt) == SQLITE_ROW) {
      *art_sig = (uint64_t)sqlite3_column_int64(stmt, 0);
      *album_sig = (uint64_t)sqlite3_column_int64(stmt, 1);
      found = true;
   }
   sqlite3_finalize(stmt);
   return found;
}

static void set_folder_record(const char *path, uint64_t art_sig, uint64_t album_sig) {
   sqlite3_stmt *stmt = NULL;
   int rc = sqlite3_prepare_v2(g_music_db,
                               "INSERT OR REPLACE INTO music_folders (path, art_sig, album_sig) "
                               "VALUES (?, ?, ?)",
                               -1, &stmt, NULL);
   if (rc == SQLITE_OK) {
      sqlite3_bind_text(stmt, 1, path, -1, SQLITE_STATIC);
      sqlite3_bind_int64(stmt, 2, (sqlite3_int64)art_sig);
      sqlite3_bind_int64(stmt, 3, (sqlite3_int64)album_sig);
      rc = sqlite3_step(stmt);
   }
   sqlite3_finalize(stmt);
   if (rc != SQLITE_DONE) {
      /* Harmless but costly: the folder's art is picked again every scan */
      OLOG_WARNING("Music scan: can't record folder %s: %s", path, sqlite3_errmsg(g_music_db));
   }
}

static int audio_file_filter(const struct dirent *e) {
   return e->d_type != DT_LNK && music_db_is_audio_name(e->d_name);
}

/* The first picture embedded in a folder's tracks, by file name: the cover of
 * its tracks that carry none (an album where only some tracks were tagged).
 * Called by the scan, which holds g_music_db_mutex in its transaction. */
static int folder_embedded_art(const char *folder, char name[MUSIC_ART_NAME_MAX]) {
   name[0] = '\0';
   struct dirent **list = NULL;
   int n = scandir(folder, &list, audio_file_filter, alphasort);
   if (n < 0) {
      return FAILURE;
   }
   int result = MUSIC_ART_NONE;
   for (int i = 0; i < n && result == MUSIC_ART_NONE; i++) {
      char path[MUSIC_DB_PATH_MAX];
      if (snprintf(path, sizeof(path), "%s/%s", folder, list[i]->d_name) >= (int)sizeof(path)) {
         continue;
      }
      audio_metadata_t meta;
      audio_picture_t pic;
      audio_decoder_get_metadata(path, &meta, &pic);
      if (pic.data) {
         /* SUCCESS, or FAILURE to write the cache (the scan tries the folder again) */
         int rc = music_art_store(pic.data, pic.size, name);
         if (rc != MUSIC_ART_SKIPPED) {
            result = rc;
         }
      }
      audio_picture_free(&pic);
      /* A large folder with no pictures is read whole: let searches in */
      music_db_scan_yield_if_due();
   }
   for (int i = 0; i < n; i++) {
      free(list[i]);
   }
   free(list);
   return result;
}

static const char *folder_art(music_folder_cover_t *fa) {
   if (!fa->looked) {
      fa->looked = true;
      int rc = fa->find(fa->path, fa->name);
      fa->failed = rc == FAILURE;
      if (rc != SUCCESS) {
         fa->name[0] = '\0';
      }
   }
   return fa->name;
}

void music_folder_art_begin(music_folder_art_t *fa, const char *dir_path) {
   memset(fa, 0, sizeof(*fa));
   /* A disc folder ("CD1", "Disc 2") takes its album folder's cover too */
   char probe[MUSIC_DB_PATH_MAX];
   uint32_t disc = 0;
   if (snprintf(probe, sizeof(probe), "%s/-", dir_path) < (int)sizeof(probe)) {
      music_db_album_folder(probe, fa->album_dir, sizeof(fa->album_dir), &disc);
   }
   if (strcmp(fa->album_dir, dir_path) == 0) {
      fa->album_dir[0] = '\0';
   }
   fa->dir_path = dir_path;
   fa->embedded = (music_folder_cover_t){ .path = dir_path, .find = folder_embedded_art };
   fa->named = (music_folder_cover_t){ .path = dir_path, .find = music_art_from_folder };
   fa->album = (music_folder_cover_t){ .path = fa->album_dir, .find = music_art_from_folder };

   /* A folder whose covers or tracks changed since the last scan, or whose
    * album folder's did, has every track's art picked again: a track without a
    * picture may take another track's or a cover file's */
   fa->art_sig = folder_art_signature(dir_path);
   fa->album_sig = fa->album_dir[0] ? folder_art_signature(fa->album_dir) : 0;
   uint64_t stored_art_sig = 0;
   uint64_t stored_album_sig = 0;
   fa->stale = !get_folder_record(dir_path, &stored_art_sig, &stored_album_sig) ||
               stored_art_sig != fa->art_sig || stored_album_sig != fa->album_sig;
}

int music_folder_art_pick(music_folder_art_t *fa,
                          const audio_picture_t *pic,
                          char art[MUSIC_ART_NAME_MAX]) {
   int rc = pic->data ? music_art_store(pic->data, pic->size, art) : MUSIC_ART_SKIPPED;
   if (rc != MUSIC_ART_SKIPPED) {
      return rc;
   }
   music_folder_cover_t *order[] = { &fa->embedded, &fa->named,
                                     fa->album_dir[0] ? &fa->album : NULL };
   art[0] = '\0';
   for (size_t i = 0; i < sizeof(order) / sizeof(order[0]) && !art[0]; i++) {
      if (order[i]) {
         snprintf(art, MUSIC_ART_NAME_MAX, "%s", folder_art(order[i]));
         if (order[i]->failed) {
            return FAILURE;
         }
      }
   }
   return SUCCESS;
}

void music_folder_art_end(music_folder_art_t *fa) {
   if (fa->stale && !fa->incomplete) {
      set_folder_record(fa->dir_path, fa->art_sig, fa->album_sig);
   }
}

/* Strings a list starts with room for (it doubles) */
#define TEXT_LIST_INITIAL 256

int music_db_text_list(sqlite3_stmt *stmt, char ***list_out, size_t *count_out) {
   char **list = NULL;
   size_t count = 0;
   size_t cap = 0;
   int rc;
   while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
      const char *text = (const char *)sqlite3_column_text(stmt, 0);
      if (!text) {
         continue;
      }
      if (count == cap) {
         size_t grown_cap = cap ? cap * 2 : TEXT_LIST_INITIAL;
         char **grown = realloc(list, grown_cap * sizeof(*grown));
         if (!grown) {
            break;
         }
         list = grown;
         cap = grown_cap;
      }
      if (!(list[count] = strdup(text))) {
         break;
      }
      count++;
   }
   if (rc != SQLITE_DONE) {
      music_db_text_list_free(list, count);
      list = NULL;
      count = 0;
   }
   *list_out = list;
   *count_out = count;
   return rc == SQLITE_DONE ? SUCCESS : FAILURE;
}

void music_db_text_list_free(char **list, size_t count) {
   for (size_t i = 0; i < count; i++) {
      free(list[i]);
   }
   free(list);
}

/*
 * Rows naming a cover the cache no longer has (the cache was deleted, or an
 * older music.db restored) get it again: their art is cleared, so a Plex row's
 * thumb is fetched at the next sync, and a local row's stored mtime is reset,
 * so the next scan reads the file as new.  Only a file plainly gone counts:
 * a cache that can't be checked resets nothing.
 */
static void forget_missing_art(char **names, size_t count) {
   int missing = 0;
   pthread_mutex_lock(&g_music_db_mutex);
   sqlite3_stmt *stmt = NULL;
   if (g_music_db_initialized &&
       sqlite3_prepare_v2(g_music_db,
                          "UPDATE music_metadata SET art = NULL, "
                          "mtime = CASE WHEN source = ? THEN 0 ELSE mtime END WHERE art = ?",
                          -1, &stmt, NULL) == SQLITE_OK) {
      for (size_t i = 0; i < count; i++) {
         if (music_art_check(names[i]) != MUSIC_ART_NONE) {
            continue;
         }
         sqlite3_bind_int(stmt, 1, MUSIC_SOURCE_LOCAL);
         sqlite3_bind_text(stmt, 2, names[i], -1, SQLITE_STATIC);
         if (sqlite3_step(stmt) == SQLITE_DONE) {
            missing++;
         }
         sqlite3_reset(stmt);
      }
   }
   sqlite3_finalize(stmt);
   if (missing > 0) {
      music_db_library_changed();
   }
   pthread_mutex_unlock(&g_music_db_mutex);
   if (missing > 0) {
      OLOG_WARNING("Album art: %d cover%s missing from the cache; the next scan finds %s again",
                   missing, missing == 1 ? "" : "s", missing == 1 ? "it" : "them");
   }
}

int music_db_art_sweep(void) {
   pthread_mutex_lock(&g_music_db_mutex);
   if (!g_music_db_initialized) {
      pthread_mutex_unlock(&g_music_db_mutex);
      return FAILURE;
   }
   /* Every name in use, or no sweep: a partial list would remove art in use */
   char **names = NULL;
   size_t count = 0;
   int listed = FAILURE;
   sqlite3_stmt *stmt = NULL;
   if (sqlite3_prepare_v2(g_music_db,
                          "SELECT DISTINCT art FROM music_metadata WHERE art IS NOT NULL "
                          "ORDER BY art",
                          -1, &stmt, NULL) == SQLITE_OK) {
      listed = music_db_text_list(stmt, &names, &count);
   }
   sqlite3_finalize(stmt);
   pthread_mutex_unlock(&g_music_db_mutex);

   int result = FAILURE;
   if (listed == SUCCESS) {
      forget_missing_art(names, count);
      int removed = 0;
      result = music_art_sweep((const char *const *)names, count, &removed);
      if (removed > 0) {
         OLOG_INFO("Album art: removed %d unused image%s", removed, removed == 1 ? "" : "s");
      }
   } else {
      OLOG_WARNING("Album art: couldn't list the art in use; nothing removed");
   }
   music_db_text_list_free(names, count);
   return result;
}

/* =============================================================================
 * Covers by path, for music frames
 * ============================================================================= */

/* A read-only connection of its own: in WAL mode a reader never waits for the
 * scan's write transaction, so a frame built under the WebUI's connection
 * registry lock never waits behind a scan.  s_reader_mutex is a leaf: held
 * only across these reads. */
static sqlite3 *s_reader;
static pthread_mutex_t s_reader_mutex = PTHREAD_MUTEX_INITIALIZER;

void music_db_art_reader_open(const char *db_path) {
   pthread_mutex_lock(&s_reader_mutex);
   if (!s_reader && sqlite3_open_v2(db_path, &s_reader, SQLITE_OPEN_READONLY, NULL) != SQLITE_OK) {
      OLOG_WARNING("Album art: can't open %s to read covers: %s", db_path,
                   s_reader ? sqlite3_errmsg(s_reader) : "out of memory");
      sqlite3_close(s_reader);
      s_reader = NULL;
   }
   pthread_mutex_unlock(&s_reader_mutex);
}

void music_db_art_reader_close(void) {
   pthread_mutex_lock(&s_reader_mutex);
   sqlite3_close(s_reader);
   s_reader = NULL;
   pthread_mutex_unlock(&s_reader_mutex);
}

int music_db_get_arts(const char *const *paths, int count, char (*arts)[MUSIC_ART_NAME_MAX]) {
   if ((!paths || !arts) && count > 0) {
      return FAILURE;
   }
   for (int i = 0; i < count; i++) {
      arts[i][0] = '\0';
   }
   if (count <= 0) {
      return SUCCESS;
   }
   pthread_mutex_lock(&s_reader_mutex);
   sqlite3_stmt *stmt = NULL;
   if (!s_reader || sqlite3_prepare_v2(s_reader, "SELECT art FROM music_metadata WHERE path = ?",
                                       -1, &stmt, NULL) != SQLITE_OK) {
      pthread_mutex_unlock(&s_reader_mutex);
      return FAILURE;
   }
   for (int i = 0; i < count; i++) {
      if (!paths[i]) {
         continue;
      }
      sqlite3_bind_text(stmt, 1, paths[i], -1, SQLITE_STATIC);
      if (sqlite3_step(stmt) == SQLITE_ROW) {
         const char *art = (const char *)sqlite3_column_text(stmt, 0);
         if (art) {
            safe_strncpy(arts[i], art, MUSIC_ART_NAME_MAX);
         }
      }
      sqlite3_reset(stmt);
   }
   sqlite3_finalize(stmt);
   pthread_mutex_unlock(&s_reader_mutex);
   return SUCCESS;
}
