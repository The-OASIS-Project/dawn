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
 * Unit tests for music_db.c — search, dedup, browse, source abstraction.
 * Uses a temp-file SQLite database with direct SQL inserts for test data.
 */

#define _GNU_SOURCE /* nftw */
#include <fcntl.h>
#include <limits.h>
#include <sodium.h>
#include <sqlite3.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "audio/audio_decoder.h"
#include "audio/music_art.h"
#include "audio/music_db.h"
#include "audio/music_db_internal.h"
#include "audio/music_rank.h"
#include "audio/music_source.h"
#include "core/image_sniff.h"
#include "dawn_error.h"
#include "test_files.h"

/* =============================================================================
 * Stubs for symbols referenced by music_db.c but not exercised in tests
 * ============================================================================= */

/* audio_decoder_get_extensions() — called by is_supported_extension() in scan path only */
static const char *stub_extensions[] = { ".flac", ".mp3", ".ogg", NULL };
const char **audio_decoder_get_extensions(void) {
   return (const char **)stub_extensions;
}

/* audio_decoder_get_metadata() for the scan test: a "track" whose file starts
 * "PIC:" carries the rest of the file as its embedded picture */
#define STUB_PIC_PREFIX "PIC:"
#define STUB_FAIL "FAIL"
#define STUB_TITLE "TITLE:"
int audio_decoder_get_metadata(const char *path,
                               audio_metadata_t *metadata,
                               audio_picture_t *picture) {
   memset(metadata, 0, sizeof(*metadata));
   if (picture) {
      memset(picture, 0, sizeof(*picture));
   }
   FILE *f = fopen(path, "rb");
   if (!f) {
      return 0;
   }
   uint8_t buf[256];
   size_t n = fread(buf, 1, sizeof(buf), f);
   fclose(f);
   if (n >= sizeof(STUB_FAIL) - 1 && memcmp(buf, STUB_FAIL, sizeof(STUB_FAIL) - 1) == 0) {
      return AUDIO_DECODER_ERR_OPEN; /* a file that can't be read now */
   }
   if (n > sizeof(STUB_TITLE) - 1 && memcmp(buf, STUB_TITLE, sizeof(STUB_TITLE) - 1) == 0) {
      size_t len = n - (sizeof(STUB_TITLE) - 1);
      if (len >= sizeof(metadata->title)) {
         len = sizeof(metadata->title) - 1;
      }
      memcpy(metadata->title, buf + sizeof(STUB_TITLE) - 1, len);
      metadata->title[len] = '\0';
      metadata->has_metadata = true;
   }
   size_t pre = sizeof(STUB_PIC_PREFIX) - 1;
   if (picture && n > pre && memcmp(buf, STUB_PIC_PREFIX, pre) == 0) {
      audio_picture_offer(picture, "image/jpeg", 10, AUDIO_PICTURE_TYPE_FRONT, buf + pre, n - pre);
   }
   return 0;
}

/* =============================================================================
 * Unity Test Framework
 * ============================================================================= */

#include "unity.h"

/* =============================================================================
 * Setup / Teardown
 * ============================================================================= */

static char g_db_path[256];
static sqlite3 *g_test_db = NULL; /* Second handle for inserting test data */

static void setup_db(void) {
   snprintf(g_db_path, sizeof(g_db_path), "/tmp/test_music_db_XXXXXX");
   int fd = mkstemp(g_db_path);
   if (fd < 0) {
      fprintf(stderr, "mkstemp failed\n");
      exit(1);
   }
   close(fd);

   int rc = music_db_init(g_db_path);
   if (rc != 0) {
      fprintf(stderr, "music_db_init failed: %d\n", rc);
      exit(1);
   }

   rc = sqlite3_open(g_db_path, &g_test_db);
   if (rc != SQLITE_OK) {
      fprintf(stderr, "sqlite3_open test handle failed\n");
      exit(1);
   }
   sqlite3_busy_timeout(g_test_db, 5000);
}

static void teardown_db(void) {
   if (g_test_db) {
      sqlite3_close(g_test_db);
      g_test_db = NULL;
   }
   music_db_cleanup();
   unlink(g_db_path);
}

/** Insert a track row directly via the test handle */
static void insert_track(const char *path,
                         const char *title,
                         const char *artist,
                         const char *album,
                         const char *genre,
                         int source,
                         int duration) {
   const char *sql = "INSERT OR REPLACE INTO music_metadata "
                     "(path, mtime, title, artist, album, genre, source, duration_sec) "
                     "VALUES (?, 1000, ?, ?, ?, ?, ?, ?)";
   sqlite3_stmt *stmt = NULL;
   sqlite3_prepare_v2(g_test_db, sql, -1, &stmt, NULL);
   sqlite3_bind_text(stmt, 1, path, -1, SQLITE_STATIC);
   sqlite3_bind_text(stmt, 2, title, -1, SQLITE_STATIC);
   sqlite3_bind_text(stmt, 3, artist, -1, SQLITE_STATIC);
   sqlite3_bind_text(stmt, 4, album, -1, SQLITE_STATIC);
   sqlite3_bind_text(stmt, 5, genre, -1, SQLITE_STATIC);
   sqlite3_bind_int(stmt, 6, source);
   sqlite3_bind_int(stmt, 7, duration);
   sqlite3_step(stmt);
   sqlite3_finalize(stmt);
}

/** Clear all rows between test groups */
static void clear_tracks(void) {
   sqlite3_exec(g_test_db, "DELETE FROM music_metadata", NULL, NULL, NULL);
   music_db_library_changed();
}

/** Free-text search through the ranked query core (strict). */
static void search_text(const char *text, music_search_result_t *results, int max, int *count) {
   music_query_t q = { .text = text };
   *count = 0;
   music_db_query(&q, results, max, count);
}

/* =============================================================================
 * Group 1: music_source abstraction (no DB needed)
 * ============================================================================= */

static void test_source_names(void) {
   printf("\n--- test_source_names ---\n");
   TEST_ASSERT_TRUE_MESSAGE(strcmp(music_source_name(MUSIC_SOURCE_LOCAL), "local") == 0,
                            "LOCAL source name is 'local'");
   TEST_ASSERT_TRUE_MESSAGE(strcmp(music_source_name(MUSIC_SOURCE_PLEX), "plex") == 0,
                            "PLEX source name is 'plex'");
   TEST_ASSERT_TRUE_MESSAGE(strcmp(music_source_name(99), "unknown") == 0,
                            "Invalid source name is 'unknown'");
}

static void test_source_prefixes(void) {
   printf("\n--- test_source_prefixes ---\n");
   TEST_ASSERT_TRUE_MESSAGE(strcmp(music_source_path_prefix(MUSIC_SOURCE_LOCAL), "") == 0,
                            "LOCAL prefix is empty");
   TEST_ASSERT_TRUE_MESSAGE(strcmp(music_source_path_prefix(MUSIC_SOURCE_PLEX), "plex:") == 0,
                            "PLEX prefix is 'plex:'");
   TEST_ASSERT_TRUE_MESSAGE(strcmp(music_source_path_prefix(99), "") == 0,
                            "Invalid source prefix is empty");
}

static void test_source_from_path(void) {
   printf("\n--- test_source_from_path ---\n");
   TEST_ASSERT_TRUE_MESSAGE(music_source_from_path("/home/user/Music/song.flac") ==
                                MUSIC_SOURCE_LOCAL,
                            "Local path identified as LOCAL");
   TEST_ASSERT_TRUE_MESSAGE(music_source_from_path("plex:/library/parts/123/file.mp3") ==
                                MUSIC_SOURCE_PLEX,
                            "plex: path identified as PLEX");
   TEST_ASSERT_TRUE_MESSAGE(music_source_from_path(NULL) == MUSIC_SOURCE_LOCAL,
                            "NULL path returns LOCAL");
   TEST_ASSERT_FALSE_MESSAGE(music_source_is_remote(MUSIC_SOURCE_LOCAL), "LOCAL isn't remote");
   TEST_ASSERT_TRUE_MESSAGE(music_source_is_remote(MUSIC_SOURCE_PLEX), "PLEX is remote");
}

/* =============================================================================
 * Group 2: Init and schema
 * ============================================================================= */

static void test_init_cleanup(void) {
   printf("\n--- test_init_cleanup ---\n");

   /* Already initialized by setup_db() */
   TEST_ASSERT_TRUE_MESSAGE(music_db_is_initialized() == true, "DB is initialized after init");

   /* Cleanup */
   music_db_cleanup();
   TEST_ASSERT_TRUE_MESSAGE(music_db_is_initialized() == false, "DB not initialized after cleanup");

   /* Double cleanup is safe */
   music_db_cleanup();
   TEST_ASSERT_TRUE_MESSAGE(music_db_is_initialized() == false, "Double cleanup is safe");

   /* Re-init for remaining tests */
   int rc = music_db_init(g_db_path);
   TEST_ASSERT_TRUE_MESSAGE(rc == 0, "Re-init succeeds");
   TEST_ASSERT_TRUE_MESSAGE(music_db_is_initialized() == true, "DB initialized after re-init");
}

static void test_schema_migration_idempotent(void) {
   printf("\n--- test_schema_migration_idempotent ---\n");

   /* Calling init again on same DB should succeed (idempotent) */
   music_db_cleanup();
   int rc = music_db_init(g_db_path);
   TEST_ASSERT_TRUE_MESSAGE(rc == 0, "Second init on same DB succeeds");
   TEST_ASSERT_TRUE_MESSAGE(music_db_is_initialized() == true, "DB initialized after second init");
}

/* A track's album copy is its folder; a disc folder is its album's */
static void check_folder(const char *path, const char *want, uint32_t want_disc) {
   char out[512];
   uint32_t disc = 99;
   music_db_album_folder(path, out, sizeof(out), &disc);
   TEST_ASSERT_EQUAL_STRING_MESSAGE(want, out, path);
   TEST_ASSERT_EQUAL_UINT32_MESSAGE(want_disc, disc, path);
}

static void test_album_folder(void) {
   check_folder("/m/Artist/Album/01 One.flac", "/m/Artist/Album", 0);
   check_folder("/m/Artist/Album/Disc 2/01 One.flac", "/m/Artist/Album", 2);
   check_folder("/m/Artist/Album/CD1/01 One.flac", "/m/Artist/Album", 1);
   check_folder("/m/Artist/Album/disk_3/01 One.flac", "/m/Artist/Album", 3);
   check_folder("/m/BTTF (Complete Score) - Disc 1/01 Main.mp3", "/m/BTTF (Complete Score)", 1);
   check_folder("/m/MHA 2nd OST [Disk 2]/01 A.flac", "/m/MHA 2nd OST", 2);
   check_folder("/m/Abbey Road (CD 1)/01 A.flac", "/m/Abbey Road", 1);
   /* Numbers that aren't discs */
   check_folder("/m/Blink-182/Enema/01 A.flac", "/m/Blink-182/Enema", 0);
   check_folder("/m/Album (Remastered 2003)/01 A.flac", "/m/Album (Remastered 2003)", 0);
   check_folder("/m/Iron Man 2/01 A.flac", "/m/Iron Man 2", 0);
   check_folder("/m/NCD 3/01 A.flac", "/m/NCD 3", 0);
   check_folder("nofolder.flac", "", 0);
}

/* The scan's write stores the album copy, album artist and numbers; a disc the
 * folder names wins over the tag, and unknown numbers are NULL */
static void test_insert_stores_album_identity(void) {
   clear_tracks();
   audio_metadata_t meta;
   memset(&meta, 0, sizeof(meta));
   strcpy(meta.title, "Three");
   strcpy(meta.album, "Album");
   strcpy(meta.album_artist, "Band");
   meta.track_no = 3;
   meta.disc_no = 1;
   pthread_mutex_lock(&g_music_db_mutex);
   TEST_ASSERT_EQUAL_INT(SUCCESS,
                         music_db_insert_track("/m/Band/Album/Disc 2/03.flac", 1, &meta, NULL));
   meta.track_no = 0;
   meta.disc_no = 0;
   meta.album_artist[0] = '\0';
   TEST_ASSERT_EQUAL_INT(SUCCESS, music_db_insert_track("/m/Band/Other/01.flac", 1, &meta, NULL));
   pthread_mutex_unlock(&g_music_db_mutex);

   sqlite3_stmt *st = NULL;
   sqlite3_prepare_v2(g_test_db,
                      "SELECT album_id, album_artist, track_no, disc_no FROM music_metadata "
                      "ORDER BY path",
                      -1, &st, NULL);
   TEST_ASSERT_EQUAL_INT(SQLITE_ROW, sqlite3_step(st));
   TEST_ASSERT_EQUAL_STRING("/m/Band/Album", (const char *)sqlite3_column_text(st, 0));
   TEST_ASSERT_EQUAL_STRING("Band", (const char *)sqlite3_column_text(st, 1));
   TEST_ASSERT_EQUAL_INT(3, sqlite3_column_int(st, 2));
   TEST_ASSERT_EQUAL_INT(2, sqlite3_column_int(st, 3));
   TEST_ASSERT_EQUAL_INT(SQLITE_ROW, sqlite3_step(st));
   TEST_ASSERT_EQUAL_STRING("/m/Band/Other", (const char *)sqlite3_column_text(st, 0));
   TEST_ASSERT_EQUAL_INT(SQLITE_NULL, sqlite3_column_type(st, 1));
   TEST_ASSERT_EQUAL_INT(SQLITE_NULL, sqlite3_column_type(st, 2));
   TEST_ASSERT_EQUAL_INT(SQLITE_NULL, sqlite3_column_type(st, 3));
   sqlite3_finalize(st);
   clear_tracks();
}

/* An older database gets its local rows' album copies at once */
static void test_migration_fills_album_folders(void) {
   clear_tracks();
   insert_track("/music/A/Album/Disc 1/01.flac", "One", "A", "Album", NULL, MUSIC_SOURCE_LOCAL,
                100);
   insert_track("plex:/library/parts/1/x.flac", "One", "A", "Album", NULL, MUSIC_SOURCE_PLEX, 100);
   sqlite3_exec(g_test_db, "UPDATE music_metadata SET album_id = NULL; PRAGMA user_version = 1",
                NULL, NULL, NULL);
   music_db_cleanup();
   TEST_ASSERT_EQUAL_INT(SUCCESS, music_db_init(g_db_path));

   sqlite3_stmt *st = NULL;
   sqlite3_prepare_v2(g_test_db, "SELECT album_id FROM music_metadata ORDER BY source", -1, &st,
                      NULL);
   TEST_ASSERT_EQUAL_INT(SQLITE_ROW, sqlite3_step(st));
   TEST_ASSERT_EQUAL_STRING("/music/A/Album", (const char *)sqlite3_column_text(st, 0));
   TEST_ASSERT_EQUAL_INT(SQLITE_ROW, sqlite3_step(st));
   TEST_ASSERT_NULL(sqlite3_column_text(st, 0)); /* Plex fills on its sync */
   sqlite3_finalize(st);
   sqlite3_prepare_v2(g_test_db, "PRAGMA user_version", -1, &st, NULL);
   TEST_ASSERT_EQUAL_INT(SQLITE_ROW, sqlite3_step(st));
   TEST_ASSERT_EQUAL_INT(2, sqlite3_column_int(st, 0));
   sqlite3_finalize(st);
   clear_tracks();
}

/* =============================================================================
 * Albums: copies grouped into albums, a copy's tracks in order
 * ============================================================================= */

/** Insert a row with its album identity (NULL / 0 = unknown) */
static void add_album_track(const char *path,
                            const char *title,
                            const char *artist,
                            const char *album,
                            const char *album_id,
                            const char *album_artist,
                            int track_no,
                            int disc_no,
                            int source) {
   const char *sql = "INSERT INTO music_metadata (path, mtime, title, artist, album, source, "
                     "duration_sec, album_id, album_artist, track_no, disc_no) "
                     "VALUES (?, 1000, ?, ?, ?, ?, 200, ?, ?, ?, ?)";
   sqlite3_stmt *st = NULL;
   sqlite3_prepare_v2(g_test_db, sql, -1, &st, NULL);
   sqlite3_bind_text(st, 1, path, -1, SQLITE_STATIC);
   sqlite3_bind_text(st, 2, title, -1, SQLITE_STATIC);
   sqlite3_bind_text(st, 3, artist, -1, SQLITE_STATIC);
   sqlite3_bind_text(st, 4, album, -1, SQLITE_STATIC);
   sqlite3_bind_int(st, 5, source);
   sqlite3_bind_text(st, 6, album_id, -1, SQLITE_STATIC);
   sqlite3_bind_text(st, 7, album_artist, -1, SQLITE_STATIC);
   if (track_no) {
      sqlite3_bind_int(st, 8, track_no);
   }
   if (disc_no) {
      sqlite3_bind_int(st, 9, disc_no);
   }
   TEST_ASSERT_EQUAL_INT(SQLITE_DONE, sqlite3_step(st));
   sqlite3_finalize(st);
   music_db_library_changed();
}

static int find_albums(const char *album,
                       const char *artist,
                       music_album_choice_t *out,
                       int max,
                       int *total) {
   int count = -1;
   TEST_ASSERT_EQUAL_INT(SUCCESS, music_db_album_find(album, artist, out, max, 0, &count, total));
   return count;
}

/* Same name by different artists: two albums; an artist narrows to one */
static void test_album_find_same_name_artists(void) {
   clear_tracks();
   const int L = MUSIC_SOURCE_LOCAL;
   add_album_track("/m/mp3/Tom Petty/Greatest Hits/01.mp3", "Free Fallin'", "Tom Petty",
                   "Greatest Hits", "/m/mp3/Tom Petty/Greatest Hits", "Tom Petty", 1, 1, L);
   add_album_track("/m/mp3/Tom Petty/Greatest Hits/02.mp3", "Refugee", "Tom Petty", "Greatest Hits",
                   "/m/mp3/Tom Petty/Greatest Hits", "Tom Petty", 2, 1, L);
   add_album_track("/m/flac/Tom Petty/Greatest Hits/01.flac", "Free Fallin'", "Tom Petty",
                   "Greatest Hits (Remastered)", "/m/flac/Tom Petty/Greatest Hits", "Tom Petty", 1,
                   0, L);
   add_album_track("/m/Queen/Greatest Hits/01.flac", "Bohemian Rhapsody", "Queen", "Greatest Hits",
                   "/m/Queen/Greatest Hits", NULL, 1, 0, L);

   music_album_choice_t a[8];
   int total = 0;
   TEST_ASSERT_EQUAL_INT(2, find_albums("Greatest Hits", NULL, a, 8, &total));
   TEST_ASSERT_EQUAL_INT(2, total);
   TEST_ASSERT_TRUE(a[0].exact);
   TEST_ASSERT_TRUE(a[1].exact);
   TEST_ASSERT_EQUAL_STRING("Queen", a[0].artist);
   TEST_ASSERT_EQUAL_INT(1, a[0].copies);
   TEST_ASSERT_EQUAL_STRING("Tom Petty", a[1].artist);
   TEST_ASSERT_EQUAL_INT(2, a[1].copies);
   TEST_ASSERT_EQUAL_INT(2, a[1].track_count); /* the copy with the most tracks */
   TEST_ASSERT_EQUAL_INT(1, a[1].first_track);
   TEST_ASSERT_EQUAL_INT(2, a[1].last_track);
   TEST_ASSERT_EQUAL_STRING("Greatest Hits", a[1].name);

   TEST_ASSERT_EQUAL_INT(1, find_albums("Greatest Hits", "Queen", a, 8, NULL));
   TEST_ASSERT_EQUAL_STRING("Queen", a[0].artist);

   /* Paging */
   int count = -1;
   TEST_ASSERT_EQUAL_INT(SUCCESS,
                         music_db_album_find("Greatest Hits", NULL, a, 1, 1, &count, &total));
   TEST_ASSERT_EQUAL_INT(1, count);
   TEST_ASSERT_EQUAL_INT(2, total);
   TEST_ASSERT_EQUAL_STRING("Tom Petty", a[0].artist);
   clear_tracks();
}

/* Local and Plex copies of one album are one album; the album artist without a
 * tag is the most common track artist; a sequel is its own album, the exact name
 * first */
static void test_album_find_copies_and_sequels(void) {
   clear_tracks();
   const int L = MUSIC_SOURCE_LOCAL;
   const int P = MUSIC_SOURCE_PLEX;
   add_album_track("/m/Iron Man/01.flac", "Driving With The Top Down", "Ramin Djawadi", "Iron Man",
                   "/m/Iron Man", NULL, 1, 0, L);
   add_album_track("/m/Iron Man/02.flac", "Merchant Of Death", "Ramin Djawadi", "Iron Man",
                   "/m/Iron Man", NULL, 2, 0, L);
   add_album_track("/m/Iron Man/03.flac", "Iron Man", "Black Sabbath", "Iron Man", "/m/Iron Man",
                   NULL, 3, 0, L);
   add_album_track("plex:/library/parts/1/a.flac", "Driving With The Top Down", "Ramin Djawadi",
                   "Iron Man", "plex:100", NULL, 1, 1, P);
   add_album_track("plex:/library/parts/2/b.flac", "Merchant Of Death", "Ramin Djawadi", "Iron Man",
                   "plex:100", NULL, 2, 1, P);
   add_album_track("/m/Iron Man 2/01.flac", "Shoot To Thrill", "AC/DC", "Iron Man 2",
                   "/m/Iron Man 2", NULL, 1, 0, L);

   music_album_choice_t a[8];
   TEST_ASSERT_EQUAL_INT(2, find_albums("Iron Man", NULL, a, 8, NULL));
   TEST_ASSERT_EQUAL_STRING("Iron Man", a[0].name);
   TEST_ASSERT_TRUE(a[0].exact);
   TEST_ASSERT_EQUAL_STRING("Ramin Djawadi", a[0].artist);
   TEST_ASSERT_EQUAL_INT(2, a[0].copies);
   TEST_ASSERT_EQUAL_INT(3, a[0].track_count);
   TEST_ASSERT_EQUAL_INT(L, a[0].source);
   TEST_ASSERT_EQUAL_STRING("Iron Man 2", a[1].name);
   TEST_ASSERT_FALSE(a[1].exact);

   /* A track artist on the album finds it too */
   TEST_ASSERT_EQUAL_INT(1, find_albums("Iron Man", "Black Sabbath", a, 8, NULL));
   TEST_ASSERT_EQUAL_STRING("Iron Man", a[0].name);
   clear_tracks();
}

/* A blank album artist and "Various Artists" are the same; equal copies play
 * the local one; rows without an album copy are skipped */
static void test_album_find_various_and_ties(void) {
   clear_tracks();
   add_album_track("plex:/library/parts/3/c.flac", "Main Title", "Various Artists", "Warcraft III",
                   "plex:200", NULL, 1, 1, MUSIC_SOURCE_PLEX);
   add_album_track("/m/Warcraft III/01.flac", "Main Title", NULL, "Warcraft III", "/m/Warcraft III",
                   NULL, 1, 0, MUSIC_SOURCE_LOCAL);
   add_album_track("/m/loose.flac", "Main Title", NULL, "Warcraft III", NULL, NULL, 0, 0,
                   MUSIC_SOURCE_LOCAL);
   add_album_track("/m/Warcraft III/untagged.flac", "Untagged", NULL, NULL, "/m/Warcraft III", NULL,
                   0, 0, MUSIC_SOURCE_LOCAL);

   music_album_choice_t a[4];
   TEST_ASSERT_EQUAL_INT(1, find_albums("warcraft", NULL, a, 4, NULL));
   TEST_ASSERT_EQUAL_INT(2, a[0].copies);
   TEST_ASSERT_EQUAL_INT(MUSIC_SOURCE_LOCAL, a[0].source);
   TEST_ASSERT_EQUAL_INT(1, a[0].track_count);
   TEST_ASSERT_EQUAL_INT(0, find_albums("Nothing Like This", NULL, a, 4, NULL));
   TEST_ASSERT_EQUAL_INT(1, find_albums(NULL, NULL, a, 4, NULL)); /* no blank album */
   clear_tracks();
}

/* A folder holding several albums holds a copy of each; a trailing " - <artist>"
 * named in the request is still the exact name */
static void test_album_find_flat_folder(void) {
   clear_tracks();
   const char *dir = "/m/Tom Petty";
   const int L = MUSIC_SOURCE_LOCAL;
   add_album_track("/m/Tom Petty/a.mp3", "Refugee", "Tom Petty", "Damn The Torpedoes", dir, NULL, 1,
                   0, L);
   add_album_track("/m/Tom Petty/b.mp3", "Here Comes My Girl", "Tom Petty", "Damn The Torpedoes",
                   dir, NULL, 2, 0, L);
   add_album_track("/m/Tom Petty/c.mp3", "Free Fallin'", "Tom Petty", "Greatest Hits - Tom Petty",
                   dir, NULL, 1, 0, L);

   music_album_choice_t a[4];
   TEST_ASSERT_EQUAL_INT(1, find_albums("Greatest Hits", NULL, a, 4, NULL));
   TEST_ASSERT_EQUAL_STRING("Greatest Hits - Tom Petty", a[0].name);
   TEST_ASSERT_EQUAL_INT(1, a[0].track_count);
   music_search_result_t t[4];
   int count = -1;
   TEST_ASSERT_EQUAL_INT(SUCCESS, music_db_album_tracks(a[0].id, t, 4, &count));
   TEST_ASSERT_EQUAL_INT(1, count);
   TEST_ASSERT_EQUAL_STRING("Free Fallin'", t[0].title);

   TEST_ASSERT_EQUAL_INT(1, find_albums("Greatest Hits - Tom Petty", "Tom Petty", a, 4, NULL));
   TEST_ASSERT_TRUE(a[0].exact);
   /* Asked for by its tag alone, without an artist */
   TEST_ASSERT_EQUAL_INT(1, find_albums("Greatest Hits - Tom Petty", NULL, a, 4, NULL));
   TEST_ASSERT_TRUE(a[0].exact);

   TEST_ASSERT_EQUAL_INT(1, find_albums("Damn The Torpedoes", NULL, a, 4, NULL));
   TEST_ASSERT_EQUAL_INT(2, a[0].track_count);
   clear_tracks();
}

/* A folder holding each track twice (FLAC and MP3) counts and plays it once;
 * another copy of the album keeps its own tracks */
static void test_album_same_folder_formats(void) {
   clear_tracks();
   const int L = MUSIC_SOURCE_LOCAL;
   add_album_track("/m/flac/A/01.flac", "One", "Band", "Album", "/m/flac/A", NULL, 1, 0, L);
   add_album_track("/m/flac/A/01.mp3", "One", "Band", "Album", "/m/flac/A", NULL, 1, 0, L);
   add_album_track("/m/flac/A/02.flac", "Two", "Band", "Album", "/m/flac/A", NULL, 2, 0, L);
   add_album_track("/m/flac/A/02.mp3", "Two", "Band", "Album", "/m/flac/A", NULL, 2, 0, L);
   add_album_track("/m/mp3/A/01.mp3", "One", "Band", "Album", "/m/mp3/A", NULL, 1, 0, L);

   music_album_choice_t a[2];
   TEST_ASSERT_EQUAL_INT(1, find_albums("Album", NULL, a, 2, NULL));
   TEST_ASSERT_EQUAL_INT(2, a[0].copies);
   TEST_ASSERT_EQUAL_INT(2, a[0].track_count);
   music_search_result_t t[8];
   int count = -1;
   TEST_ASSERT_EQUAL_INT(SUCCESS, music_db_album_tracks(a[0].id, t, 8, &count));
   TEST_ASSERT_EQUAL_INT(2, count);
   TEST_ASSERT_EQUAL_STRING("One", t[0].title);
   TEST_ASSERT_EQUAL_STRING("Two", t[1].title);

   /* A title on two discs of one copy is two tracks */
   add_album_track("/m/flac/A/Disc 2/01.flac", "One", "Band", "Album", "/m/flac/A", NULL, 1, 2, L);
   TEST_ASSERT_EQUAL_INT(SUCCESS, music_db_album_tracks(a[0].id, t, 8, &count));
   TEST_ASSERT_EQUAL_INT(3, count);
   clear_tracks();
}

/* A browse is kept for the next page and rebuilt once the library changes */
static void test_album_browse_cache(void) {
   clear_tracks();
   add_album_track("/m/A/01.flac", "One", "Band", "Alpha", "/m/A", NULL, 1, 0, MUSIC_SOURCE_LOCAL);
   music_album_choice_t a[4];
   int total = 0;
   TEST_ASSERT_EQUAL_INT(1, find_albums(NULL, NULL, a, 4, &total));

   /* A write behind the module's back isn't seen until it's announced */
   sqlite3_exec(g_test_db,
                "INSERT INTO music_metadata (path, mtime, title, artist, album, source, album_id) "
                "VALUES ('/m/B/01.flac', 1, 'Two', 'Band', 'Beta', 0, '/m/B')",
                NULL, NULL, NULL);
   TEST_ASSERT_EQUAL_INT(1, find_albums(NULL, NULL, a, 4, &total));
   music_db_library_changed();
   TEST_ASSERT_EQUAL_INT(2, find_albums(NULL, NULL, a, 4, &total));
   TEST_ASSERT_EQUAL_INT(2, total);

   /* The scan's write announces itself; paging reads the kept list */
   audio_metadata_t meta;
   memset(&meta, 0, sizeof(meta));
   strcpy(meta.title, "Three");
   strcpy(meta.album, "Gamma");
   pthread_mutex_lock(&g_music_db_mutex);
   TEST_ASSERT_EQUAL_INT(SUCCESS, music_db_insert_track("/m/C/01.flac", 1, &meta, NULL));
   pthread_mutex_unlock(&g_music_db_mutex);
   int count = -1;
   TEST_ASSERT_EQUAL_INT(SUCCESS, music_db_album_find(NULL, NULL, a, 1, 2, &count, &total));
   TEST_ASSERT_EQUAL_INT(1, count);
   TEST_ASSERT_EQUAL_INT(3, total);
   TEST_ASSERT_EQUAL_STRING("Gamma", a[0].name);
   clear_tracks();
}

/* A copy plays by disc, then track number (unknown last), then path; an unknown
 * disc is disc 1 */
static void test_album_tracks_order(void) {
   clear_tracks();
   const char *id = "/m/BTTF";
   const int L = MUSIC_SOURCE_LOCAL;
   add_album_track("/m/BTTF - Disc 2/01.mp3", "D2T1", "Alan Silvestri", "BTTF", id, NULL, 1, 2, L);
   add_album_track("/m/BTTF - Disc 1/02.mp3", "D1T2", "Alan Silvestri", "BTTF", id, NULL, 2, 1, L);
   add_album_track("/m/BTTF - Disc 1/zz.mp3", "D1UN", "Alan Silvestri", "BTTF", id, NULL, 0, 1, L);
   add_album_track("/m/BTTF - Disc 1/01.mp3", "D1T1", "Alan Silvestri", "BTTF", id, NULL, 1, 0, L);
   add_album_track("/m/Other/01.mp3", "Other", "Someone", "Other", "/m/Other", NULL, 1, 0, L);

   music_album_choice_t a[2];
   TEST_ASSERT_EQUAL_INT(1, find_albums("BTTF", NULL, a, 2, NULL));
   music_search_result_t t[8];
   int count = -1;
   TEST_ASSERT_EQUAL_INT(SUCCESS, music_db_album_tracks(a[0].id, t, 8, &count));
   TEST_ASSERT_EQUAL_INT(4, count);
   TEST_ASSERT_EQUAL_STRING("D1T1", t[0].title);
   TEST_ASSERT_EQUAL_STRING("D1T2", t[1].title);
   TEST_ASSERT_EQUAL_STRING("D1UN", t[2].title);
   TEST_ASSERT_EQUAL_STRING("D2T1", t[3].title);

   /* Capped, and an id no longer in the library gives nothing */
   TEST_ASSERT_EQUAL_INT(SUCCESS, music_db_album_tracks(a[0].id, t, 2, &count));
   TEST_ASSERT_EQUAL_INT(2, count);
   TEST_ASSERT_EQUAL_INT(SUCCESS, music_db_album_tracks(999999, t, 8, &count));
   TEST_ASSERT_EQUAL_INT(0, count);
   clear_tracks();
}

/* =============================================================================
 * Group 3: Search with dedup
 * ============================================================================= */

static void test_search_basic(void) {
   printf("\n--- test_search_basic ---\n");
   clear_tracks();

   insert_track("/music/a.flac", "Song A", "Artist One", "Album X", "Rock", 0, 200);
   insert_track("/music/b.flac", "Song B", "Artist One", "Album X", "Rock", 0, 180);
   insert_track("/music/c.flac", "Song C", "Artist Two", "Album Y", "Jazz", 0, 240);

   music_search_result_t results[10];
   int count = 0;
   search_text("Artist One", results, 10, &count);

   TEST_ASSERT_TRUE_MESSAGE(count == 2, "Search by artist returns 2 matches");
   if (count >= 1) {
      TEST_ASSERT_TRUE_MESSAGE(strcmp(results[0].artist, "Artist One") == 0,
                               "First result is Artist One");
   }
}

static void test_search_by_title(void) {
   printf("\n--- test_search_by_title ---\n");
   clear_tracks();

   insert_track("/music/a.flac", "Bohemian Rhapsody", "Queen", "Night Opera", "Rock", 0, 355);
   insert_track("/music/b.flac", "Another Song", "Queen", "News", "Rock", 0, 200);

   music_search_result_t results[10];
   int count = 0;
   search_text("Bohemian", results, 10, &count);

   TEST_ASSERT_TRUE_MESSAGE(count == 1, "Search by title finds 1 match");
   if (count >= 1) {
      TEST_ASSERT_TRUE_MESSAGE(strcmp(results[0].title, "Bohemian Rhapsody") == 0, "Title matches");
   }
}

static void test_search_by_album(void) {
   printf("\n--- test_search_by_album ---\n");
   clear_tracks();

   insert_track("/music/a.flac", "Track 1", "Artist", "Dark Side", "Rock", 0, 300);
   insert_track("/music/b.flac", "Track 2", "Artist", "The Wall", "Rock", 0, 250);

   music_search_result_t results[10];
   int count = 0;
   search_text("Dark Side", results, 10, &count);

   TEST_ASSERT_TRUE_MESSAGE(count == 1, "Search by album finds 1 match");
   if (count >= 1) {
      TEST_ASSERT_TRUE_MESSAGE(strcmp(results[0].album, "Dark Side") == 0, "Album matches");
   }
}

static void test_search_by_genre(void) {
   printf("\n--- test_search_by_genre ---\n");
   clear_tracks();

   insert_track("/music/a.flac", "Jazz Song", "Miles", "Kind Of Blue", "Jazz", 0, 300);
   insert_track("/music/b.flac", "Rock Song", "Led Zep", "Led Zep IV", "Rock", 0, 250);

   music_search_result_t results[10];
   int count = 0;
   search_text("Jazz", results, 10, &count);

   /* Should match both the genre "Jazz" AND the title "Jazz Song" — but both belong to same track
    */
   TEST_ASSERT_TRUE_MESSAGE(count == 1, "Search by genre finds 1 match");
   if (count >= 1) {
      TEST_ASSERT_TRUE_MESSAGE(strcmp(results[0].genre, "Jazz") == 0, "Genre matches");
   }
}

static void test_search_dedup_local_wins(void) {
   printf("\n--- test_search_dedup_local_wins ---\n");
   clear_tracks();

   /* Same track on both sources with different case — local (0) should win over plex (1) */
   insert_track("/music/song.flac", "Dedup Song", "Dedup Artist", "Dedup Album", "Rock", 0, 200);
   insert_track("plex:/library/song.mp3", "dedup song", "DEDUP ARTIST", "dedup album", "Rock", 1,
                200);

   music_search_result_t results[10];
   int count = 0;
   search_text("Dedup Song", results, 10, &count);

   TEST_ASSERT_TRUE_MESSAGE(count == 1, "Dedup returns 1 result (not 2)");
   if (count >= 1) {
      TEST_ASSERT_TRUE_MESSAGE(results[0].source == MUSIC_SOURCE_LOCAL, "Local source wins dedup");
      TEST_ASSERT_TRUE_MESSAGE(strncmp(results[0].path, "/music/", 7) == 0, "Local path returned");
   }
}

static void test_remove_source_unshadows_plex(void) {
   printf("\n--- test_remove_source_unshadows_plex ---\n");
   clear_tracks();

   /* A local copy hides the Plex copy; once the local source is gone, the Plex
    * copy is what search returns. */
   insert_track("/music/song.flac", "Shadow Song", "Shadow Artist", "Shadow Album", "Rock", 0, 200);
   insert_track("plex:/library/parts/1/song.mp3", "Shadow Song", "Shadow Artist", "Shadow Album",
                "Rock", 1, 200);
   insert_track("/music/other.flac", "Local Only", "Shadow Artist", "Shadow Album", "Rock", 0, 100);

   int removed = -1;
   TEST_ASSERT_EQUAL_INT(SUCCESS, music_db_remove_source(MUSIC_SOURCE_LOCAL, &removed));
   TEST_ASSERT_EQUAL_INT(2, removed);

   music_search_result_t results[10];
   int count = 0;
   search_text("Shadow Song", results, 10, &count);
   TEST_ASSERT_EQUAL_INT(1, count);
   TEST_ASSERT_EQUAL_INT(MUSIC_SOURCE_PLEX, results[0].source);

   int total = 0;
   music_db_get_track_count(&total);
   TEST_ASSERT_EQUAL_INT(1, total);
}

static void test_search_dedup_plex_only(void) {
   printf("\n--- test_search_dedup_plex_only ---\n");
   clear_tracks();

   /* Track only on Plex — should be returned */
   insert_track("plex:/library/exclusive.mp3", "Plex Only", "Plex Artist", "Plex Album", "Pop", 1,
                180);

   music_search_result_t results[10];
   int count = 0;
   search_text("Plex Only", results, 10, &count);

   TEST_ASSERT_TRUE_MESSAGE(count == 1, "Plex-only track returned");
   if (count >= 1) {
      TEST_ASSERT_TRUE_MESSAGE(results[0].source == MUSIC_SOURCE_PLEX, "Source is PLEX");
   }
}

static void test_search_source_word(void) {
   printf("\n--- test_search_source_word ---\n");
   clear_tracks();

   /* A track on both sources, plus one only on each */
   insert_track("/music/both.flac", "Both Song", "Src Artist", "Src Album", "Rock", 0, 200);
   insert_track("plex:/library/parts/1/both.mp3", "Both Song", "Src Artist", "Src Album", "Rock", 1,
                200);
   insert_track("/music/local.flac", "Local Song", "Src Artist", "Src Album", "Rock", 0, 150);
   insert_track("plex:/library/parts/2/plex.mp3", "Plex Song", "Src Artist", "Src Album", "Rock", 1,
                160);

   music_search_result_t results[10];
   int count = 0;

   /* The Plex copy of a track the local library also has */
   search_text("source:plex Both Song", results, 10, &count);
   TEST_ASSERT_EQUAL_INT(1, count);
   TEST_ASSERT_EQUAL_INT(MUSIC_SOURCE_PLEX, results[0].source);

   /* Anywhere in the text, any case */
   search_text("Both Song SOURCE:Local", results, 10, &count);
   TEST_ASSERT_EQUAL_INT(1, count);
   TEST_ASSERT_EQUAL_INT(MUSIC_SOURCE_LOCAL, results[0].source);

   /* On its own it lists that source, only where the caller shows results */
   music_query_t list = { .text = "source:plex", .list_source = true };
   count = 0;
   music_db_query(&list, results, 10, &count);
   TEST_ASSERT_EQUAL_INT(2, count);
   for (int i = 0; i < count; i++) {
      TEST_ASSERT_EQUAL_INT(MUSIC_SOURCE_PLEX, results[i].source);
   }
   search_text("source:plex", results, 10, &count);
   TEST_ASSERT_EQUAL_INT(0, count);

   /* Too little left to search matches nothing, as that text alone would */
   list.text = "source:plex X";
   count = 0;
   music_db_query(&list, results, 10, &count);
   TEST_ASSERT_EQUAL_INT(0, count);

   /* Punctuation and tabs around the word */
   search_text("Both Song (source:plex)", results, 10, &count);
   TEST_ASSERT_EQUAL_INT(1, count);
   TEST_ASSERT_EQUAL_INT(MUSIC_SOURCE_PLEX, results[0].source);
   search_text("Both Song\tsource:plex,", results, 10, &count);
   TEST_ASSERT_EQUAL_INT(1, count);
   TEST_ASSERT_EQUAL_INT(MUSIC_SOURCE_PLEX, results[0].source);

   /* Punctuation left behind isn't something to match */
   list.text = "(source:plex)";
   count = 0;
   music_db_query(&list, results, 10, &count);
   TEST_ASSERT_EQUAL_INT(2, count);

   /* The structured field does the same, and wins over a word in the text */
   music_query_t q = { .text = "Both Song", .has_source = true, .source = MUSIC_SOURCE_PLEX };
   count = 0;
   music_db_query(&q, results, 10, &count);
   TEST_ASSERT_EQUAL_INT(1, count);
   TEST_ASSERT_EQUAL_INT(MUSIC_SOURCE_PLEX, results[0].source);
   q.text = "source:local Both Song";
   count = 0;
   music_db_query(&q, results, 10, &count);
   TEST_ASSERT_EQUAL_INT(1, count);
   TEST_ASSERT_EQUAL_INT(MUSIC_SOURCE_PLEX, results[0].source);

   /* Not a source word: an unknown name, or "source:" inside another word */
   search_text("source:spotify Both Song", results, 10, &count);
   TEST_ASSERT_EQUAL_INT(0, count);
   search_text("xsource:plex Both Song", results, 10, &count);
   TEST_ASSERT_EQUAL_INT(0, count);

   /* A second copy from the same source (a library indexed twice) still collapses */
   insert_track("plex:/library/parts/3/both.mp3", "Both Song", "Src Artist", "Src Album", "Rock", 1,
                200);
   search_text("source:plex Both Song", results, 10, &count);
   TEST_ASSERT_EQUAL_INT(1, count);

   /* Without one, the local copy still wins */
   search_text("Both Song", results, 10, &count);
   TEST_ASSERT_EQUAL_INT(1, count);
   TEST_ASSERT_EQUAL_INT(MUSIC_SOURCE_LOCAL, results[0].source);
}

static void test_query_take_source(void) {
   printf("\n--- test_query_take_source ---\n");
   char out[64];
   music_source_t src = MUSIC_SOURCE_LOCAL;

   TEST_ASSERT_TRUE(
       music_query_take_source("Beatles - Something source:plex", out, sizeof(out), &src));
   TEST_ASSERT_EQUAL_STRING("Beatles - Something ", out);
   TEST_ASSERT_EQUAL_INT(MUSIC_SOURCE_PLEX, src);

   TEST_ASSERT_TRUE(music_query_take_source("source:local abbey", out, sizeof(out), &src));
   TEST_ASSERT_EQUAL_STRING(" abbey", out);
   TEST_ASSERT_EQUAL_INT(MUSIC_SOURCE_LOCAL, src);

   /* Punctuation before the word is a boundary; a letter or '_' isn't */
   TEST_ASSERT_TRUE(music_query_take_source("Beatles,source:plex", out, sizeof(out), &src));
   TEST_ASSERT_EQUAL_STRING("Beatles,", out);
   TEST_ASSERT_FALSE(music_query_take_source("my_source:plex", out, sizeof(out), &src));

   TEST_ASSERT_FALSE(music_query_take_source("abbey road", out, sizeof(out), &src));
   TEST_ASSERT_FALSE(music_query_take_source("source:plexx abbey", out, sizeof(out), &src));
   TEST_ASSERT_FALSE(music_query_take_source("source: plex", out, sizeof(out), &src));
   TEST_ASSERT_FALSE(music_query_take_source(NULL, out, sizeof(out), &src));

   /* The rest doesn't fit: nothing taken */
   char tiny[4];
   TEST_ASSERT_FALSE(music_query_take_source("source:plex abbey", tiny, sizeof(tiny), &src));

   /* In place */
   char buf[32] = "abbey source:plex road";
   TEST_ASSERT_TRUE(music_query_take_source(buf, buf, sizeof(buf), &src));
   TEST_ASSERT_EQUAL_STRING("abbey  road", buf);
}

static void test_search_dedup_case_insensitive(void) {
   printf("\n--- test_search_dedup_case_insensitive ---\n");
   clear_tracks();

   /* Dedup must be case-insensitive: metadata sources often differ in casing */

   /* Artist case difference */
   insert_track("/music/a1.flac", "Song", "Pink Floyd", "Album", "Rock", 0, 200);
   insert_track("plex:/lib/a1.mp3", "Song", "PINK FLOYD", "Album", "Rock", 1, 200);

   music_search_result_t results[10];
   int count = 0;
   search_text("Song", results, 10, &count);
   TEST_ASSERT_TRUE_MESSAGE(count == 1, "Case-diff artist deduplicates to 1");
   if (count >= 1) {
      TEST_ASSERT_TRUE_MESSAGE(results[0].source == MUSIC_SOURCE_LOCAL,
                               "Local wins artist case dedup");
   }

   /* Title case difference */
   clear_tracks();
   insert_track("/music/b1.flac", "Comfortably Numb", "Artist", "Album", "Rock", 0, 300);
   insert_track("plex:/lib/b1.mp3", "comfortably numb", "Artist", "Album", "Rock", 1, 300);

   search_text("Artist", results, 10, &count);
   TEST_ASSERT_TRUE_MESSAGE(count == 1, "Case-diff title deduplicates to 1");

   /* Album case difference */
   clear_tracks();
   insert_track("/music/c1.flac", "Track", "Art", "The Wall", "Rock", 0, 250);
   insert_track("plex:/lib/c1.mp3", "Track", "Art", "THE WALL", "Rock", 1, 250);

   search_text("Track", results, 10, &count);
   TEST_ASSERT_TRUE_MESSAGE(count == 1, "Case-diff album deduplicates to 1");

   /* All three differ in case simultaneously */
   clear_tracks();
   insert_track("/music/d1.flac", "Time", "Pink Floyd", "Dark Side", "Rock", 0, 400);
   insert_track("plex:/lib/d1.mp3", "TIME", "pink floyd", "DARK SIDE", "Rock", 1, 400);

   search_text("Pink Floyd", results, 10, &count);
   TEST_ASSERT_TRUE_MESSAGE(count == 1, "Triple case-diff deduplicates to 1");
   if (count >= 1) {
      TEST_ASSERT_TRUE_MESSAGE(results[0].source == MUSIC_SOURCE_LOCAL,
                               "Local wins triple case dedup");
   }

   /* Stats also reflect case-insensitive dedup */
   music_db_stats_t stats;
   music_db_get_stats(&stats);
   TEST_ASSERT_TRUE_MESSAGE(stats.track_count == 1,
                            "Stats track count reflects case-insensitive dedup");
}

static void test_search_dedup_different_titles(void) {
   printf("\n--- test_search_dedup_different_titles ---\n");
   clear_tracks();

   /* Same artist, different titles — both should survive dedup */
   insert_track("/music/a.flac", "Title Alpha", "Shared Artist", "Album", "Rock", 0, 200);
   insert_track("plex:/lib/b.mp3", "Title Beta", "Shared Artist", "Album", "Rock", 1, 210);

   music_search_result_t results[10];
   int count = 0;
   search_text("Shared Artist", results, 10, &count);

   TEST_ASSERT_TRUE_MESSAGE(count == 2, "Different titles both returned (no false dedup)");
}

static void test_search_like_escaping(void) {
   printf("\n--- test_search_like_escaping ---\n");
   clear_tracks();

   /* "100%" should not act as wildcard — the % must be escaped */
   insert_track("/music/percent.flac", "100% Pure", "Test", "Album", "Rock", 0, 200);
   insert_track("/music/other.flac", "100 reasons", "Test", "Album", "Rock", 0, 180);

   music_search_result_t results[10];
   int count = 0;
   search_text("100% Pure", results, 10, &count);

   /* Should match "100% Pure" but NOT "100 reasons" (% is escaped, not wildcard) */
   TEST_ASSERT_TRUE_MESSAGE(count == 1, "Escaped %% prevents wildcard match");
   if (count >= 1) {
      TEST_ASSERT_TRUE_MESSAGE(strcmp(results[0].title, "100% Pure") == 0,
                               "Only exact percent match");
   }

   /* "_" should not match single char wildcard */
   clear_tracks();
   insert_track("/music/under.flac", "test_x", "Test", "Album", "Rock", 0, 200);
   insert_track("/music/nope.flac", "testYx", "Test", "Album", "Rock", 0, 180);

   search_text("test_x", results, 10, &count);
   TEST_ASSERT_TRUE_MESSAGE(count == 1, "Escaped _ prevents single-char wildcard");
   if (count >= 1) {
      TEST_ASSERT_TRUE_MESSAGE(strcmp(results[0].title, "test_x") == 0,
                               "Only literal underscore matches");
   }
}

/* =============================================================================
 * Group 4: Browse with dedup
 * ============================================================================= */

static void test_list_artists_dedup(void) {
   printf("\n--- test_list_artists_dedup ---\n");
   clear_tracks();

   /* Same artist on both sources */
   insert_track("/music/a.flac", "Song A", "Shared Artist", "Album 1", "Rock", 0, 200);
   insert_track("plex:/lib/b.mp3", "Song B", "Shared Artist", "Album 2", "Rock", 1, 210);

   char artists[10][AUDIO_METADATA_STRING_MAX];
   int count = 0;
   music_db_list_artists(artists, 10, 0, &count);

   TEST_ASSERT_TRUE_MESSAGE(count == 1, "Artist appears once despite two sources");
   if (count >= 1) {
      TEST_ASSERT_TRUE_MESSAGE(strcmp(artists[0], "Shared Artist") == 0, "Artist name correct");
   }
}

static void test_list_albums_dedup(void) {
   printf("\n--- test_list_albums_dedup ---\n");
   clear_tracks();

   /* Same album+artist+title on both sources */
   insert_track("/music/a.flac", "Track 1", "Artist", "Shared Album", "Rock", 0, 200);
   insert_track("plex:/lib/b.mp3", "Track 1", "Artist", "Shared Album", "Rock", 1, 200);

   char albums[10][AUDIO_METADATA_STRING_MAX];
   int count = 0;
   music_db_list_albums(albums, 10, 0, &count);

   TEST_ASSERT_TRUE_MESSAGE(count == 1, "Album appears once despite two sources");
   if (count >= 1) {
      TEST_ASSERT_TRUE_MESSAGE(strcmp(albums[0], "Shared Album") == 0, "Album name correct");
   }
}

static void test_get_by_artist_dedup(void) {
   printf("\n--- test_get_by_artist_dedup ---\n");
   clear_tracks();

   /* Duplicate track (same artist+album+title) on both sources */
   insert_track("/music/song.flac", "The Song", "The Artist", "The Album", "Rock", 0, 300);
   insert_track("plex:/lib/song.mp3", "The Song", "The Artist", "The Album", "Rock", 1, 300);
   /* Plus a unique plex track */
   insert_track("plex:/lib/other.mp3", "Other Song", "The Artist", "The Album", "Rock", 1, 250);

   music_search_result_t results[10];
   int count = 0;
   music_db_get_by_artist("The Artist", results, 10, &count);

   TEST_ASSERT_TRUE_MESSAGE(count == 2, "Dedup: 2 unique tracks (not 3 rows)");

   /* Verify the duplicate resolved to local */
   int found_local = 0;
   for (int i = 0; i < count; i++) {
      if (strcmp(results[i].title, "The Song") == 0 && results[i].source == MUSIC_SOURCE_LOCAL)
         found_local = 1;
   }
   TEST_ASSERT_TRUE_MESSAGE(found_local == 1, "Duplicate resolved to local source");
}

static void test_stats_dedup(void) {
   printf("\n--- test_stats_dedup ---\n");
   clear_tracks();

   /* 2 unique tracks, one duplicated across sources = 3 rows, 2 deduped */
   insert_track("/music/a.flac", "Song A", "Artist X", "Album 1", "Rock", 0, 200);
   insert_track("plex:/lib/a.mp3", "Song A", "Artist X", "Album 1", "Rock", 1, 200);
   insert_track("/music/b.flac", "Song B", "Artist Y", "Album 2", "Jazz", 0, 180);

   music_db_stats_t stats;
   int rc = music_db_get_stats(&stats);

   TEST_ASSERT_TRUE_MESSAGE(rc == 0, "get_stats succeeds");
   TEST_ASSERT_TRUE_MESSAGE(stats.track_count == 2, "Deduped track count is 2 (not 3)");
   TEST_ASSERT_TRUE_MESSAGE(stats.artist_count == 2, "Artist count is 2");
   TEST_ASSERT_TRUE_MESSAGE(stats.album_count == 2, "Album count is 2");
}

/* =============================================================================
 * Group 5: Path lookup
 * ============================================================================= */

static void test_get_by_path_local(void) {
   printf("\n--- test_get_by_path_local ---\n");
   clear_tracks();

   insert_track("/music/found.flac", "Found It", "Artist", "Album", "Rock", 0, 200);

   music_search_result_t result;
   bool found = false;
   int rc = music_db_get_by_path("/music/found.flac", &result, &found);

   TEST_ASSERT_TRUE_MESSAGE(rc == 0 && found, "get_by_path finds local track");
   TEST_ASSERT_TRUE_MESSAGE(strcmp(result.title, "Found It") == 0, "Title matches");
   TEST_ASSERT_TRUE_MESSAGE(strcmp(result.path, "/music/found.flac") == 0, "Path matches");
}

static void test_get_by_path_plex(void) {
   printf("\n--- test_get_by_path_plex ---\n");
   clear_tracks();

   insert_track("plex:/library/parts/42/file.mp3", "Plex Track", "Plex Art", "Plex Alb", "Pop", 1,
                300);

   music_search_result_t result;
   bool found = false;
   int rc = music_db_get_by_path("plex:/library/parts/42/file.mp3", &result, &found);

   TEST_ASSERT_TRUE_MESSAGE(rc == 0 && found, "get_by_path finds plex track");
   TEST_ASSERT_TRUE_MESSAGE(strcmp(result.title, "Plex Track") == 0, "Plex title matches");
}

static void test_get_by_path_missing(void) {
   printf("\n--- test_get_by_path_missing ---\n");
   clear_tracks();

   music_search_result_t result;
   bool found = false;
   int rc = music_db_get_by_path("/nonexistent/path.flac", &result, &found);

   TEST_ASSERT_TRUE_MESSAGE(rc == 0 && !found, "get_by_path returns not-found for missing track");
}

/* =============================================================================
 * Group 6: Source-scoped stale deletion
 * ============================================================================= */

static void test_stale_deletion_scoped(void) {
   printf("\n--- test_stale_deletion_scoped ---\n");
   clear_tracks();

   /* Insert local and plex tracks */
   insert_track("/music/keep.flac", "Keep", "Artist", "Album", "Rock", 0, 200);
   insert_track("/music/stale.flac", "Stale", "Artist", "Album", "Rock", 0, 180);
   insert_track("plex:/lib/survive.mp3", "Survive", "Plex Art", "Plex Alb", "Pop", 1, 220);

   /* Simulate stale deletion scoped to local source:
    * Only /music/keep.flac is "seen" — stale.flac should be deleted,
    * but plex track should survive. */
   const char *stale_sql = "CREATE TEMP TABLE IF NOT EXISTS seen_paths (path TEXT PRIMARY KEY)";
   sqlite3_exec(g_test_db, stale_sql, NULL, NULL, NULL);
   sqlite3_exec(g_test_db, "DELETE FROM seen_paths", NULL, NULL, NULL);
   sqlite3_exec(g_test_db, "INSERT INTO seen_paths (path) VALUES ('/music/keep.flac')", NULL, NULL,
                NULL);

   char delete_sql[512];
   snprintf(delete_sql, sizeof(delete_sql),
            "DELETE FROM music_metadata WHERE source = %d "
            "AND path NOT IN (SELECT path FROM seen_paths)",
            MUSIC_SOURCE_LOCAL);
   sqlite3_exec(g_test_db, delete_sql, NULL, NULL, NULL);
   sqlite3_exec(g_test_db, "DROP TABLE seen_paths", NULL, NULL, NULL);

   /* Verify: keep.flac and plex track survive, stale.flac deleted */
   music_search_result_t result;
   bool found = false;

   music_db_get_by_path("/music/keep.flac", &result, &found);
   TEST_ASSERT_TRUE_MESSAGE(found, "Kept local track survives");

   music_db_get_by_path("/music/stale.flac", &result, &found);
   TEST_ASSERT_TRUE_MESSAGE(!found, "Stale local track deleted");

   music_db_get_by_path("plex:/lib/survive.mp3", &result, &found);
   TEST_ASSERT_TRUE_MESSAGE(found, "Plex track survives local stale deletion");
}

/* =============================================================================
 * Main
 * ============================================================================= */

void setUp(void) {
   setup_db();
}

void tearDown(void) {
   teardown_db();
}

/* ============================================================================
 * music_rank_pick_best — pure relevance ranking (no DB)
 * ============================================================================ */

static music_search_result_t mk_result(const char *artist, const char *title) {
   music_search_result_t r;
   memset(&r, 0, sizeof(r));
   snprintf(r.artist, sizeof(r.artist), "%s", artist);
   snprintf(r.title, sizeof(r.title), "%s", title);
   return r;
}

/* The conv-813 regression: bare "Africa" must pick Toto, not Bo Burnham, even
 * though the DB returns Bo Burnham first (alphabetical). */
static void test_pick_best_bare_title_prefers_close_match(void) {
   music_search_result_t r[3] = {
      mk_result("Bo Burnham", "A Prayer / How Do We Fix Africa?"),
      mk_result("Bo Burnham", "A Prayer/How Do We Fix Africa? [Explicit]"),
      mk_result("Toto", "Africa (Single Version)"),
   };
   int pick = music_rank_pick_best(r, 3, "Africa", NULL);
   TEST_ASSERT_EQUAL_INT_MESSAGE(2, pick,
                                 "bare 'Africa' picks Toto (title prefix beats substring)");
}

/* Artist qualifier dominates even when another title is a closer string match. */
static void test_pick_best_artist_dominates(void) {
   music_search_result_t r[2] = {
      mk_result("Bo Burnham", "Africa"),            /* exact title, wrong artist */
      mk_result("Toto", "Africa (Single Version)"), /* prefix title, right artist */
   };
   int pick = music_rank_pick_best(r, 2, "Africa", "Toto");
   TEST_ASSERT_EQUAL_INT_MESSAGE(1, pick, "artist match outweighs a closer title");
}

/* Exact title beats a prefix/substring when no artist is given. */
static void test_pick_best_exact_title(void) {
   music_search_result_t r[2] = {
      mk_result("Spandau Ballet", "Gold (Remastered)"),
      mk_result("Spandau Ballet", "Gold"),
   };
   int pick = music_rank_pick_best(r, 2, "Gold", NULL);
   TEST_ASSERT_EQUAL_INT_MESSAGE(1, pick, "exact title outranks prefix");
}

/* No title match anywhere → falls back to index 0 (does not crash). */
static void test_pick_best_no_match_falls_back(void) {
   music_search_result_t r[2] = {
      mk_result("Artist A", "Totally Unrelated"),
      mk_result("Artist B", "Also Unrelated"),
   };
   int pick = music_rank_pick_best(r, 2, "Nonexistent", NULL);
   TEST_ASSERT_EQUAL_INT_MESSAGE(0, pick, "no match falls back to first candidate");
}

/* Defensive: empty candidate set returns 0. */
static void test_pick_best_empty(void) {
   TEST_ASSERT_EQUAL_INT(0, music_rank_pick_best(NULL, 0, "x", NULL));
}

/* =============================================================================
 * Group: ranked, paged structured query (music_db_query_page)
 * ============================================================================= */

/** Insert a track with a release year (and explicit duration). */
static void insert_track_y(const char *path,
                           const char *title,
                           const char *artist,
                           const char *album,
                           int source,
                           int duration,
                           int year) {
   insert_track(path, title, artist, album, "", source, duration);
   sqlite3_stmt *stmt = NULL;
   sqlite3_prepare_v2(g_test_db, "UPDATE music_metadata SET year = ? WHERE path = ?", -1, &stmt,
                      NULL);
   sqlite3_bind_int(stmt, 1, year);
   sqlite3_bind_text(stmt, 2, path, -1, SQLITE_STATIC);
   sqlite3_step(stmt);
   sqlite3_finalize(stmt);
}

static music_query_page_t run_page(music_query_t q,
                                   int offset,
                                   music_search_result_t *res,
                                   int max) {
   music_query_page_t pg;
   TEST_ASSERT_EQUAL_INT(SUCCESS, music_db_query_page(&q, offset, res, max, &pg));
   return pg;
}

/* The live failure: the stored title has punctuation the query lacks. */
static void test_query_punctuation_mismatch(void) {
   clear_tracks();
   insert_track("/m/rts.flac", "Rockin' the Suburbs", "Ben Folds", "Rockin' the Suburbs", "", 0,
                300);
   insert_track("/m/dsb.flac", "Don\xE2\x80\x99t Stop Believin'", "Journey", "Escape", "", 0, 250);
   insert_track("/m/acdc.flac", "Back in Black", "AC/DC", "Back in Black", "", 0, 255);
   music_search_result_t res[10];

   music_query_page_t pg = run_page((music_query_t){ .text = "Rockin the Suburbs" }, 0, res, 10);
   TEST_ASSERT_EQUAL_INT(1, pg.total);
   TEST_ASSERT_EQUAL_STRING("/m/rts.flac", res[0].path);

   pg = run_page((music_query_t){ .text = "dont stop believin" }, 0, res, 10);
   TEST_ASSERT_EQUAL_INT(1, pg.total);

   pg = run_page((music_query_t){ .artist = "AC DC" }, 0, res, 10);
   TEST_ASSERT_EQUAL_INT(1, pg.total);
   TEST_ASSERT_FALSE(pg.approximate);
}

/* Pages tile the ranked list exactly: no repeats, no gaps, exact total. */
static void test_query_pagination(void) {
   clear_tracks();
   char path[64];
   char title[64];
   for (int i = 0; i < 30; i++) {
      snprintf(path, sizeof(path), "/m/pager_%02d.flac", i);
      snprintf(title, sizeof(title), "Song %02d", i);
      insert_track(path, title, "Pager", "Paging Album", "", 0, 100 + i);
   }
   music_search_result_t res[10];
   char seen[30][MUSIC_DB_PATH_MAX];
   int nseen = 0;
   for (int page = 0; page < 3; page++) {
      music_query_page_t pg = run_page((music_query_t){ .artist = "Pager" }, page * 10, res, 10);
      TEST_ASSERT_EQUAL_INT(30, pg.total);
      TEST_ASSERT_EQUAL_INT(10, pg.count);
      for (int i = 0; i < pg.count; i++) {
         for (int k = 0; k < nseen; k++) {
            TEST_ASSERT_TRUE_MESSAGE(strcmp(seen[k], res[i].path) != 0, "row repeated");
         }
         snprintf(seen[nseen++], sizeof(seen[0]), "%s", res[i].path);
      }
   }
   TEST_ASSERT_EQUAL_INT(30, nseen);

   /* Past the end: no rows, but the total is still reported. */
   music_query_page_t pg = run_page((music_query_t){ .artist = "Pager" }, 40, res, 10);
   TEST_ASSERT_EQUAL_INT(0, pg.count);
   TEST_ASSERT_EQUAL_INT(30, pg.total);
}

/* The total counts only rows that pass the fielded word-boundary filter. */
static void test_query_total_after_fielded_filter(void) {
   clear_tracks();
   insert_track("/m/p1.flac", "1999", "Prince", "1999", "", 0, 100);
   insert_track("/m/p2.flac", "Kiss", "Prince", "Parade", "", 0, 101);
   insert_track("/m/p3.flac", "Purple Rain", "Prince and the Revolution", "Purple Rain", "", 0,
                102);
   insert_track("/m/n1.flac", "Time", "Ben Folds Presents: The Princeton Nassoons", "UAC", "", 0,
                103);
   insert_track("/m/n2.flac", "Princess", "Someone", "Princess", "", 0, 104);
   music_search_result_t res[10];
   music_query_page_t pg = run_page((music_query_t){ .artist = "Prince" }, 0, res, 10);
   TEST_ASSERT_EQUAL_INT(3, pg.total);
   TEST_ASSERT_EQUAL_STRING("Prince", res[0].artist); /* exact before prefix */

   /* Free text keeps breadth: the mid-word hits count too, ranked below. */
   pg = run_page((music_query_t){ .text = "Prince" }, 0, res, 10);
   TEST_ASSERT_EQUAL_INT(5, pg.total);
   TEST_ASSERT_EQUAL_STRING("Prince", res[0].artist);
}

static void test_query_album_filter(void) {
   clear_tracks();
   insert_track("/m/w1.flac", "Brick", "Ben Folds Five", "Whatever And Ever Amen (Remastered)", "",
                0, 280);
   insert_track("/m/w2.flac", "Kate", "Ben Folds Five", "Whatever and Ever Amen", "", 0, 190);
   insert_track("/m/r1.flac", "Brick", "Ben Folds", "Ben Folds Live", "", 0, 290);
   music_search_result_t res[10];
   music_query_page_t pg = run_page((music_query_t){ .album = "Whatever and Ever Amen" }, 0, res,
                                    10);
   TEST_ASSERT_EQUAL_INT(2, pg.total);
   pg = run_page((music_query_t){ .album = "Whatever and Ever Amen", .title = "Brick" }, 0, res,
                 10);
   TEST_ASSERT_EQUAL_INT(1, pg.total);
   TEST_ASSERT_EQUAL_STRING("/m/w1.flac", res[0].path);
}

/* Ranking covers every match, not an alphabetical window: the one exact hit that
 * sorts last alphabetically still ranks first. */
static void test_query_ranks_whole_match_set(void) {
   clear_tracks();
   char path[64];
   char title[64];
   for (int i = 0; i < 400; i++) {
      snprintf(path, sizeof(path), "/m/aa_%03d.flac", i);
      snprintf(title, sizeof(title), "Love %03d", i);
      insert_track(path, title, "Aardvark", "Alpha", "", 0, i + 1);
   }
   insert_track("/m/zed.flac", "Love", "Zed", "Zulu", "", 0, 999);
   music_search_result_t res[5];
   music_query_page_t pg = run_page((music_query_t){ .text = "Love" }, 0, res, 5);
   TEST_ASSERT_EQUAL_INT(401, pg.total);
   TEST_ASSERT_EQUAL_STRING("Zed", res[0].artist);
}

/* A library indexed twice within one source collapses; distinct same-title
 * tracks (different durations) survive. */
static void test_query_same_source_dedup(void) {
   clear_tracks();
   insert_track("plex:/library/parts/1/a.mp3", "Army", "Ben Folds", "Live", "", 1, 200);
   insert_track("plex:/library/parts/2/a.mp3", "Army", "Ben Folds", "Live", "", 1, 201);
   insert_track("/m/i1.flac", "Interlude", "Band", "Double", "", 0, 60);
   insert_track("/m/i2.flac", "Interlude", "Band", "Double", "", 0, 95);
   music_search_result_t res[10];
   music_query_page_t pg = run_page((music_query_t){ .text = "Army" }, 0, res, 10);
   TEST_ASSERT_EQUAL_INT(1, pg.total);
   TEST_ASSERT_EQUAL_STRING("plex:/library/parts/1/a.mp3", res[0].path); /* earliest copy */
   pg = run_page((music_query_t){ .text = "Interlude" }, 0, res, 10);
   TEST_ASSERT_EQUAL_INT(2, pg.total);
}

static void test_query_cross_field_and_fallback(void) {
   clear_tracks();
   insert_track("/m/c1.flac", "Zak and Sara", "Ben Folds", "Rockin' the Suburbs", "", 0, 200);
   insert_track("/m/c2.flac", "Brick", "Ben Folds Five", "Whatever and Ever Amen", "", 0, 201);
   music_search_result_t res[10];

   /* "Artist Title" free text works across fields, exactly. */
   music_query_page_t pg = run_page((music_query_t){ .text = "Ben Folds Zak" }, 0, res, 10);
   TEST_ASSERT_EQUAL_INT(1, pg.total);
   TEST_ASSERT_FALSE(pg.approximate);

   /* A typo'd long query: no strict match, so the one-word-off rows come back
    * flagged approximate rather than "nothing found". */
   pg = run_page((music_query_t){ .text = "Ben Folds Zak Sarah", .allow_partial = true }, 0, res,
                 10);
   TEST_ASSERT_TRUE(pg.approximate);
   TEST_ASSERT_TRUE(pg.total >= 1);
   TEST_ASSERT_EQUAL_STRING("/m/c1.flac", res[0].path);

   /* Without opting in (play/enqueue/resolve paths), a near-miss is no match. */
   pg = run_page((music_query_t){ .text = "Ben Folds Zak Sarah" }, 0, res, 10);
   TEST_ASSERT_EQUAL_INT(0, pg.total);
   TEST_ASSERT_FALSE(pg.approximate);

   /* When strict matches exist, partials don't pad the result. */
   pg = run_page((music_query_t){ .text = "Ben Folds Brick", .allow_partial = true }, 0, res, 10);
   TEST_ASSERT_EQUAL_INT(1, pg.total);
   TEST_ASSERT_FALSE(pg.approximate);
}

static void test_query_filters_only_and_empty(void) {
   clear_tracks();
   insert_track_y("/m/y1.flac", "A", "X", "Old", 0, 100, 1985);
   insert_track_y("/m/y2.flac", "B", "X", "New", 0, 100, 2005);
   music_search_result_t res[10];
   music_query_page_t pg = run_page((music_query_t){ .year_min = 1980, .year_max = 1989 }, 0, res,
                                    10);
   TEST_ASSERT_EQUAL_INT(1, pg.total);
   TEST_ASSERT_EQUAL_STRING("/m/y1.flac", res[0].path);
   pg = run_page((music_query_t){ 0 }, 0, res, 10);
   TEST_ASSERT_EQUAL_INT(0, pg.total);
   TEST_ASSERT_EQUAL_INT(0, pg.count);
   /* The legacy wrapper still returns the first page. */
   int count = -1;
   music_query_t q = { .text = "Old" };
   TEST_ASSERT_EQUAL_INT(SUCCESS, music_db_query(&q, res, 10, &count));
   TEST_ASSERT_EQUAL_INT(1, count);
}

/* =============================================================================
 * Group: album inventory for an artist
 * ============================================================================= */

static void test_albums_by_artist(void) {
   clear_tracks();
   /* Two editions of one album across sources; one extra bonus track. */
   insert_track_y("/m/rts1.flac", "Zak and Sara", "Ben Folds", "Rockin' the Suburbs", 0, 200, 2001);
   insert_track_y("/m/rts2.flac", "Fired", "Ben Folds", "Rockin' the Suburbs", 0, 210, 2001);
   insert_track_y("plex:/p/1.mp3", "Zak And Sara", "Ben Folds",
                  "Rockin' the Suburbs (Expanded Edition)", 1, 200, 2001);
   insert_track_y("plex:/p/2.mp3", "Bonus Demo", "Ben Folds",
                  "Rockin' the Suburbs (Expanded Edition)", 1, 180, 2001);
   /* Plex indexed twice — must not double the track count. */
   insert_track_y("plex:/p/3.mp3", "Bonus Demo", "Ben Folds",
                  "Rockin' the Suburbs (Expanded Edition)", 1, 180, 2001);
   /* Related act matches as whole words. */
   insert_track_y("/m/w.flac", "Brick", "Ben Folds Five", "Whatever and Ever Amen", 0, 280, 1997);
   /* Compilation credited to many "Ben Folds Presents: X" artists → listed once. */
   insert_track_y("/m/u1.flac", "Time", "Ben Folds Presents: The Princeton Nassoons",
                  "Ben Folds Presents: University A Cappella!", 0, 200, 2009);
   insert_track_y("/m/u2.flac", "Magic", "Ben Folds Presents: The Spartan Dischords",
                  "Ben Folds Presents: University A Cappella!", 0, 201, 2009);
   /* Unrelated artist excluded. */
   insert_track_y("/m/x.flac", "Folds", "Benny Goodman", "Sing Sing Sing", 0, 300, 1938);

   music_album_info_t al[10];
   int count = 0;
   int total = 0;
   TEST_ASSERT_EQUAL_INT(SUCCESS,
                         music_db_list_albums_by_artist("Ben Folds", al, 10, 0, &count, &total));
   TEST_ASSERT_EQUAL_INT(3, total);
   TEST_ASSERT_EQUAL_INT(3, count);

   /* Oldest first. */
   TEST_ASSERT_EQUAL_STRING("Whatever and Ever Amen", al[0].name);
   TEST_ASSERT_EQUAL_INT(1997, al[0].year);

   TEST_ASSERT_EQUAL_STRING("Rockin' the Suburbs", al[1].name); /* shortest edition name */
   TEST_ASSERT_EQUAL_INT(3, al[1].track_count);                 /* Zak and Sara, Fired, Bonus */
   TEST_ASSERT_EQUAL_INT(2, al[1].editions);
   TEST_ASSERT_EQUAL_INT(1, al[1].artist_count);

   TEST_ASSERT_EQUAL_STRING("Ben Folds Presents: University A Cappella!", al[2].name);
   TEST_ASSERT_EQUAL_INT(2, al[2].artist_count);
   TEST_ASSERT_EQUAL_INT(2, al[2].track_count);

   /* Paging: one per page, past-end still reports the total. */
   TEST_ASSERT_EQUAL_INT(SUCCESS,
                         music_db_list_albums_by_artist("Ben Folds", al, 1, 1, &count, &total));
   TEST_ASSERT_EQUAL_INT(1, count);
   TEST_ASSERT_EQUAL_INT(3, total);
   TEST_ASSERT_EQUAL_STRING("Rockin' the Suburbs", al[0].name);
   TEST_ASSERT_EQUAL_INT(SUCCESS,
                         music_db_list_albums_by_artist("Ben Folds", al, 1, 9, &count, &total));
   TEST_ASSERT_EQUAL_INT(0, count);
   TEST_ASSERT_EQUAL_INT(3, total);

   TEST_ASSERT_EQUAL_INT(SUCCESS,
                         music_db_list_albums_by_artist("Nobody Here", al, 10, 0, &count, &total));
   TEST_ASSERT_EQUAL_INT(0, total);
   TEST_ASSERT_EQUAL_INT(FAILURE, music_db_list_albums_by_artist("", al, 10, 0, &count, &total));
}

/* Review regressions: a same-source copy is never hidden by one a genre/year
 * filter would reject; unknown durations never collapse; fielded filters
 * require every word (filler included). */
static void test_query_review_regressions(void) {
   clear_tracks();
   /* Two same-source copies: only the second is tagged. */
   insert_track("/m/untagged.mp3", "Song", "B", "BA", "", 0, 200);
   insert_track_y("/m/tagged.flac", "Song", "B", "BA", 0, 200, 1999);
   sqlite3_exec(g_test_db, "UPDATE music_metadata SET genre = 'Rock' WHERE path = '/m/tagged.flac'",
                NULL, NULL, NULL);
   music_search_result_t res[10];
   music_query_page_t pg = run_page((music_query_t){ .genre = "rock" }, 0, res, 10);
   TEST_ASSERT_EQUAL_INT(1, pg.total);
   TEST_ASSERT_EQUAL_STRING("/m/tagged.flac", res[0].path);
   pg = run_page((music_query_t){ .year_min = 1990 }, 0, res, 10);
   TEST_ASSERT_EQUAL_INT(1, pg.total);

   /* Cross-source: an untagged local copy must not hide the tagged Plex copy. */
   clear_tracks();
   insert_track("/m/local.flac", "Song", "B", "BA", "", 0, 200);
   insert_track_y("plex:/p/9.flac", "Song", "B", "BA", 1, 200, 1997);
   sqlite3_exec(g_test_db, "UPDATE music_metadata SET genre = 'Rock' WHERE path = 'plex:/p/9.flac'",
                NULL, NULL, NULL);
   pg = run_page((music_query_t){ .genre = "rock" }, 0, res, 10);
   TEST_ASSERT_EQUAL_INT(1, pg.total);
   TEST_ASSERT_EQUAL_STRING("plex:/p/9.flac", res[0].path);
   pg = run_page((music_query_t){ .year_min = 1990 }, 0, res, 10);
   TEST_ASSERT_EQUAL_INT(1, pg.total);
   /* Unfiltered, the local copy still wins as before. */
   pg = run_page((music_query_t){ .text = "Song" }, 0, res, 10);
   TEST_ASSERT_EQUAL_INT(1, pg.total);
   TEST_ASSERT_EQUAL_STRING("/m/local.flac", res[0].path);

   /* Unknown (0) durations: two same-titled tracks both survive. */
   clear_tracks();
   insert_track("/m/i1.flac", "Interlude", "Band", "Double", "", 0, 0);
   insert_track("/m/i2.flac", "Interlude", "Band", "Double", "", 0, 0);
   pg = run_page((music_query_t){ .text = "Interlude" }, 0, res, 10);
   TEST_ASSERT_EQUAL_INT(2, pg.total);

   /* Fielded filters: filler words are required. */
   clear_tracks();
   insert_track("/m/dmb.flac", "Crash", "Dave Matthews Band", "Crash", "", 0, 100);
   insert_track("/m/band.flac", "The Weight", "The Band", "Music from Big Pink", "", 0, 101);
   insert_track("/m/part2.flac", "Part 2", "X", "Y", "", 0, 102);
   pg = run_page((music_query_t){ .artist = "The Band" }, 0, res, 10);
   TEST_ASSERT_EQUAL_INT(1, pg.total);
   TEST_ASSERT_EQUAL_STRING("The Band", res[0].artist);
   pg = run_page((music_query_t){ .title = "Song 2" }, 0, res, 10);
   TEST_ASSERT_EQUAL_INT(0, pg.total);

   /* A wildcard-only genre is not a constraint (no whole-library dump). */
   pg = run_page((music_query_t){ .genre = " * " }, 0, res, 10);
   TEST_ASSERT_EQUAL_INT(0, pg.total);
}

static void test_pick_best_artist_punctuation(void) {
   music_search_result_t r[2] = {
      mk_result("Someone Else", "Back in Black"),
      mk_result("AC/DC", "Back in Black (Live)"),
   };
   TEST_ASSERT_EQUAL_INT(1, music_rank_pick_best(r, 2, "Back in Black", "AC DC"));
}

/* Album art reaches every reader: search rows, album items (the copy that
 * plays, else another copy's), and the by-path lookup the queue uses */
static void set_art(const char *path, const char *art) {
   sqlite3_stmt *st = NULL;
   sqlite3_prepare_v2(g_test_db, "UPDATE music_metadata SET art = ? WHERE path = ?", -1, &st, NULL);
   sqlite3_bind_text(st, 1, art, -1, SQLITE_STATIC);
   sqlite3_bind_text(st, 2, path, -1, SQLITE_STATIC);
   TEST_ASSERT_EQUAL_INT(SQLITE_DONE, sqlite3_step(st));
   sqlite3_finalize(st);
   music_db_library_changed();
}

static void test_art_reaches_readers(void) {
   clear_tracks();
   static const char a1[] = "0123456789abcdef0123456789abcdef.jpg";
   static const char a2[] = "fedcba9876543210fedcba9876543210.png";
   /* The local copy plays (more tracks) but has no art; the Plex copy has */
   add_album_track("/m/Band/Rock/01.flac", "Alpha", "Band", "Rock", "/m/Band/Rock", "Band", 1, 0,
                   MUSIC_SOURCE_LOCAL);
   add_album_track("/m/Band/Rock/02.flac", "Beta", "Band", "Rock", "/m/Band/Rock", "Band", 2, 0,
                   MUSIC_SOURCE_LOCAL);
   add_album_track("plex:/library/parts/1/a.flac", "Alpha", "Band", "Rock", "plex:7", "Band", 1, 0,
                   MUSIC_SOURCE_PLEX);
   set_art("plex:/library/parts/1/a.flac", a2);
   /* Another album: its first track has no art, its second does */
   add_album_track("/m/Band/Pop/01.flac", "Gamma", "Band", "Pop", "/m/Band/Pop", "Band", 1, 0,
                   MUSIC_SOURCE_LOCAL);
   add_album_track("/m/Band/Pop/02.flac", "Delta", "Band", "Pop", "/m/Band/Pop", "Band", 2, 0,
                   MUSIC_SOURCE_LOCAL);
   set_art("/m/Band/Pop/02.flac", a1);

   music_album_choice_t albums[4];
   int count = 0;
   TEST_ASSERT_EQUAL_INT(SUCCESS, music_db_album_find(NULL, NULL, albums, 4, 0, &count, NULL));
   TEST_ASSERT_EQUAL_INT(2, count);
   for (int i = 0; i < count; i++) {
      bool rock = strcmp(albums[i].name, "Rock") == 0;
      TEST_ASSERT_EQUAL_INT(MUSIC_SOURCE_LOCAL, albums[i].source); /* the copy that plays */
      TEST_ASSERT_EQUAL_STRING(rock ? a2 : a1, albums[i].art);
   }

   music_search_result_t r[4];
   search_text("Delta", r, 4, &count);
   TEST_ASSERT_EQUAL_INT(1, count);
   TEST_ASSERT_EQUAL_STRING(a1, r[0].art);
   search_text("Gamma", r, 4, &count);
   TEST_ASSERT_EQUAL_INT(1, count);
   TEST_ASSERT_EQUAL_STRING("", r[0].art);

   const char *paths[] = { "/m/Band/Pop/02.flac", "/m/gone.flac", NULL,
                           "plex:/library/parts/1/a.flac" };
   char arts[4][MUSIC_ART_NAME_MAX];
   TEST_ASSERT_EQUAL_INT(SUCCESS, music_db_get_arts(paths, 4, arts));
   TEST_ASSERT_EQUAL_STRING(a1, arts[0]);
   TEST_ASSERT_EQUAL_STRING("", arts[1]);
   TEST_ASSERT_EQUAL_STRING("", arts[2]);
   TEST_ASSERT_EQUAL_STRING(a2, arts[3]);
   clear_tracks();
}

/* ============================================================================
 * Album art in the scan
 * ============================================================================ */

static char s_lib[64]; /* the scan test's scratch folder */

/* Write bytes to <lib>/<rel>, making its folders */
static void lib_put(const char *rel, const void *data, size_t size) {
   char path[PATH_MAX];
   snprintf(path, sizeof(path), "%s/%s", s_lib, rel);
   for (char *p = path + strlen(s_lib) + 1; (p = strchr(p, '/')) != NULL; p++) {
      *p = '\0';
      mkdir(path, 0700);
      *p = '/';
   }
   FILE *f = fopen(path, "wb");
   TEST_ASSERT_NOT_NULL(f);
   fwrite(data, 1, size, f);
   fclose(f);
}

/* The art stored for a track, "" when none */
static void art_of(const char *rel, char *out, size_t cap) {
   char path[PATH_MAX];
   snprintf(path, sizeof(path), "%s/%s", s_lib, rel);
   out[0] = '\0';
   sqlite3_stmt *st = NULL;
   sqlite3_prepare_v2(g_test_db, "SELECT art FROM music_metadata WHERE path = ?", -1, &st, NULL);
   sqlite3_bind_text(st, 1, path, -1, SQLITE_STATIC);
   TEST_ASSERT_EQUAL_INT_MESSAGE(SQLITE_ROW, sqlite3_step(st), rel);
   const unsigned char *art = sqlite3_column_text(st, 0);
   snprintf(out, cap, "%s", art ? (const char *)art : "");
   sqlite3_finalize(st);
}

/* The art name an image gets: its 128-bit BLAKE2b hash and its format */
static void art_name_of(const uint8_t *image, size_t size, char out[MUSIC_ART_NAME_MAX]) {
   unsigned char hash[MUSIC_ART_HASH_HEX / 2];
   char hex[MUSIC_ART_HASH_HEX + 1];
   crypto_generichash(hash, sizeof(hash), image, size, NULL, 0);
   sodium_bin2hex(hex, sizeof(hex), hash, sizeof(hash));
   snprintf(out, MUSIC_ART_NAME_MAX, "%s.%s", hex, image_sniff(image, size));
}

/* A track's art is this image (NULL: none), and the scan stored it */
static void expect_art(const char *rel, const uint8_t *image, size_t size) {
   char want[MUSIC_ART_NAME_MAX] = "";
   if (image) {
      art_name_of(image, size, want);
      char path[PATH_MAX];
      snprintf(path, sizeof(path), "%s/cache/%.2s/%s", s_lib, want, want);
      TEST_ASSERT_EQUAL_INT_MESSAGE(0, access(path, F_OK), rel);
   }
   char got[MUSIC_ART_NAME_MAX];
   art_of(rel, got, sizeof(got));
   TEST_ASSERT_EQUAL_STRING_MESSAGE(want, got, rel);
}

static int cached_images(void) {
   char cache[96];
   snprintf(cache, sizeof(cache), "%s/cache", s_lib);
   return test_count_files(cache);
}

/* Each track's cover: its own picture first, then one embedded in another
 * track of its folder, then its folder's named cover, then (in a disc folder)
 * its album folder's; never the artist folder's or an unnamed picture.  A cover
 * added, replaced in place or embedded later reaches every track it should;
 * unused art is swept. */
static void test_scan_album_art(void) {
   static const uint8_t emb[] = { 0xFF, 0xD8, 0xFF, 'e', 'm', 'b' };
   static const uint8_t fold[] = { 0xFF, 0xD8, 0xFF, 'f', 'o', 'l', 'd' };
   static const uint8_t cov[] = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n', 'c' };
   static const uint8_t disc[] = { 0xFF, 0xD8, 0xFF, 'd', 'i', 's', 'c' };
   static const uint8_t late[] = { 0xFF, 0xD8, 0xFF, 'l', 'a', 't', 'e' };
   uint8_t track_emb[sizeof(STUB_PIC_PREFIX) - 1 + sizeof(emb)];
   memcpy(track_emb, STUB_PIC_PREFIX, sizeof(STUB_PIC_PREFIX) - 1);
   memcpy(track_emb + sizeof(STUB_PIC_PREFIX) - 1, emb, sizeof(emb));

   snprintf(s_lib, sizeof(s_lib), "/tmp/test_music_scan_XXXXXX");
   TEST_ASSERT_NOT_NULL(mkdtemp(s_lib));
   char cache[96];
   snprintf(cache, sizeof(cache), "%s/cache", s_lib);
   TEST_ASSERT_EQUAL_INT(SUCCESS, music_art_init(cache));

   lib_put("m/A/01.flac", track_emb, sizeof(track_emb)); /* embedded beats a folder.jpg */
   lib_put("m/A/folder.jpg", fold, sizeof(fold));
   lib_put("m/B/01.flac", "x", 1); /* cover.png beats folder.jpg */
   lib_put("m/B/folder.jpg", fold, sizeof(fold));
   lib_put("m/B/cover.png", cov, sizeof(cov));
   lib_put("m/C/CD1/01.flac", "x", 1); /* a disc folder takes its album folder's */
   lib_put("m/C/cover.jpg", disc, sizeof(disc));
   lib_put("m/S/Album/cover.jpg", disc, sizeof(disc)); /* also beside it: "Album - Disc 2" */
   lib_put("m/S/Album - Disc 2/01.flac", "x", 1);
   lib_put("m/Artist/folder.jpg", fold, sizeof(fold)); /* artist art isn't album art */
   lib_put("m/Artist/E/01.flac", "x", 1);
   lib_put("m/D/01.flac", "x", 1); /* an unnamed picture isn't a cover */
   lib_put("m/D/artist_-_album.jpg", fold, sizeof(fold));
   lib_put("m/G/01.flac", "x", 1); /* a track without one takes a sibling's picture */
   lib_put("m/G/02.flac", track_emb, sizeof(track_emb));
   lib_put("m/G/folder.jpg", fold, sizeof(fold));
   lib_put("m/H/01.flac", "x", 1); /* no art anywhere, until a track is tagged */
   lib_put("m/H/02.flac", "x", 1);

   char root[96];
   snprintf(root, sizeof(root), "%s/m", s_lib);
   music_db_scan_stats_t stats;
   TEST_ASSERT_EQUAL_INT(SUCCESS, music_db_scan(root, &stats));
   TEST_ASSERT_EQUAL_INT(10, stats.files_added);
   expect_art("m/A/01.flac", emb, sizeof(emb));
   expect_art("m/B/01.flac", cov, sizeof(cov));
   expect_art("m/C/CD1/01.flac", disc, sizeof(disc));
   expect_art("m/S/Album - Disc 2/01.flac", disc, sizeof(disc));
   expect_art("m/Artist/E/01.flac", NULL, 0);
   expect_art("m/D/01.flac", NULL, 0);
   expect_art("m/G/01.flac", emb, sizeof(emb));
   expect_art("m/G/02.flac", emb, sizeof(emb));
   expect_art("m/H/01.flac", NULL, 0);

   /* Nothing changed: nothing re-read; another file in a folder changes nothing */
   lib_put("m/A/Thumbs.db", "x", 1);
   TEST_ASSERT_EQUAL_INT(SUCCESS, music_db_scan(root, &stats));
   TEST_ASSERT_EQUAL_INT(0, stats.files_added + stats.files_updated);

   /* An unchanged track whose folder's cover changes keeps its row (its id,
    * which open album lists name, and its tags): only its art is set */
   sqlite3_int64 d_id = 0;
   {
      char path[PATH_MAX];
      snprintf(path, sizeof(path), "%s/m/D/01.flac", s_lib);
      sqlite3_stmt *st = NULL;
      sqlite3_prepare_v2(g_test_db, "SELECT id FROM music_metadata WHERE path = ?", -1, &st, NULL);
      sqlite3_bind_text(st, 1, path, -1, SQLITE_TRANSIENT);
      TEST_ASSERT_EQUAL_INT(SQLITE_ROW, sqlite3_step(st));
      d_id = sqlite3_column_int64(st, 0);
      sqlite3_finalize(st);
   }

   /* A cover added (D); covers replaced in place, in an album folder above (C)
    * and beside (S) a disc folder; a picture embedded in one track in place (H) */
   lib_put("m/D/cover.jpg", late, sizeof(late));
   lib_put("m/C/cover.jpg", late, sizeof(late));
   lib_put("m/S/Album/cover.jpg", late, sizeof(late));
   lib_put("m/H/02.flac", track_emb, sizeof(track_emb));
   TEST_ASSERT_EQUAL_INT(SUCCESS, music_db_scan(root, &stats));
   TEST_ASSERT_EQUAL_INT(5, stats.files_updated);
   expect_art("m/D/01.flac", late, sizeof(late));
   expect_art("m/C/CD1/01.flac", late, sizeof(late));
   {
      char path[PATH_MAX];
      snprintf(path, sizeof(path), "%s/m/D/01.flac", s_lib);
      sqlite3_stmt *st = NULL;
      sqlite3_prepare_v2(g_test_db, "SELECT id FROM music_metadata WHERE path = ?", -1, &st, NULL);
      sqlite3_bind_text(st, 1, path, -1, SQLITE_TRANSIENT);
      TEST_ASSERT_EQUAL_INT(SQLITE_ROW, sqlite3_step(st));
      TEST_ASSERT_EQUAL_INT64(d_id, sqlite3_column_int64(st, 0));
      sqlite3_finalize(st);
   }
   expect_art("m/S/Album - Disc 2/01.flac", late, sizeof(late));
   expect_art("m/H/01.flac", emb, sizeof(emb));
   expect_art("m/H/02.flac", emb, sizeof(emb));

   /* The sweep keeps what tracks use (emb, cov, late) and drops the replaced cover */
   TEST_ASSERT_EQUAL_INT(4, cached_images());
   TEST_ASSERT_EQUAL_INT(SUCCESS, music_db_art_sweep());
   TEST_ASSERT_EQUAL_INT(3, cached_images());

   test_rm_tree(s_lib);
}

/* A cover that can't be stored (the cache unwritable, as on a full disk)
 * leaves its folder to be tried again: the art arrives on a later scan even
 * though nothing in the folder changed */
static void test_scan_art_retried_after_write_failure(void) {
   static const uint8_t cov[] = { 0xFF, 0xD8, 0xFF, 'r', 'e', 't', 'r', 'y' };
   snprintf(s_lib, sizeof(s_lib), "/tmp/test_music_scan_XXXXXX");
   TEST_ASSERT_NOT_NULL(mkdtemp(s_lib));
   char locked[96], cache[128], root[96];
   snprintf(locked, sizeof(locked), "%s/locked", s_lib);
   snprintf(cache, sizeof(cache), "%s/cache", locked);
   snprintf(root, sizeof(root), "%s/m", s_lib);
   TEST_ASSERT_EQUAL_INT(0, mkdir(locked, 0500));
   TEST_ASSERT_EQUAL_INT(SUCCESS, music_art_init(cache));
   lib_put("m/A/01.flac", "x", 1);
   lib_put("m/A/cover.jpg", cov, sizeof(cov));

   music_db_scan_stats_t stats;
   TEST_ASSERT_EQUAL_INT(SUCCESS, music_db_scan(root, &stats));
   expect_art("m/A/01.flac", NULL, 0);

   TEST_ASSERT_EQUAL_INT(0, chmod(locked, 0700));
   TEST_ASSERT_EQUAL_INT(SUCCESS, music_db_scan(root, &stats));
   TEST_ASSERT_EQUAL_INT(1, stats.files_updated);
   char got[MUSIC_ART_NAME_MAX], want[MUSIC_ART_NAME_MAX];
   art_of("m/A/01.flac", got, sizeof(got));
   art_name_of(cov, sizeof(cov), want);
   TEST_ASSERT_EQUAL_STRING(want, got);

   test_rm_tree(s_lib);
}

/* A track the scan can't read keeps the row it had (a disk hiccup must not
 * write empty tags over a library) */
static void test_scan_keeps_row_it_cannot_read(void) {
   snprintf(s_lib, sizeof(s_lib), "/tmp/test_music_scan_XXXXXX");
   TEST_ASSERT_NOT_NULL(mkdtemp(s_lib));
   char cache[96], root[96], path[PATH_MAX];
   snprintf(cache, sizeof(cache), "%s/cache", s_lib);
   snprintf(root, sizeof(root), "%s/m", s_lib);
   TEST_ASSERT_EQUAL_INT(SUCCESS, music_art_init(cache));
   lib_put("m/A/01.flac", STUB_FAIL, sizeof(STUB_FAIL) - 1);
   snprintf(path, sizeof(path), "%s/m/A/01.flac", s_lib);
   insert_track(path, "Kept", "Band", "Album", NULL, MUSIC_SOURCE_LOCAL, 200);

   music_db_scan_stats_t stats;
   TEST_ASSERT_EQUAL_INT(SUCCESS, music_db_scan(root, &stats)); /* its folder is new: re-read */
   TEST_ASSERT_EQUAL_INT(0, stats.files_updated);
   music_search_result_t r;
   bool found = false;
   TEST_ASSERT_EQUAL_INT(SUCCESS, music_db_get_by_path(path, &r, &found));
   TEST_ASSERT_TRUE(found);
   TEST_ASSERT_EQUAL_STRING("Kept", r.title);
   TEST_ASSERT_EQUAL_INT(200, (int)r.duration_sec);

   test_rm_tree(s_lib);
}

/* A file retagged by a tagger that keeps its mtime still gets its new tags:
 * its folder's signature sees the size change, and the tags differ */
static void test_scan_sees_retag_that_kept_mtime(void) {
   snprintf(s_lib, sizeof(s_lib), "/tmp/test_music_scan_XXXXXX");
   TEST_ASSERT_NOT_NULL(mkdtemp(s_lib));
   char cache[96], root[96], path[PATH_MAX];
   snprintf(cache, sizeof(cache), "%s/cache", s_lib);
   snprintf(root, sizeof(root), "%s/m", s_lib);
   TEST_ASSERT_EQUAL_INT(SUCCESS, music_art_init(cache));
   lib_put("m/A/01.flac", STUB_TITLE "Old", sizeof(STUB_TITLE) - 1 + 3);
   snprintf(path, sizeof(path), "%s/m/A/01.flac", s_lib);

   music_db_scan_stats_t stats;
   TEST_ASSERT_EQUAL_INT(SUCCESS, music_db_scan(root, &stats));
   struct stat before;
   TEST_ASSERT_EQUAL_INT(0, stat(path, &before));

   lib_put("m/A/01.flac", STUB_TITLE "Newer", sizeof(STUB_TITLE) - 1 + 5);
   struct timespec keep[2] = { before.st_atim, before.st_mtim };
   TEST_ASSERT_EQUAL_INT(0, utimensat(AT_FDCWD, path, keep, 0));
   TEST_ASSERT_EQUAL_INT(SUCCESS, music_db_scan(root, &stats));

   music_search_result_t r;
   bool found = false;
   TEST_ASSERT_EQUAL_INT(SUCCESS, music_db_get_by_path(path, &r, &found));
   TEST_ASSERT_TRUE(found);
   TEST_ASSERT_EQUAL_STRING("Newer", r.title);

   test_rm_tree(s_lib);
}

/* A cache deleted (or an older music.db restored) doesn't leave covers
 * missing for good: the sweep sees the files gone and the next scan finds
 * them again */
static void test_scan_restores_lost_cache(void) {
   static const uint8_t cov[] = { 0xFF, 0xD8, 0xFF, 'l', 'o', 's', 't' };
   snprintf(s_lib, sizeof(s_lib), "/tmp/test_music_scan_XXXXXX");
   TEST_ASSERT_NOT_NULL(mkdtemp(s_lib));
   char cache[96], root[96];
   snprintf(cache, sizeof(cache), "%s/cache", s_lib);
   snprintf(root, sizeof(root), "%s/m", s_lib);
   TEST_ASSERT_EQUAL_INT(SUCCESS, music_art_init(cache));
   lib_put("m/A/01.flac", "x", 1);
   lib_put("m/A/cover.jpg", cov, sizeof(cov));

   music_db_scan_stats_t stats;
   TEST_ASSERT_EQUAL_INT(SUCCESS, music_db_scan(root, &stats));
   expect_art("m/A/01.flac", cov, sizeof(cov));

   test_rm_tree(cache);
   TEST_ASSERT_EQUAL_INT(SUCCESS, music_db_art_sweep());
   expect_art("m/A/01.flac", NULL, 0); /* the row no longer names a missing file */

   TEST_ASSERT_EQUAL_INT(SUCCESS, music_db_scan(root, &stats));
   expect_art("m/A/01.flac", cov, sizeof(cov)); /* and the file is back in the cache */

   test_rm_tree(s_lib);
}

int main(void) {
   UNITY_BEGIN();
   RUN_TEST(test_source_names);
   RUN_TEST(test_source_prefixes);
   RUN_TEST(test_source_from_path);
   RUN_TEST(test_init_cleanup);
   RUN_TEST(test_schema_migration_idempotent);
   RUN_TEST(test_album_folder);
   RUN_TEST(test_insert_stores_album_identity);
   RUN_TEST(test_migration_fills_album_folders);
   RUN_TEST(test_album_find_same_name_artists);
   RUN_TEST(test_album_find_copies_and_sequels);
   RUN_TEST(test_album_find_various_and_ties);
   RUN_TEST(test_album_find_flat_folder);
   RUN_TEST(test_album_same_folder_formats);
   RUN_TEST(test_album_browse_cache);
   RUN_TEST(test_album_tracks_order);
   RUN_TEST(test_search_basic);
   RUN_TEST(test_search_by_title);
   RUN_TEST(test_search_by_album);
   RUN_TEST(test_search_by_genre);
   RUN_TEST(test_search_dedup_local_wins);
   RUN_TEST(test_search_dedup_plex_only);
   RUN_TEST(test_search_source_word);
   RUN_TEST(test_query_take_source);
   RUN_TEST(test_search_dedup_case_insensitive);
   RUN_TEST(test_search_dedup_different_titles);
   RUN_TEST(test_search_like_escaping);
   RUN_TEST(test_list_artists_dedup);
   RUN_TEST(test_list_albums_dedup);
   RUN_TEST(test_get_by_artist_dedup);
   RUN_TEST(test_stats_dedup);
   RUN_TEST(test_get_by_path_local);
   RUN_TEST(test_get_by_path_plex);
   RUN_TEST(test_get_by_path_missing);
   RUN_TEST(test_stale_deletion_scoped);
   RUN_TEST(test_remove_source_unshadows_plex);
   RUN_TEST(test_pick_best_bare_title_prefers_close_match);
   RUN_TEST(test_pick_best_artist_dominates);
   RUN_TEST(test_pick_best_exact_title);
   RUN_TEST(test_pick_best_no_match_falls_back);
   RUN_TEST(test_pick_best_empty);
   RUN_TEST(test_query_punctuation_mismatch);
   RUN_TEST(test_query_pagination);
   RUN_TEST(test_query_total_after_fielded_filter);
   RUN_TEST(test_query_album_filter);
   RUN_TEST(test_query_ranks_whole_match_set);
   RUN_TEST(test_query_same_source_dedup);
   RUN_TEST(test_query_cross_field_and_fallback);
   RUN_TEST(test_query_filters_only_and_empty);
   RUN_TEST(test_albums_by_artist);
   RUN_TEST(test_query_review_regressions);
   RUN_TEST(test_pick_best_artist_punctuation);
   RUN_TEST(test_art_reaches_readers);
   RUN_TEST(test_scan_album_art);
   RUN_TEST(test_scan_art_retried_after_write_failure);
   RUN_TEST(test_scan_keeps_row_it_cannot_read);
   RUN_TEST(test_scan_sees_retag_that_kept_mtime);
   RUN_TEST(test_scan_restores_lost_cache);
   return UNITY_END();
}
