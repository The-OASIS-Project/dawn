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
 * Music DB internals shared between music_db.c (lifecycle, scan, browse),
 * music_db_query.c (search, ranked query, album inventory) and music_db_art.c
 * (the scan's album art). Not a public API.
 */

#ifndef MUSIC_DB_INTERNAL_H
#define MUSIC_DB_INTERNAL_H

#include <pthread.h>
#include <sqlite3.h>
#include <stdbool.h>
#include <time.h>

#include "audio/audio_decoder.h"
#include "audio/music_art.h"
#include "audio/music_db.h"

#ifdef __cplusplus
extern "C" {
#endif

/** The module's single connection, the lock serializing every use of it, and
 *  whether init completed. Defined in music_db.c. */
extern sqlite3 *g_music_db;
extern pthread_mutex_t g_music_db_mutex;
extern bool g_music_db_initialized;

/** The single result-row projection shared by every row-returning query. Column
 *  order MUST match music_db_populate_row()'s reads (0 path … 8 art); keeping it
 *  in one macro is what stops a future column from drifting one query out of
 *  contract.  A query appending its own columns reads them from MUSIC_ROW_NCOLS. */
#define MUSIC_ROW_COLS "path, title, artist, album, genre, duration_sec, source, year, art"
#define MUSIC_ROW_NCOLS 9

/** Same-source rows count as one track only when their durations are known and
 *  agree this closely, so a Plex item indexed twice collapses but two distinct
 *  tracks that share a title on one album (e.g. a repeated "Interlude") survive.
 *  Collapse is pairwise, so a chain of copies each within the slack of the
 *  previous one collapses to its earliest row. */
#define MUSIC_DEDUP_DURATION_SLACK_SEC 2
#define MUSIC_DB_STR_(x) #x
#define MUSIC_DB_STR(x) MUSIC_DB_STR_(x)

/** Dedup condition: a row is hidden when another row has the same artist+album+
 *  title (NOCASE) and either comes from a higher-priority source (lower enum
 *  value), or is an earlier copy from the SAME source with the same genre and year
 *  and a matching known duration (a library indexed twice). Requiring equal genre
 *  and year means a same-source copy is never hidden by one that a genre/year
 *  filter would reject. The "source <=" bound makes this ONE idx_music_dedup range
 *  seek (the "+" keeps the id test off the index); the OR then filters the few
 *  rows it finds. IS (not =) so NULL IS NULL. @p cross_extra is ANDed onto the
 *  cross-source branch, @p same_extra onto the same-source one (which on its own
 *  also matches a lower source: the cross branch hides those rows anyway). */
#define MUSIC_DEDUP_EXISTS_2(cross_extra, same_extra)                                     \
   "NOT EXISTS ("                                                                         \
   "   SELECT 1 FROM music_metadata m2 "                                                  \
   "   WHERE m2.artist IS music_metadata.artist COLLATE NOCASE "                          \
   "   AND m2.album IS music_metadata.album COLLATE NOCASE "                              \
   "   AND m2.title IS music_metadata.title COLLATE NOCASE "                              \
   "   AND m2.source <= music_metadata.source AND +m2.id <> music_metadata.id "           \
   "   AND ((m2.source < music_metadata.source" cross_extra ") "                          \
   "        OR (m2.id < music_metadata.id" same_extra " "                                 \
   "            AND m2.genre IS music_metadata.genre "                                    \
   "            AND m2.year IS music_metadata.year "                                      \
   "            AND m2.duration_sec > 0 AND music_metadata.duration_sec > 0 "             \
   "            AND abs(m2.duration_sec - music_metadata.duration_sec) <= " MUSIC_DB_STR( \
       MUSIC_DEDUP_DURATION_SLACK_SEC) "))"                                               \
                                       ") "

/** Plain dedup (browse, stats, unfiltered search). */
#define MUSIC_DEDUP_EXISTS_(cross_extra) MUSIC_DEDUP_EXISTS_2(cross_extra, "")

#define MUSIC_DEDUP_EXISTS MUSIC_DEDUP_EXISTS_("")

/** Dedup for queries filtering on genre or year: a higher-priority source only
 *  hides a copy whose genre and year it shares, so a local copy with different
 *  (or missing) tags can't hide the Plex copy that matches the filter. Such
 *  copies may then both appear — only under these filters. */
#define MUSIC_DEDUP_EXISTS_TAGGED                                              \
   MUSIC_DEDUP_EXISTS_(" AND m2.genre IS music_metadata.genre AND m2.year IS " \
                       "music_metadata.year")

/** Dedup clause appended after an existing WHERE condition. */
#define MUSIC_DEDUP_CLAUSE "AND " MUSIC_DEDUP_EXISTS

/** Dedup for a query filtered to one source: another source's copy never hides
 *  a row (the cross-source branch is off), so the local copy of a track can't
 *  hide its Plex copy; a library indexed twice still collapses. */
#define MUSIC_DEDUP_EXISTS_SAME_SOURCE \
   MUSIC_DEDUP_EXISTS_2(" AND 0", " AND m2.source = music_metadata.source")

/** Dedup clause for queries that have no preceding WHERE condition. */
#define MUSIC_DEDUP_WHERE "WHERE " MUSIC_DEDUP_EXISTS

/**
 * @brief Populate a result row from a statement using the MUSIC_ROW_COLS projection
 */
void music_db_populate_row(sqlite3_stmt *stmt, music_search_result_t *r);

/**
 * @brief Register the music matching SQL functions on a connection
 *
 * Adds music_score(artist, title, album, genre, needle), music_match(field,
 * needle), music_album_key(album, artist) and music_fold(text), all deterministic
 * and backed by music_rank.c. They exist ONLY on the connection passed here, so
 * they must only be used in ad-hoc queries run on g_music_db — never in a schema
 * object (index, view, trigger, generated column, CHECK), or other connections
 * (the Plex sync handle, the sqlite3 CLI) would fail with "no such function".
 *
 * @return SUCCESS or FAILURE
 */
int music_db_register_functions(sqlite3 *db);

/**
 * @brief The album folder a local track's copy of its album is: the track's
 *        folder, with a disc folder taken as the album's ("Album/Disc 2" and
 *        "Album - Disc 2" are both "Album")
 *
 * @param out Receives the folder (NUL-terminated; empty with no '/')
 * @param disc_out Receives the disc number the folder names, or 0
 */
void music_db_album_folder(const char *path, char *out, size_t cap, uint32_t *disc_out);

/**
 * @brief Insert or replace a local track's row from its tags (the scan's write)
 *
 * @param path  Full path of the file
 * @param mtime Its modification time
 * @param meta  Its tags
 * @param art   Its cover's art name (music_art.h), or NULL / "" for none
 * @return SUCCESS or FAILURE. Caller holds g_music_db_mutex.
 */
int music_db_insert_track(const char *path,
                          time_t mtime,
                          const audio_metadata_t *meta,
                          const char *art);

/** Whether a file name has an extension the scan reads (a track) */
bool music_db_is_audio_name(const char *filename);

/**
 * @brief Let waiting searches in if the scan has held its transaction long
 *        enough (the scan's own pacing).  Scan thread only, lock held.
 */
void music_db_scan_yield_if_due(void);

/** One kind of a folder's cover, looked up when a track in it first needs one */
typedef struct {
   const char *path;
   int (*find)(const char *folder, char name[MUSIC_ART_NAME_MAX]);
   bool looked;
   bool failed; /* couldn't be read or stored: worth trying next scan */
   char name[MUSIC_ART_NAME_MAX];
} music_folder_cover_t;

/** A scan frame's album art: the folder's covers and whether its tracks'
 *  art must be picked again (music_db_art.c) */
typedef struct {
   const char *dir_path;
   char album_dir[MUSIC_DB_PATH_MAX]; /* a disc folder's album folder, else "" */
   music_folder_cover_t embedded;     /* a picture in another of its tracks */
   music_folder_cover_t named;        /* its cover file */
   music_folder_cover_t album;        /* its album folder's cover file */
   uint64_t art_sig;                  /* what its art depends on, now */
   uint64_t album_sig;                /* the same for its album folder */
   bool stale;                        /* its covers or tracks changed: pick every track's art */
   bool incomplete;                   /* a cover or row couldn't be written: don't record it */
} music_folder_art_t;

/** Open (at init) and close (at cleanup) music_db_get_arts()'s own read-only
 *  connection to the database at @p db_path */
void music_db_art_reader_open(const char *db_path);
void music_db_art_reader_close(void);

/**
 * @brief Start a folder's art: find its album folder and whether it changed
 *
 * Caller holds g_music_db_mutex (the scan's transaction).
 *
 * @param fa The folder's art state (filled in)
 * @param dir_path The folder (kept by pointer: it must outlive @p fa)
 */
void music_folder_art_begin(music_folder_art_t *fa, const char *dir_path);

/**
 * @brief A track's cover, the first of: its own picture, a picture embedded in
 *        another track of its folder, its folder's cover file, and (in a disc
 *        folder) its album folder's
 *
 * @param fa The folder's art state from music_folder_art_begin()
 * @param pic The track's own picture (may be empty)
 * @param art Its art name, "" when none
 * @return SUCCESS, or FAILURE if a cover couldn't be read or stored (the track
 *         may lack art it should have, until the next scan)
 */
int music_folder_art_pick(music_folder_art_t *fa,
                          const audio_picture_t *pic,
                          char art[MUSIC_ART_NAME_MAX]);

/**
 * @brief Finish a folder: record what its art depended on, unless something
 *        couldn't be written (then the next scan picks it again)
 *
 * @param fa The folder's art state from music_folder_art_begin()
 */
void music_folder_art_end(music_folder_art_t *fa);

/**
 * @brief Every row's first column of a prepared statement, as strings
 *
 * Steps @p stmt to its end (NULL values skipped).  All or nothing: a list
 * missing rows would mislead a caller acting on what isn't in it.
 *
 * @param stmt A prepared, bound statement; the caller finalizes it
 * @param list_out The strings (free with music_db_text_list_free()), NULL on FAILURE
 * @param count_out How many
 * @return SUCCESS, or FAILURE if a step or an allocation failed (nothing listed)
 */
int music_db_text_list(sqlite3_stmt *stmt, char ***list_out, size_t *count_out);

/** Free a music_db_text_list() list (NULL is fine) */
void music_db_text_list_free(char **list, size_t count);

/**
 * @brief Set a track's cover, leaving the rest of its row (and its id) as it is
 *
 * @param path Full path of the file
 * @param art  Its cover's art name, or NULL / "" for none
 * @return SUCCESS or FAILURE. Caller holds g_music_db_mutex.
 */
int music_db_set_art(const char *path, const char *art);

/** How many times the library has changed (music_db_library_changed()) */
unsigned music_db_library_generation(void);

/** Drop the cached album list. Caller holds g_music_db_mutex. */
void music_db_album_cache_clear(void);

#ifdef __cplusplus
}
#endif

#endif /* MUSIC_DB_INTERNAL_H */
