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
 * Music Metadata Database Implementation
 *
 * SQLite-based cache for audio file metadata enabling fast search by
 * artist, title, and album fields instead of just filename.
 */

#include "audio/music_db.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <pthread.h>
#include <sqlite3.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "audio/audio_decoder.h"
#include "audio/music_art.h"
#include "audio/music_db_internal.h"
#include "audio/music_rank.h"
#include "audio/music_source.h"
#include "core/path_utils.h"
#include "dawn_error.h"
#include "logging.h"
#include "utils/string_utils.h"

/* =============================================================================
 * Constants
 * ============================================================================= */

/** Maximum directory depth for recursive scanning */
#define MAX_DIRECTORY_DEPTH 10

/** Yield mutex every N files to allow searches during scan */
#define SCAN_YIELD_INTERVAL 50
/* ...or after this long holding the write lock, whichever comes first: a first
 * scan reads each file's tags off disk, and a queue save on another connection
 * waits at most its busy timeout (5 s) */
#define SCAN_YIELD_MS 200

/** A disc number in a folder name ("Disc 2"): real ones are short */
#define MUSIC_DB_DISC_DIGITS 3
/** Characters searched back from the number for the disc word */
#define MUSIC_DB_DISC_WORD_MAX 8

/** Local-metadata extractor version. Bump when the local tag extraction changes
 *  what it stores so a one-time forced re-parse backfills existing rows. Stored
 *  in PRAGMA user_version. v1 = genre + year extraction (2026-09); v2 = album
 *  artist, track and disc numbers (2026-10). */
#define MUSIC_META_VERSION 2

/* SQL statements */
static const char *SQL_CREATE_TABLE = "CREATE TABLE IF NOT EXISTS music_metadata ("
                                      "   id INTEGER PRIMARY KEY,"
                                      "   path TEXT UNIQUE NOT NULL,"
                                      "   mtime INTEGER NOT NULL,"
                                      "   title TEXT,"
                                      "   artist TEXT,"
                                      "   album TEXT,"
                                      "   duration_sec INTEGER"
                                      ")";

static const char *SQL_CREATE_INDEX_ALBUM =
    "CREATE INDEX IF NOT EXISTS idx_music_album ON music_metadata(album)";
static const char *SQL_CREATE_INDEX_TITLE =
    "CREATE INDEX IF NOT EXISTS idx_music_title ON music_metadata(title)";

static const char *SQL_INSERT_OR_REPLACE =
    "INSERT OR REPLACE INTO music_metadata "
    "(path, mtime, title, artist, album, duration_sec, genre, year, album_id, album_artist, "
    "track_no, disc_no, art) "
    "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)";

/* Each scanned folder's art signature, and its album folder's (a disc folder
 * takes that folder's cover): when either changes, the folder's tracks have
 * their art picked again.  A new table holds no folder, so the first scan
 * after it appears picks every track's art. */
static const char *SQL_CREATE_FOLDERS = "CREATE TABLE IF NOT EXISTS music_folders ("
                                        "   path TEXT PRIMARY KEY,"
                                        "   art_sig INTEGER NOT NULL,"
                                        "   album_sig INTEGER NOT NULL"
                                        ")";

static const char *SQL_SELECT_BY_PATH = "SELECT " MUSIC_ROW_COLS
                                        " FROM music_metadata WHERE path = ?";

static const char *SQL_SELECT_MTIME = "SELECT mtime FROM music_metadata WHERE path = ?";

static const char *SQL_COUNT = "SELECT COUNT(*) FROM music_metadata";

static const char *SQL_STATS = "SELECT COUNT(*), "
                               "COUNT(DISTINCT CASE WHEN artist != '' THEN artist END), "
                               "COUNT(DISTINCT CASE WHEN album != '' THEN album END) "
                               "FROM music_metadata " MUSIC_DEDUP_WHERE;

static const char *SQL_LIST_PAGED =
    "SELECT " MUSIC_ROW_COLS " FROM music_metadata " MUSIC_DEDUP_WHERE
    "ORDER BY artist COLLATE NOCASE, album COLLATE NOCASE, title COLLATE NOCASE "
    "LIMIT ? OFFSET ?";

/* List unique artists (deduped) */
static const char *SQL_LIST_ARTISTS = "SELECT DISTINCT artist FROM music_metadata "
                                      "WHERE artist != '' " MUSIC_DEDUP_CLAUSE
                                      "ORDER BY artist COLLATE NOCASE "
                                      "LIMIT ? OFFSET ?";

/* List unique albums (deduped) */
static const char *SQL_LIST_ALBUMS = "SELECT DISTINCT album FROM music_metadata "
                                     "WHERE album != '' " MUSIC_DEDUP_CLAUSE
                                     "ORDER BY album COLLATE NOCASE "
                                     "LIMIT ? OFFSET ?";

/* List artists with stats (album count, track count) - dedup applied before GROUP BY */
static const char *SQL_LIST_ARTISTS_WITH_STATS =
    "SELECT artist, "
    "       COUNT(DISTINCT CASE WHEN album != '' THEN album END) as album_count, "
    "       COUNT(*) as track_count "
    "FROM music_metadata "
    "WHERE artist != '' " MUSIC_DEDUP_CLAUSE "GROUP BY artist "
    "ORDER BY artist COLLATE NOCASE "
    "LIMIT ? OFFSET ?";

/* Get tracks by artist (deduped) */
static const char *SQL_GET_BY_ARTIST = "SELECT " MUSIC_ROW_COLS " FROM music_metadata "
                                       "WHERE artist = ? " MUSIC_DEDUP_CLAUSE
                                       "ORDER BY album COLLATE NOCASE, title COLLATE NOCASE "
                                       "LIMIT ?";

/* =============================================================================
 * Module State
 * ============================================================================= */

sqlite3 *g_music_db = NULL;
pthread_mutex_t g_music_db_mutex = PTHREAD_MUTEX_INITIALIZER;
bool g_music_db_initialized = false;

/* =============================================================================
 * Internal Helper Functions
 * ============================================================================= */

/**
 * @brief Build display name from metadata: "Artist - Title" or filename fallback
 */
static void build_display_name(music_search_result_t *result) {
   if (result->artist[0] && result->title[0]) {
      /* Truncate artist/title to fit in display_name with " - " separator */
      int written = snprintf(result->display_name, sizeof(result->display_name), "%.200s - %.200s",
                             result->artist, result->title);
      if (written >= (int)sizeof(result->display_name)) {
         result->display_name[sizeof(result->display_name) - 1] = '\0';
      }
   } else if (result->title[0]) {
      safe_strncpy(result->display_name, result->title, sizeof(result->display_name));
   } else {
      /* Fallback to filename */
      const char *fname = strrchr(result->path, '/');
      safe_strncpy(result->display_name, fname ? fname + 1 : result->path,
                   sizeof(result->display_name));
   }
}

/**
 * @brief Populate a result row from a prepared statement
 *
 * Assumes the standard projection shared by all row-returning queries (MUSIC_ROW_COLS):
 * 0 path, 1 title, 2 artist, 3 album, 4 genre, 5 duration_sec, 6 source, 7 year, 8 art.
 * Keeps every read site on one column contract so a schema change touches one place.
 */
void music_db_populate_row(sqlite3_stmt *stmt, music_search_result_t *r) {
   memset(r, 0, sizeof(*r));

   const char *path = (const char *)sqlite3_column_text(stmt, 0);
   const char *title = (const char *)sqlite3_column_text(stmt, 1);
   const char *artist = (const char *)sqlite3_column_text(stmt, 2);
   const char *album = (const char *)sqlite3_column_text(stmt, 3);
   const char *genre = (const char *)sqlite3_column_text(stmt, 4);

   if (path)
      safe_strncpy(r->path, path, sizeof(r->path));
   if (title)
      safe_strncpy(r->title, title, sizeof(r->title));
   if (artist)
      safe_strncpy(r->artist, artist, sizeof(r->artist));
   if (album)
      safe_strncpy(r->album, album, sizeof(r->album));
   if (genre)
      safe_strncpy(r->genre, genre, sizeof(r->genre));
   r->duration_sec = (uint32_t)sqlite3_column_int(stmt, 5);
   r->source = (music_source_t)sqlite3_column_int(stmt, 6);
   r->year = (uint32_t)sqlite3_column_int(stmt, 7);
   const char *art = (const char *)sqlite3_column_text(stmt, 8);
   if (art) {
      safe_strncpy(r->art, art, sizeof(r->art));
   }

   build_display_name(r);
}

/**
 * @brief Execute a simple SQL statement (no results)
 */
static int exec_sql(const char *sql) {
   char *err_msg = NULL;
   int rc = sqlite3_exec(g_music_db, sql, NULL, NULL, &err_msg);
   if (rc != SQLITE_OK) {
      OLOG_ERROR("SQL error: %s (query: %s)", err_msg, sql);
      sqlite3_free(err_msg);
      return FAILURE;
   }
   return SUCCESS;
}

/**
 * @brief Check if a file extension is supported
 */
bool music_db_is_audio_name(const char *filename) {
   const char *dot = strrchr(filename, '.');
   if (!dot)
      return false;

   const char **extensions = audio_decoder_get_extensions();
   for (int i = 0; extensions[i] != NULL; i++) {
      if (strcasecmp(dot, extensions[i]) == 0) {
         return true;
      }
   }
   return false;
}

/**
 * @brief Get file modification time
 */
static time_t get_file_mtime(const char *path) {
   struct stat st;
   if (stat(path, &st) != 0) {
      return 0;
   }
   return st.st_mtime;
}

/**
 * @brief Get stored mtime for a path from database
 * @return mtime, or 0 if not found
 */
static time_t get_db_mtime(const char *path) {
   sqlite3_stmt *stmt = NULL;
   time_t mtime = 0;

   if (sqlite3_prepare_v2(g_music_db, SQL_SELECT_MTIME, -1, &stmt, NULL) != SQLITE_OK) {
      return 0;
   }

   sqlite3_bind_text(stmt, 1, path, -1, SQLITE_STATIC);

   if (sqlite3_step(stmt) == SQLITE_ROW) {
      mtime = (time_t)sqlite3_column_int64(stmt, 0);
   }

   sqlite3_finalize(stmt);
   return mtime;
}

/* Bind an unsigned number, NULL when 0 (unknown) */
static void bind_number(sqlite3_stmt *stmt, int index, uint32_t n) {
   if (n) {
      sqlite3_bind_int(stmt, index, (int)n);
   } else {
      sqlite3_bind_null(stmt, index);
   }
}

/* Whether @p s starts, case-insensitively, with a disc word ("disc", "disk",
 * "cd"); *len_out is its length */
static bool disc_word(const char *s, size_t *len_out) {
   static const char *const words[] = { "disc", "disk", "cd" };
   for (size_t i = 0; i < sizeof(words) / sizeof(words[0]); i++) {
      size_t n = strlen(words[i]);
      if (strncasecmp(s, words[i], n) == 0) {
         *len_out = n;
         return true;
      }
   }
   return false;
}

/* The disc number a folder name ends with ("Disc 2", "CD1", "Album - Disc 2",
 * "Album [Disk 2]", "Album (CD 1)"); *keep_out is how much of the name is the
 * album's. 0 when it names no disc. */
static uint32_t folder_disc(const char *name, size_t len, size_t *keep_out) {
   size_t end = len;
   if (end > 0 && (name[end - 1] == ')' || name[end - 1] == ']')) {
      end--;
   }
   size_t digits_end = end;
   while (end > 0 && name[end - 1] >= '0' && name[end - 1] <= '9') {
      end--;
   }
   if (end == digits_end || digits_end - end > MUSIC_DB_DISC_DIGITS) {
      return 0;
   }
   size_t digits = end;
   while (end > 0 && (name[end - 1] == ' ' || name[end - 1] == '_' || name[end - 1] == '.' ||
                      name[end - 1] == '-')) {
      end--;
   }
   /* The disc word, as a whole word */
   for (size_t w = end; w-- > 0;) {
      size_t wlen = 0;
      if (disc_word(name + w, &wlen) && w + wlen == end &&
          (w == 0 || !isalnum((unsigned char)name[w - 1]))) {
         size_t keep = w;
         while (keep > 0 &&
                (name[keep - 1] == ' ' || name[keep - 1] == '-' || name[keep - 1] == '(' ||
                 name[keep - 1] == '[' || name[keep - 1] == '_')) {
            keep--;
         }
         *keep_out = keep;
         uint32_t n = 0;
         for (size_t i = digits; i < digits_end; i++) {
            n = n * 10 + (uint32_t)(name[i] - '0');
         }
         return n;
      }
      if (end - w > MUSIC_DB_DISC_WORD_MAX) {
         break;
      }
   }
   return 0;
}

void music_db_album_folder(const char *path, char *out, size_t cap, uint32_t *disc_out) {
   *disc_out = 0;
   if (cap == 0) {
      return;
   }
   out[0] = '\0';
   const char *slash = path ? strrchr(path, '/') : NULL;
   if (!slash) {
      return;
   }
   size_t dir_len = (size_t)(slash - path);
   const char *last = path;
   for (const char *p = path; p < slash; p++) {
      if (*p == '/') {
         last = p + 1;
      }
   }
   size_t name_len = (size_t)(slash - last);
   size_t keep = 0;
   uint32_t disc = folder_disc(last, name_len, &keep);
   if (disc) {
      *disc_out = disc;
      /* A whole "Disc 2" folder is its parent's; "Album - Disc 2" is "Album" */
      dir_len = keep ? (size_t)(last - path) + keep : (last > path ? (size_t)(last - path) - 1 : 0);
   }
   if (dir_len >= cap) {
      dir_len = cap - 1;
   }
   memcpy(out, path, dir_len);
   out[dir_len] = '\0';
}

int music_db_insert_track(const char *path,
                          time_t mtime,
                          const audio_metadata_t *meta,
                          const char *art) {
   sqlite3_stmt *stmt = NULL;
   int rc;

   rc = sqlite3_prepare_v2(g_music_db, SQL_INSERT_OR_REPLACE, -1, &stmt, NULL);
   if (rc != SQLITE_OK) {
      OLOG_ERROR("Failed to prepare insert statement: %s", sqlite3_errmsg(g_music_db));
      return FAILURE;
   }

   sqlite3_bind_text(stmt, 1, path, -1, SQLITE_STATIC);
   sqlite3_bind_int64(stmt, 2, (sqlite3_int64)mtime);
   sqlite3_bind_text(stmt, 3, meta->title[0] ? meta->title : NULL, -1, SQLITE_STATIC);
   sqlite3_bind_text(stmt, 4, meta->artist[0] ? meta->artist : NULL, -1, SQLITE_STATIC);
   sqlite3_bind_text(stmt, 5, meta->album[0] ? meta->album : NULL, -1, SQLITE_STATIC);
   sqlite3_bind_int(stmt, 6, (int)meta->duration_sec);
   sqlite3_bind_text(stmt, 7, meta->genre[0] ? meta->genre : NULL, -1, SQLITE_STATIC);
   /* Store NULL (not 0) for unknown year so `year BETWEEN ?` filters exclude it. */
   if (meta->year) {
      sqlite3_bind_int(stmt, 8, (int)meta->year);
   } else {
      sqlite3_bind_null(stmt, 8);
   }
   /* Its album copy: the folder; a disc the folder names wins over the tag */
   char album_id[MUSIC_DB_PATH_MAX];
   uint32_t folder_disc_no = 0;
   music_db_album_folder(path, album_id, sizeof(album_id), &folder_disc_no);
   sqlite3_bind_text(stmt, 9, album_id[0] ? album_id : NULL, -1, SQLITE_STATIC);
   sqlite3_bind_text(stmt, 10, meta->album_artist[0] ? meta->album_artist : NULL, -1,
                     SQLITE_STATIC);
   bind_number(stmt, 11, meta->track_no);
   bind_number(stmt, 12, folder_disc_no ? folder_disc_no : meta->disc_no);
   sqlite3_bind_text(stmt, 13, art && art[0] ? art : NULL, -1, SQLITE_STATIC);

   rc = sqlite3_step(stmt);
   sqlite3_finalize(stmt);

   if (rc != SQLITE_DONE) {
      OLOG_ERROR("Failed to insert track: %s", sqlite3_errmsg(g_music_db));
      return FAILURE;
   }
   music_db_library_changed();
   return SUCCESS;
}

/* Whether a track's row holds these tags, compared as music_db_insert_track()
 * stores them: a retag that kept the file's mtime (a tagger set to preserve
 * it) is otherwise invisible to the scan */
static bool row_has_tags(const char *path, const audio_metadata_t *meta) {
   sqlite3_stmt *stmt = NULL;
   if (sqlite3_prepare_v2(g_music_db,
                          "SELECT 1 FROM music_metadata WHERE path = ?1 AND title IS ?2 "
                          "AND artist IS ?3 AND album IS ?4 AND duration_sec IS ?5 "
                          "AND genre IS ?6 AND year IS ?7 AND album_artist IS ?8 "
                          "AND track_no IS ?9 AND disc_no IS ?10",
                          -1, &stmt, NULL) != SQLITE_OK) {
      return true; /* can't tell: leave the row as it is */
   }
   char album_id[MUSIC_DB_PATH_MAX];
   uint32_t folder_disc_no = 0;
   music_db_album_folder(path, album_id, sizeof(album_id), &folder_disc_no);
   sqlite3_bind_text(stmt, 1, path, -1, SQLITE_STATIC);
   sqlite3_bind_text(stmt, 2, meta->title[0] ? meta->title : NULL, -1, SQLITE_STATIC);
   sqlite3_bind_text(stmt, 3, meta->artist[0] ? meta->artist : NULL, -1, SQLITE_STATIC);
   sqlite3_bind_text(stmt, 4, meta->album[0] ? meta->album : NULL, -1, SQLITE_STATIC);
   sqlite3_bind_int(stmt, 5, (int)meta->duration_sec);
   sqlite3_bind_text(stmt, 6, meta->genre[0] ? meta->genre : NULL, -1, SQLITE_STATIC);
   bind_number(stmt, 7, meta->year);
   sqlite3_bind_text(stmt, 8, meta->album_artist[0] ? meta->album_artist : NULL, -1, SQLITE_STATIC);
   bind_number(stmt, 9, meta->track_no);
   bind_number(stmt, 10, folder_disc_no ? folder_disc_no : meta->disc_no);
   bool same = sqlite3_step(stmt) == SQLITE_ROW;
   sqlite3_finalize(stmt);
   return same;
}

int music_db_set_art(const char *path, const char *art) {
   sqlite3_stmt *stmt = NULL;
   if (sqlite3_prepare_v2(g_music_db, "UPDATE music_metadata SET art = ? WHERE path = ?", -1, &stmt,
                          NULL) != SQLITE_OK) {
      return FAILURE;
   }
   sqlite3_bind_text(stmt, 1, art && art[0] ? art : NULL, -1, SQLITE_STATIC);
   sqlite3_bind_text(stmt, 2, path, -1, SQLITE_STATIC);
   int rc = sqlite3_step(stmt);
   sqlite3_finalize(stmt);
   if (rc != SQLITE_DONE) {
      OLOG_ERROR("Music scan: can't save art for %s: %s", path, sqlite3_errmsg(g_music_db));
      return FAILURE;
   }
   music_db_library_changed();
   return SUCCESS;
}

/* Every file a scan found.  Rows for local files not in it are deleted, so
 * it must be complete: a file it failed to record would lose its row. */
typedef struct {
   char **paths;
   int count;
   int cap;
   bool incomplete; /* out of memory or an unreadable folder: skip the stale-row delete */
} seen_list_t;

static void seen_list_add(seen_list_t *seen, const char *path) {
   if (seen->incomplete) {
      return;
   }
   if (seen->count == seen->cap) {
      int cap = seen->cap ? seen->cap * 2 : 1024;
      char **grown = realloc(seen->paths, (size_t)cap * sizeof(*grown));
      if (!grown) {
         seen->incomplete = true;
         return;
      }
      seen->paths = grown;
      seen->cap = cap;
   }
   seen->paths[seen->count] = strdup(path);
   if (!seen->paths[seen->count]) {
      seen->incomplete = true;
      return;
   }
   seen->count++;
}

static void seen_list_free(seen_list_t *seen) {
   for (int i = 0; i < seen->count; i++) {
      free(seen->paths[i]);
   }
   free(seen->paths);
   seen->paths = NULL;
   seen->count = 0;
   seen->cap = 0;
}

/* Forward declaration */
static void scan_directory_recursive(const char *dir_path,
                                     music_db_scan_stats_t *stats,
                                     seen_list_t *seen,
                                     int depth);

/**
 * @brief Yield mutex to allow pending searches during long scans
 *
 * Commits current transaction, releases mutex briefly, then re-acquires
 * and starts a new transaction. This reduces lock contention.
 */
static uint64_t s_scan_txn_start_ms; /* when the scan's current transaction began */

static uint64_t scan_now_ms(void) {
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

/*
 * Begin the scan's write transaction as a writer (IMMEDIATE).  A deferred
 * BEGIN starts as a reader; if another connection to music.db (the queue
 * store) takes the write lock first, SQLite fails this connection's writes at
 * once rather than wait, since waiting would deadlock.
 */
static void scan_begin(void) {
   exec_sql("BEGIN IMMEDIATE");
   s_scan_txn_start_ms = scan_now_ms();
}

static void scan_yield_for_searches(void) {
   exec_sql("COMMIT");
   pthread_mutex_unlock(&g_music_db_mutex);

   /* Brief yield to allow pending searches to acquire mutex */
   struct timespec ts = { .tv_sec = 0, .tv_nsec = 1000000 }; /* 1ms */
   nanosleep(&ts, NULL);

   pthread_mutex_lock(&g_music_db_mutex);
   scan_begin();
}

void music_db_scan_yield_if_due(void) {
   if (scan_now_ms() - s_scan_txn_start_ms >= SCAN_YIELD_MS) {
      scan_yield_for_searches();
   }
}

/**
 * @brief Recursively scan a directory for music files
 */
static void scan_directory_recursive(const char *dir_path,
                                     music_db_scan_stats_t *stats,
                                     seen_list_t *seen,
                                     int depth) {
   if (depth >= MAX_DIRECTORY_DEPTH) {
      OLOG_WARNING("Max directory depth reached at: %s", dir_path);
      return;
   }

   DIR *dir = opendir(dir_path);
   if (!dir) {
      /* A folder that exists but can't be read (permissions, a network share
       * hiccup) hides files that are still there: don't delete their rows */
      if (errno != ENOENT) {
         OLOG_WARNING("Music scan: can't read %s (%s); keeping rows for files not found", dir_path,
                      strerror(errno));
         seen->incomplete = true;
      }
      return;
   }

   /* This folder's covers, looked up as its tracks need them */
   music_folder_art_t folder_art;
   music_folder_art_begin(&folder_art, dir_path);

   struct dirent *entry;
   while ((entry = readdir(dir)) != NULL) {
      /* Skip . and .. */
      if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) {
         continue;
      }

      /* Skip symlinks to prevent escaping music directory */
      if (entry->d_type == DT_LNK) {
         continue;
      }

      /* Build full path */
      char full_path[MUSIC_DB_PATH_MAX];
      int written = snprintf(full_path, sizeof(full_path), "%s/%s", dir_path, entry->d_name);
      if (written >= (int)sizeof(full_path)) {
         continue; /* Path too long */
      }

      /* Handle DT_UNKNOWN (some filesystems) by checking with lstat */
      unsigned char d_type = entry->d_type;
      if (d_type == DT_UNKNOWN) {
         struct stat st;
         if (lstat(full_path, &st) == 0) {
            if (S_ISLNK(st.st_mode)) {
               continue; /* Skip symlinks */
            } else if (S_ISDIR(st.st_mode)) {
               d_type = DT_DIR;
            } else if (S_ISREG(st.st_mode)) {
               d_type = DT_REG;
            }
         }
      }

      if (d_type == DT_DIR) {
         /* Recurse into subdirectory */
         scan_directory_recursive(full_path, stats, seen, depth + 1);
      } else if (d_type == DT_REG && music_db_is_audio_name(entry->d_name)) {
         stats->files_scanned++;

         /* Track this path as "seen" for cleanup */
         seen_list_add(seen, full_path);

         /* Check if file needs updating */
         time_t file_mtime = get_file_mtime(full_path);
         time_t db_mtime = get_db_mtime(full_path);

         bool changed = db_mtime == 0 || file_mtime > db_mtime;
         if (changed || folder_art.stale) {
            audio_metadata_t meta = { 0 };
            audio_picture_t pic = { 0 };
            char art[MUSIC_ART_NAME_MAX] = "";
            bool readable = audio_decoder_get_metadata(full_path, &meta, &pic) ==
                            AUDIO_DECODER_SUCCESS;
            /* Its folder changed because it did (retagged, its mtime kept) */
            if (!changed && readable && !row_has_tags(full_path, &meta)) {
               changed = true;
            }
            if (changed && (readable || db_mtime == 0)) {
               /* New or changed: its row from its tags (a new file that can't
                * be read still gets one, found by its name) */
               if (music_folder_art_pick(&folder_art, &pic, art) != SUCCESS) {
                  folder_art.incomplete = true;
               }
               if (music_db_insert_track(full_path, file_mtime, &meta, art) == SUCCESS) {
                  if (db_mtime == 0) {
                     stats->files_added++;
                  } else {
                     stats->files_updated++;
                  }
               } else {
                  folder_art.incomplete = true;
               }
            } else if (changed) {
               /* Changed but can't be read now (a disk hiccup): keep its row
                * rather than write empty tags over it; its stored mtime brings
                * it back next scan */
               OLOG_WARNING("Music scan: can't read %s; keeping its tags", full_path);
               stats->files_skipped++;
            } else {
               /* Unchanged, but its folder's covers changed: only its art (its
                * tags and its row stay as they are).  One that can't be parsed
                * (a damaged file, a macOS "._" file) takes its folder's. */
               if (music_folder_art_pick(&folder_art, &pic, art) != SUCCESS ||
                   music_db_set_art(full_path, art) != SUCCESS) {
                  folder_art.incomplete = true;
               } else {
                  stats->files_updated++;
               }
            }
            audio_picture_free(&pic);
         } else {
            /* File unchanged */
            stats->files_skipped++;
         }

         /* Periodically yield mutex to allow pending searches */
         if (stats->files_scanned % SCAN_YIELD_INTERVAL == 0 ||
             scan_now_ms() - s_scan_txn_start_ms >= SCAN_YIELD_MS) {
            scan_yield_for_searches();
         }
      }
   }

   closedir(dir);
   music_folder_art_end(&folder_art);
}

/* =============================================================================
 * Public API Implementation
 * ============================================================================= */

/* Local rows' album copies from their paths (g_music_db_mutex held, in the
 * caller's transaction), so album play works while the re-scan that fills
 * track numbers and album-artist tags runs */
static void fill_album_folders(void) {
   sqlite3_stmt *sel = NULL;
   sqlite3_stmt *upd = NULL;
   if (sqlite3_prepare_v2(
           g_music_db, "SELECT id, path FROM music_metadata WHERE source = ? AND album_id IS NULL",
           -1, &sel, NULL) != SQLITE_OK ||
       sqlite3_prepare_v2(g_music_db, "UPDATE music_metadata SET album_id = ? WHERE id = ?", -1,
                          &upd, NULL) != SQLITE_OK) {
      OLOG_ERROR("Music database: can't fill album folders: %s", sqlite3_errmsg(g_music_db));
      sqlite3_finalize(sel);
      return;
   }
   sqlite3_bind_int(sel, 1, MUSIC_SOURCE_LOCAL);
   while (sqlite3_step(sel) == SQLITE_ROW) {
      char folder[MUSIC_DB_PATH_MAX];
      uint32_t disc = 0;
      music_db_album_folder((const char *)sqlite3_column_text(sel, 1), folder, sizeof(folder),
                            &disc);
      sqlite3_bind_text(upd, 1, folder[0] ? folder : NULL, -1, SQLITE_TRANSIENT);
      sqlite3_bind_int64(upd, 2, sqlite3_column_int64(sel, 0));
      sqlite3_step(upd);
      sqlite3_reset(upd);
   }
   sqlite3_finalize(sel);
   sqlite3_finalize(upd);
}

int music_db_init(const char *db_path) {
   pthread_mutex_lock(&g_music_db_mutex);

   if (g_music_db_initialized) {
      OLOG_WARNING("Music database already initialized");
      pthread_mutex_unlock(&g_music_db_mutex);
      return SUCCESS;
   }

   /* Expand tilde in path (e.g., ~/.config/dawn/music.db) */
   char expanded_path[MUSIC_DB_PATH_MAX];
   if (!path_expand_tilde(db_path, expanded_path, sizeof(expanded_path))) {
      OLOG_ERROR("Failed to expand database path: %s", db_path);
      pthread_mutex_unlock(&g_music_db_mutex);
      return FAILURE;
   }

   /* Ensure parent directory exists */
   if (!path_ensure_parent_dir(expanded_path)) {
      OLOG_ERROR("Failed to create database directory for: %s", expanded_path);
      pthread_mutex_unlock(&g_music_db_mutex);
      return FAILURE;
   }

   /* The album art cache sits beside the database */
   {
      char art_dir[MUSIC_DB_PATH_MAX];
      const char *slash = strrchr(expanded_path, '/');
      int dir_len = slash ? (int)(slash - expanded_path) : 1;
      snprintf(art_dir, sizeof(art_dir), "%.*s/music_art", dir_len, slash ? expanded_path : ".");
      if (music_art_init(art_dir) != SUCCESS) {
         OLOG_WARNING("Music database: album art path too long; no art will be stored");
      }
   }

   int rc = sqlite3_open(expanded_path, &g_music_db);
   if (rc != SQLITE_OK) {
      OLOG_ERROR("Failed to open music database '%s': %s", expanded_path,
                 sqlite3_errmsg(g_music_db));
      sqlite3_close(g_music_db);
      g_music_db = NULL;
      pthread_mutex_unlock(&g_music_db_mutex);
      return FAILURE;
   }

   /* Matching functions live on this connection only; re-registered on every init
    * because they die with the handle at cleanup. */
   if (music_db_register_functions(g_music_db) != SUCCESS) {
      OLOG_ERROR("Failed to register music search functions: %s", sqlite3_errmsg(g_music_db));
      sqlite3_close(g_music_db);
      g_music_db = NULL;
      pthread_mutex_unlock(&g_music_db_mutex);
      return FAILURE;
   }

   /* Create tables and indexes */
   if (exec_sql(SQL_CREATE_TABLE) != 0 || exec_sql(SQL_CREATE_INDEX_ALBUM) != 0 ||
       exec_sql(SQL_CREATE_INDEX_TITLE) != 0 || exec_sql(SQL_CREATE_FOLDERS) != 0) {
      OLOG_ERROR("Failed to create music database schema");
      sqlite3_close(g_music_db);
      g_music_db = NULL;
      pthread_mutex_unlock(&g_music_db_mutex);
      return FAILURE;
   }

   /* Schema migration: add columns for unified multi-source DB.
    * Use sqlite3_exec() directly — NOT exec_sql() — because ALTER TABLE returns
    * SQLITE_ERROR for duplicate columns on restart. We check the error message to
    * differentiate expected "duplicate column" from real failures. */
   {
      static const char *migrations[] = {
         "ALTER TABLE music_metadata ADD COLUMN source INTEGER DEFAULT 0",
         "ALTER TABLE music_metadata ADD COLUMN genre TEXT",
         "ALTER TABLE music_metadata ADD COLUMN rating_key TEXT",
         "ALTER TABLE music_metadata ADD COLUMN sync_gen INTEGER DEFAULT 0",
         "ALTER TABLE music_metadata ADD COLUMN year INTEGER",
         /* An album copy: a local album folder, or plex:<parentRatingKey> */
         "ALTER TABLE music_metadata ADD COLUMN album_id TEXT",
         "ALTER TABLE music_metadata ADD COLUMN album_artist TEXT",
         "ALTER TABLE music_metadata ADD COLUMN track_no INTEGER",
         "ALTER TABLE music_metadata ADD COLUMN disc_no INTEGER",
         /* The track's cover in the art cache: "<hash>.<ext>" */
         "ALTER TABLE music_metadata ADD COLUMN art TEXT",
         /* A Plex row's: the album thumb its art came from (a re-sync keeps the art) */
         "ALTER TABLE music_metadata ADD COLUMN art_src TEXT",
      };
      for (int i = 0; i < (int)(sizeof(migrations) / sizeof(migrations[0])); i++) {
         char *err = NULL;
         sqlite3_exec(g_music_db, migrations[i], NULL, NULL, &err);
         if (err) {
            if (!strstr(err, "duplicate column"))
               OLOG_WARNING("Schema migration: %s", err);
            sqlite3_free(err);
         }
      }
   }

   /* New indexes for multi-source queries */
   exec_sql("CREATE INDEX IF NOT EXISTS idx_music_source ON music_metadata(source)");
   exec_sql("CREATE INDEX IF NOT EXISTS idx_music_genre ON music_metadata(genre)");
   exec_sql("CREATE INDEX IF NOT EXISTS idx_music_rating_key ON music_metadata(rating_key)");
   exec_sql("CREATE INDEX IF NOT EXISTS idx_music_year ON music_metadata(year)");
   exec_sql("CREATE INDEX IF NOT EXISTS idx_music_album_id ON music_metadata(album_id)");

   /* Composite index for dedup subquery — single B-tree seek for NOT EXISTS check.
    * COLLATE NOCASE must match the dedup clause collation for index to be used. */
   exec_sql("DROP INDEX IF EXISTS idx_music_dedup");
   exec_sql("CREATE INDEX IF NOT EXISTS idx_music_dedup "
            "ON music_metadata(artist COLLATE NOCASE, album COLLATE NOCASE, "
            "title COLLATE NOCASE, source)");

   /* Drop redundant individual artist index (covered by composite idx_music_dedup) */
   sqlite3_exec(g_music_db, "DROP INDEX IF EXISTS idx_music_artist", NULL, NULL, NULL);

   /* Enable WAL mode for better concurrent access */
   exec_sql("PRAGMA journal_mode=WAL");
   exec_sql("PRAGMA synchronous=NORMAL");

   /* Set busy timeout to prevent query blocking during scans (5 seconds) */
   sqlite3_busy_timeout(g_music_db, 5000);

   /* Metadata-version backfill. PRAGMA user_version here tracks the *content
    * extractor* version — distinct from this file's ALTER-TABLE schema migrations
    * and from auth_db's schema_version ladder. When the local tag extractor changes
    * what it stores, we force existing local rows to be re-parsed on the next scan
    * by zeroing their mtime (get_db_mtime() treats 0 as "new file"). Plex rows need
    * nothing — every restart re-fetches and INSERT OR REPLACEs them. */
   {
      int db_version = 0;
      sqlite3_stmt *vstmt = NULL;
      if (sqlite3_prepare_v2(g_music_db, "PRAGMA user_version", -1, &vstmt, NULL) == SQLITE_OK) {
         if (sqlite3_step(vstmt) == SQLITE_ROW) {
            db_version = sqlite3_column_int(vstmt, 0);
         }
         sqlite3_finalize(vstmt);
      }
      if (db_version < MUSIC_META_VERSION) {
         OLOG_INFO("Music metadata version %d < %d — forcing local re-scan to backfill "
                   "tags (first scan will be slow)",
                   db_version, MUSIC_META_VERSION);
         char update_sql[96];
         snprintf(update_sql, sizeof(update_sql),
                  "UPDATE music_metadata SET mtime = 0 WHERE source = %d", MUSIC_SOURCE_LOCAL);
         char pragma[64];
         snprintf(pragma, sizeof(pragma), "PRAGMA user_version = %d", MUSIC_META_VERSION);
         /* Atomic: the mtime reset and the version bump must land together so a crash
          * between them can't leave the version bumped with rows un-reset. */
         exec_sql("BEGIN");
         exec_sql(update_sql);
         fill_album_folders();
         exec_sql(pragma);
         exec_sql("COMMIT");
      }
   }

   music_db_art_reader_open(expanded_path);
   g_music_db_initialized = true;
   OLOG_INFO("Music database initialized: %s", expanded_path);

   pthread_mutex_unlock(&g_music_db_mutex);
   return SUCCESS;
}

void music_db_cleanup(void) {
   pthread_mutex_lock(&g_music_db_mutex);

   /* The reader first: SQLite checkpoints and removes the WAL only when the
    * last connection closes, and the reader can't (it is read-only) */
   music_db_art_reader_close();
   if (g_music_db) {
      sqlite3_close(g_music_db);
      g_music_db = NULL;
   }
   g_music_db_initialized = false;
   music_db_album_cache_clear();
   music_db_library_changed(); /* a browse in flight mustn't keep its list */

   pthread_mutex_unlock(&g_music_db_mutex);
   OLOG_INFO("Music database closed");
}

/* Bumped by every write to music_metadata; the album list cache compares it */
static atomic_uint s_library_generation;

void music_db_library_changed(void) {
   atomic_fetch_add(&s_library_generation, 1);
}

unsigned music_db_library_generation(void) {
   return atomic_load(&s_library_generation);
}

bool music_db_is_initialized(void) {
   return g_music_db_initialized;
}

int music_db_scan(const char *music_dir, music_db_scan_stats_t *stats) {
   if (!music_dir) {
      return FAILURE;
   }

   pthread_mutex_lock(&g_music_db_mutex);

   if (!g_music_db_initialized) {
      OLOG_ERROR("Music database not initialized");
      pthread_mutex_unlock(&g_music_db_mutex);
      return FAILURE;
   }

   /* Initialize stats */
   music_db_scan_stats_t local_stats = { 0 };

   seen_list_t seen = { 0 };
   bool table_ok = false; /* seen_paths holds every file this scan found */

   /* Begin transaction for better performance */
   scan_begin();

   /* Scan directory recursively */
   scan_directory_recursive(music_dir, &local_stats, &seen, 0);

   if (seen.incomplete) {
      OLOG_WARNING("Music scan: file list incomplete; keeping rows for files not found");
   }

   /* Remove files that no longer exist: delete local rows NOT in the seen
    * list.  A scan that found nothing (an unmounted drive) removes nothing. */
   if (seen.count > 0 && !seen.incomplete) {
      /* Delete files not in our seen list using a temporary table approach.
       * The table must hold every seen path, or the delete below would remove
       * rows for files that exist: any failure building it skips the delete. */
      table_ok = exec_sql("CREATE TEMP TABLE IF NOT EXISTS seen_paths "
                          "(path TEXT PRIMARY KEY)") == SUCCESS &&
                 exec_sql("DELETE FROM seen_paths") == SUCCESS;

      sqlite3_stmt *insert_stmt = NULL;
      if (table_ok && sqlite3_prepare_v2(g_music_db, "INSERT INTO seen_paths (path) VALUES (?)", -1,
                                         &insert_stmt, NULL) != SQLITE_OK) {
         table_ok = false;
      }
      for (int i = 0; table_ok && i < seen.count; i++) {
         sqlite3_bind_text(insert_stmt, 1, seen.paths[i], -1, SQLITE_STATIC);
         if (sqlite3_step(insert_stmt) != SQLITE_DONE) {
            table_ok = false;
         }
         sqlite3_reset(insert_stmt);
      }
      sqlite3_finalize(insert_stmt);
      if (!table_ok) {
         OLOG_WARNING("Music scan: couldn't record the files found; keeping every local row");
      }
   }

   if (table_ok) {
      /* Count stale local files (don't touch remote source rows) */
      char count_sql[256];
      snprintf(count_sql, sizeof(count_sql),
               "SELECT COUNT(*) FROM music_metadata "
               "WHERE source = %d "
               "AND path NOT IN (SELECT path FROM seen_paths)",
               MUSIC_SOURCE_LOCAL);
      sqlite3_stmt *count_stmt = NULL;
      sqlite3_prepare_v2(g_music_db, count_sql, -1, &count_stmt, NULL);
      if (sqlite3_step(count_stmt) == SQLITE_ROW) {
         local_stats.files_removed = sqlite3_column_int(count_stmt, 0);
      }
      sqlite3_finalize(count_stmt);

      /* Delete stale local files (don't touch remote source rows) */
      char delete_sql[256];
      snprintf(delete_sql, sizeof(delete_sql),
               "DELETE FROM music_metadata "
               "WHERE source = %d "
               "AND path NOT IN (SELECT path FROM seen_paths)",
               MUSIC_SOURCE_LOCAL);
      exec_sql(delete_sql);
      music_db_library_changed();
   }
   if (seen.count > 0 && !seen.incomplete) {
      exec_sql("DROP TABLE IF EXISTS seen_paths");
   }

   /* Commit transaction */
   exec_sql("COMMIT");

   seen_list_free(&seen);

   pthread_mutex_unlock(&g_music_db_mutex);

   /* Return stats if requested */
   if (stats) {
      *stats = local_stats;
   }

   OLOG_INFO("Music scan complete: %d scanned, %d added, %d updated, %d removed, %d unchanged",
             local_stats.files_scanned, local_stats.files_added, local_stats.files_updated,
             local_stats.files_removed, local_stats.files_skipped);

   return SUCCESS;
}

int music_db_remove_source(music_source_t source, int *removed_out) {
   if (removed_out) {
      *removed_out = 0;
   }

   pthread_mutex_lock(&g_music_db_mutex);
   if (!g_music_db_initialized) {
      pthread_mutex_unlock(&g_music_db_mutex);
      return FAILURE;
   }

   sqlite3_stmt *stmt = NULL;
   int rc = sqlite3_prepare_v2(g_music_db, "DELETE FROM music_metadata WHERE source = ?", -1, &stmt,
                               NULL);
   if (rc == SQLITE_OK) {
      sqlite3_bind_int(stmt, 1, (int)source);
      rc = sqlite3_step(stmt);
   }
   sqlite3_finalize(stmt);
   if (rc == SQLITE_DONE) {
      music_db_library_changed();
      if (removed_out) {
         *removed_out = sqlite3_changes(g_music_db);
      }
   }
   if (rc != SQLITE_DONE) {
      /* Read the message before another thread's statement replaces it */
      OLOG_ERROR("Music DB: failed to remove %s tracks: %s", music_source_name(source),
                 sqlite3_errmsg(g_music_db));
   }
   pthread_mutex_unlock(&g_music_db_mutex);
   return rc == SQLITE_DONE ? SUCCESS : FAILURE;
}

int music_db_get_track_count(int *count_out) {
   if (!count_out) {
      return FAILURE;
   }
   *count_out = 0;

   pthread_mutex_lock(&g_music_db_mutex);

   if (!g_music_db_initialized) {
      pthread_mutex_unlock(&g_music_db_mutex);
      return FAILURE;
   }

   sqlite3_stmt *stmt = NULL;

   if (sqlite3_prepare_v2(g_music_db, SQL_COUNT, -1, &stmt, NULL) != SQLITE_OK) {
      pthread_mutex_unlock(&g_music_db_mutex);
      return FAILURE;
   }

   if (sqlite3_step(stmt) == SQLITE_ROW) {
      *count_out = sqlite3_column_int(stmt, 0);
   }
   sqlite3_finalize(stmt);

   pthread_mutex_unlock(&g_music_db_mutex);
   return SUCCESS;
}

int music_db_get_stats(music_db_stats_t *stats) {
   if (!stats) {
      return FAILURE;
   }

   pthread_mutex_lock(&g_music_db_mutex);

   if (!g_music_db_initialized) {
      pthread_mutex_unlock(&g_music_db_mutex);
      return FAILURE;
   }

   memset(stats, 0, sizeof(*stats));
   sqlite3_stmt *stmt = NULL;

   /* Get all stats in a single query */
   if (sqlite3_prepare_v2(g_music_db, SQL_STATS, -1, &stmt, NULL) == SQLITE_OK) {
      if (sqlite3_step(stmt) == SQLITE_ROW) {
         stats->track_count = sqlite3_column_int(stmt, 0);
         stats->artist_count = sqlite3_column_int(stmt, 1);
         stats->album_count = sqlite3_column_int(stmt, 2);
      }
      sqlite3_finalize(stmt);
   }

   pthread_mutex_unlock(&g_music_db_mutex);
   return SUCCESS;
}

int music_db_get_by_path(const char *path, music_search_result_t *result, bool *found_out) {
   if (!path || !result || !found_out) {
      return FAILURE;
   }
   *found_out = false;

   pthread_mutex_lock(&g_music_db_mutex);

   if (!g_music_db_initialized) {
      pthread_mutex_unlock(&g_music_db_mutex);
      return FAILURE;
   }

   sqlite3_stmt *stmt = NULL;
   int rc = sqlite3_prepare_v2(g_music_db, SQL_SELECT_BY_PATH, -1, &stmt, NULL);
   if (rc != SQLITE_OK) {
      pthread_mutex_unlock(&g_music_db_mutex);
      return FAILURE;
   }

   sqlite3_bind_text(stmt, 1, path, -1, SQLITE_STATIC);

   if (sqlite3_step(stmt) == SQLITE_ROW) {
      music_db_populate_row(stmt, result);
      *found_out = true;
   }

   sqlite3_finalize(stmt);
   pthread_mutex_unlock(&g_music_db_mutex);

   return SUCCESS;
}

int music_db_list(music_search_result_t *results, int max_results, int *count_out) {
   return music_db_list_paged(results, max_results, 0, count_out);
}

int music_db_list_paged(music_search_result_t *results,
                        int max_results,
                        int offset,
                        int *count_out) {
   if (!results || max_results <= 0 || !count_out)
      return FAILURE;
   *count_out = 0;

   pthread_mutex_lock(&g_music_db_mutex);

   if (!g_music_db_initialized) {
      pthread_mutex_unlock(&g_music_db_mutex);
      return FAILURE;
   }

   sqlite3_stmt *stmt = NULL;
   int rc = sqlite3_prepare_v2(g_music_db, SQL_LIST_PAGED, -1, &stmt, NULL);
   if (rc != SQLITE_OK) {
      OLOG_ERROR("music_db_list_paged: prepare failed: %s", sqlite3_errmsg(g_music_db));
      pthread_mutex_unlock(&g_music_db_mutex);
      return FAILURE;
   }

   sqlite3_bind_int(stmt, 1, max_results);
   sqlite3_bind_int(stmt, 2, offset);

   int count = 0;
   while (sqlite3_step(stmt) == SQLITE_ROW && count < max_results) {
      music_db_populate_row(stmt, &results[count]);
      count++;
   }

   sqlite3_finalize(stmt);
   pthread_mutex_unlock(&g_music_db_mutex);

   *count_out = count;
   return SUCCESS;
}

int music_db_list_artists(char (*artists)[AUDIO_METADATA_STRING_MAX],
                          int max_artists,
                          int offset,
                          int *count_out) {
   if (!artists || max_artists <= 0 || !count_out) {
      return FAILURE;
   }
   *count_out = 0;
   if (offset < 0)
      offset = 0;

   pthread_mutex_lock(&g_music_db_mutex);

   if (!g_music_db_initialized) {
      pthread_mutex_unlock(&g_music_db_mutex);
      return FAILURE;
   }

   sqlite3_stmt *stmt = NULL;
   int rc = sqlite3_prepare_v2(g_music_db, SQL_LIST_ARTISTS, -1, &stmt, NULL);
   if (rc != SQLITE_OK) {
      OLOG_ERROR("music_db_list_artists: prepare failed: %s", sqlite3_errmsg(g_music_db));
      pthread_mutex_unlock(&g_music_db_mutex);
      return FAILURE;
   }

   sqlite3_bind_int(stmt, 1, max_artists);
   sqlite3_bind_int(stmt, 2, offset);

   int count = 0;
   while (sqlite3_step(stmt) == SQLITE_ROW && count < max_artists) {
      const char *artist = (const char *)sqlite3_column_text(stmt, 0);
      if (artist) {
         safe_strncpy(artists[count], artist, AUDIO_METADATA_STRING_MAX);
         count++;
      }
   }

   sqlite3_finalize(stmt);
   pthread_mutex_unlock(&g_music_db_mutex);

   *count_out = count;
   return SUCCESS;
}

int music_db_list_albums(char (*albums)[AUDIO_METADATA_STRING_MAX],
                         int max_albums,
                         int offset,
                         int *count_out) {
   if (!albums || max_albums <= 0 || !count_out) {
      return FAILURE;
   }
   *count_out = 0;
   if (offset < 0)
      offset = 0;

   pthread_mutex_lock(&g_music_db_mutex);

   if (!g_music_db_initialized) {
      pthread_mutex_unlock(&g_music_db_mutex);
      return FAILURE;
   }

   sqlite3_stmt *stmt = NULL;
   int rc = sqlite3_prepare_v2(g_music_db, SQL_LIST_ALBUMS, -1, &stmt, NULL);
   if (rc != SQLITE_OK) {
      OLOG_ERROR("music_db_list_albums: prepare failed: %s", sqlite3_errmsg(g_music_db));
      pthread_mutex_unlock(&g_music_db_mutex);
      return FAILURE;
   }

   sqlite3_bind_int(stmt, 1, max_albums);
   sqlite3_bind_int(stmt, 2, offset);

   int count = 0;
   while (sqlite3_step(stmt) == SQLITE_ROW && count < max_albums) {
      const char *album = (const char *)sqlite3_column_text(stmt, 0);
      if (album) {
         safe_strncpy(albums[count], album, AUDIO_METADATA_STRING_MAX);
         count++;
      }
   }

   sqlite3_finalize(stmt);
   pthread_mutex_unlock(&g_music_db_mutex);

   *count_out = count;
   return SUCCESS;
}

int music_db_list_artists_with_stats(music_artist_info_t *artists,
                                     int max_artists,
                                     int offset,
                                     int *count_out) {
   if (!artists || max_artists <= 0 || !count_out) {
      return FAILURE;
   }
   *count_out = 0;
   if (offset < 0)
      offset = 0;

   pthread_mutex_lock(&g_music_db_mutex);

   if (!g_music_db_initialized) {
      pthread_mutex_unlock(&g_music_db_mutex);
      return FAILURE;
   }

   sqlite3_stmt *stmt = NULL;
   int rc = sqlite3_prepare_v2(g_music_db, SQL_LIST_ARTISTS_WITH_STATS, -1, &stmt, NULL);
   if (rc != SQLITE_OK) {
      OLOG_ERROR("music_db_list_artists_with_stats: prepare failed: %s",
                 sqlite3_errmsg(g_music_db));
      pthread_mutex_unlock(&g_music_db_mutex);
      return FAILURE;
   }

   sqlite3_bind_int(stmt, 1, max_artists);
   sqlite3_bind_int(stmt, 2, offset);

   int count = 0;
   while (sqlite3_step(stmt) == SQLITE_ROW && count < max_artists) {
      const char *name = (const char *)sqlite3_column_text(stmt, 0);
      if (name) {
         safe_strncpy(artists[count].name, name, AUDIO_METADATA_STRING_MAX);
         artists[count].album_count = sqlite3_column_int(stmt, 1);
         artists[count].track_count = sqlite3_column_int(stmt, 2);
         count++;
      }
   }

   sqlite3_finalize(stmt);
   pthread_mutex_unlock(&g_music_db_mutex);

   *count_out = count;
   return SUCCESS;
}

int music_db_get_by_artist(const char *artist,
                           music_search_result_t *results,
                           int max_results,
                           int *count_out) {
   if (!artist || !results || max_results <= 0 || !count_out) {
      return FAILURE;
   }
   *count_out = 0;

   pthread_mutex_lock(&g_music_db_mutex);

   if (!g_music_db_initialized) {
      pthread_mutex_unlock(&g_music_db_mutex);
      return FAILURE;
   }

   sqlite3_stmt *stmt = NULL;
   int rc = sqlite3_prepare_v2(g_music_db, SQL_GET_BY_ARTIST, -1, &stmt, NULL);
   if (rc != SQLITE_OK) {
      OLOG_ERROR("music_db_get_by_artist: prepare failed: %s", sqlite3_errmsg(g_music_db));
      pthread_mutex_unlock(&g_music_db_mutex);
      return FAILURE;
   }

   sqlite3_bind_text(stmt, 1, artist, -1, SQLITE_STATIC);
   sqlite3_bind_int(stmt, 2, max_results);

   int count = 0;
   while (sqlite3_step(stmt) == SQLITE_ROW && count < max_results) {
      music_db_populate_row(stmt, &results[count]);
      count++;
   }

   sqlite3_finalize(stmt);
   pthread_mutex_unlock(&g_music_db_mutex);

   *count_out = count;
   return SUCCESS;
}
