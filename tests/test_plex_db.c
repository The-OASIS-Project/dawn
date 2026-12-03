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
 * Unit tests for the Plex sync's album art (plex_db.c), against a stubbed Plex
 * client: art fetched once per album thumb, kept across syncs while the thumb
 * stays, fetched again when it changes, and retried after the server was down.
 */

#define _GNU_SOURCE /* nftw */
#include <json-c/json.h>
#include <limits.h>
#include <sodium.h>
#include <sqlite3.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "audio/audio_decoder.h"
#include "audio/music_art.h"
#include "audio/music_db.h"
#include "audio/music_source.h"
#include "audio/plex_client.h"
#include "audio/plex_db.h"
#include "dawn_error.h"
#include "test_files.h"
#include "unity.h"

/* =============================================================================
 * Stubs: the decoder (music_db.c's scan, never run here) and a Plex server
 * holding two albums of two tracks each
 * ============================================================================= */

static const char *stub_extensions[] = { ".flac", NULL };
const char **audio_decoder_get_extensions(void) {
   return (const char **)stub_extensions;
}
int audio_decoder_get_metadata(const char *path, audio_metadata_t *meta, audio_picture_t *pic) {
   (void)path;
   memset(meta, 0, sizeof(*meta));
   if (pic) {
      memset(pic, 0, sizeof(*pic));
   }
   return 0;
}

static atomic_bool s_stopping; /* the scanner's stop flag, passed to sync() */

static char s_thumb[2][64]; /* each album's thumb on the server */
static int s_fetches;       /* plex_client_fetch_art() calls */
static int s_listings;      /* plex_client_list_all_tracks() calls */
static bool s_unreachable;  /* the server is down for art */
static time_t s_scanned_at; /* the library's scannedAt; 0 = always a full sync */

int plex_client_init(void) {
   return SUCCESS;
}
bool plex_client_is_configured(void) {
   return true;
}
int plex_client_get_library_updated_at(time_t *updated_at_out) {
   *updated_at_out = s_scanned_at;
   return SUCCESS;
}

json_object *plex_client_list_all_tracks(int offset, int limit) {
   (void)limit;
   s_listings++;
   json_object *page = json_object_new_object();
   json_object *tracks = json_object_new_array();
   for (int a = 0; offset == 0 && a < 2; a++) {
      for (int t = 0; t < 2; t++) {
         char path[64], title[32], key[16];
         snprintf(path, sizeof(path), "plex:/library/parts/%d%d/file.flac", a, t);
         snprintf(title, sizeof(title), "Track %d", t + 1);
         snprintf(key, sizeof(key), "%d", 100 + a);
         json_object *tr = json_object_new_object();
         json_object_object_add(tr, "path", json_object_new_string(path));
         json_object_object_add(tr, "title", json_object_new_string(title));
         json_object_object_add(tr, "artist", json_object_new_string("Band"));
         json_object_object_add(tr, "album", json_object_new_string(a ? "Two" : "One"));
         json_object_object_add(tr, "album_key", json_object_new_string(key));
         json_object_object_add(tr, "art_src", json_object_new_string(s_thumb[a]));
         json_object_array_add(tracks, tr);
      }
   }
   json_object_object_add(page, "tracks", tracks);
   return page;
}

/* The art a thumb's transcode returns: a JPEG naming the thumb */
static size_t thumb_image(const char *thumb, uint8_t *out, size_t cap) {
   out[0] = 0xFF;
   out[1] = 0xD8;
   out[2] = 0xFF;
   int n = snprintf((char *)out + 3, cap - 3, "%s", thumb);
   return 3 + (size_t)n;
}

int plex_client_fetch_art(const char *thumb,
                          const atomic_bool *cancel,
                          char *out_path,
                          size_t out_path_size) {
   (void)cancel;
   s_fetches++;
   if (s_unreachable) {
      return PLEX_DOWNLOAD_UNREACHABLE;
   }
   snprintf(out_path, out_path_size, "/tmp/test_plex_art_XXXXXX");
   int fd = mkstemp(out_path);
   TEST_ASSERT_TRUE(fd >= 0);
   uint8_t img[96];
   size_t n = thumb_image(thumb, img, sizeof(img));
   TEST_ASSERT_EQUAL_INT((int)n, (int)write(fd, img, n));
   close(fd);
   return SUCCESS;
}

/* =============================================================================
 * Setup
 * ============================================================================= */

static char s_dir[64];
static char s_db[96];
static const music_source_provider_t *s_plex;

void setUp(void) {
   snprintf(s_dir, sizeof(s_dir), "/tmp/test_plex_db_XXXXXX");
   TEST_ASSERT_NOT_NULL(mkdtemp(s_dir));
   snprintf(s_db, sizeof(s_db), "%s/music.db", s_dir);
   TEST_ASSERT_EQUAL_INT(SUCCESS, music_db_init(s_db));
   s_plex = plex_db_get_provider();
   TEST_ASSERT_EQUAL_INT(SUCCESS, s_plex->init(s_db));
   snprintf(s_thumb[0], sizeof(s_thumb[0]), "/library/metadata/100/thumb/1");
   snprintf(s_thumb[1], sizeof(s_thumb[1]), "/library/metadata/101/thumb/1");
   s_fetches = 0;
   s_listings = 0;
   s_unreachable = false;
   s_scanned_at = 0;
}

void tearDown(void) {
   s_plex->cleanup();
   music_db_cleanup();
   test_rm_tree(s_dir);
}

/* The art name for album @p a's current thumb */
static void expected_art(int a, char out[MUSIC_ART_NAME_MAX]) {
   uint8_t img[96];
   size_t n = thumb_image(s_thumb[a], img, sizeof(img));
   unsigned char hash[MUSIC_ART_HASH_HEX / 2];
   char hex[MUSIC_ART_HASH_HEX + 1];
   crypto_generichash(hash, sizeof(hash), img, n, NULL, 0);
   sodium_bin2hex(hex, sizeof(hex), hash, sizeof(hash));
   snprintf(out, MUSIC_ART_NAME_MAX, "%s.jpg", hex);
}

/* How many of album @p a's tracks have @p art ("" = none) */
static int tracks_with_art(int a, const char *art) {
   sqlite3 *db = NULL;
   TEST_ASSERT_EQUAL_INT(SQLITE_OK, sqlite3_open(s_db, &db));
   sqlite3_stmt *st = NULL;
   sqlite3_prepare_v2(db,
                      "SELECT COUNT(*) FROM music_metadata WHERE album_id = ? AND "
                      "IFNULL(art, '') = ?",
                      -1, &st, NULL);
   char album_id[32];
   snprintf(album_id, sizeof(album_id), "plex:%d", 100 + a);
   sqlite3_bind_text(st, 1, album_id, -1, SQLITE_TRANSIENT);
   sqlite3_bind_text(st, 2, art, -1, SQLITE_STATIC);
   TEST_ASSERT_EQUAL_INT(SQLITE_ROW, sqlite3_step(st));
   int n = sqlite3_column_int(st, 0);
   sqlite3_finalize(st);
   sqlite3_close(db);
   return n;
}

/* =============================================================================
 * Tests
 * ============================================================================= */

/* One fetch per album, every track of it gets the art, and a re-sync keeps it
 * without fetching again; a changed thumb is fetched and the other kept */
static void test_art_fetched_once_and_kept(void) {
   char one[MUSIC_ART_NAME_MAX], two[MUSIC_ART_NAME_MAX];
   TEST_ASSERT_EQUAL_INT(SUCCESS, s_plex->sync(&s_stopping));
   TEST_ASSERT_EQUAL_INT(2, s_fetches);
   expected_art(0, one);
   expected_art(1, two);
   TEST_ASSERT_EQUAL_INT(2, tracks_with_art(0, one));
   TEST_ASSERT_EQUAL_INT(2, tracks_with_art(1, two));

   TEST_ASSERT_EQUAL_INT(SUCCESS, s_plex->sync(&s_stopping));
   TEST_ASSERT_EQUAL_INT(2, s_fetches);
   TEST_ASSERT_EQUAL_INT(2, tracks_with_art(0, one));

   snprintf(s_thumb[1], sizeof(s_thumb[1]), "/library/metadata/101/thumb/2");
   TEST_ASSERT_EQUAL_INT(SUCCESS, s_plex->sync(&s_stopping));
   TEST_ASSERT_EQUAL_INT(3, s_fetches);
   expected_art(1, two);
   TEST_ASSERT_EQUAL_INT(2, tracks_with_art(0, one));
   TEST_ASSERT_EQUAL_INT(2, tracks_with_art(1, two));
}

/* A server down for art stops the cycle after one try; the next sync fills it */
static void test_art_retried_after_unreachable(void) {
   s_unreachable = true;
   TEST_ASSERT_EQUAL_INT(SUCCESS, s_plex->sync(&s_stopping));
   TEST_ASSERT_EQUAL_INT(1, s_fetches);
   TEST_ASSERT_EQUAL_INT(2, tracks_with_art(0, ""));

   s_unreachable = false;
   TEST_ASSERT_EQUAL_INT(SUCCESS, s_plex->sync(&s_stopping));
   char one[MUSIC_ART_NAME_MAX];
   expected_art(0, one);
   TEST_ASSERT_EQUAL_INT(2, tracks_with_art(0, one));
}

/* A library Plex reports unchanged skips the track sync but still fetches
 * art an earlier sync couldn't */
static void test_art_fetched_when_library_unchanged(void) {
   s_scanned_at = 1234;
   s_unreachable = true;
   TEST_ASSERT_EQUAL_INT(SUCCESS, s_plex->sync(&s_stopping));
   TEST_ASSERT_EQUAL_INT(2, tracks_with_art(0, ""));

   s_unreachable = false;
   int listings = s_listings;
   TEST_ASSERT_EQUAL_INT(SUCCESS, s_plex->sync(&s_stopping));
   TEST_ASSERT_EQUAL_INT(listings, s_listings); /* "unchanged, skipping": no track listing */
   char one[MUSIC_ART_NAME_MAX], two[MUSIC_ART_NAME_MAX];
   expected_art(0, one);
   expected_art(1, two);
   TEST_ASSERT_EQUAL_INT(2, tracks_with_art(0, one));
   TEST_ASSERT_EQUAL_INT(2, tracks_with_art(1, two));
}

/* A scanner told to stop fetches nothing; the art waits for the next sync */
static void test_art_not_fetched_while_stopping(void) {
   atomic_store(&s_stopping, true);
   TEST_ASSERT_EQUAL_INT(SUCCESS, s_plex->sync(&s_stopping));
   atomic_store(&s_stopping, false);
   TEST_ASSERT_EQUAL_INT(0, s_fetches);
   TEST_ASSERT_EQUAL_INT(2, tracks_with_art(1, ""));
}

/* A deleted cache is noticed by the sweep and its covers fetched again */
static void test_art_fetched_again_after_cache_lost(void) {
   TEST_ASSERT_EQUAL_INT(SUCCESS, s_plex->sync(&s_stopping));
   TEST_ASSERT_EQUAL_INT(2, s_fetches);
   char cache[128];
   snprintf(cache, sizeof(cache), "%s/music_art", s_dir);
   test_rm_tree(cache);
   TEST_ASSERT_EQUAL_INT(SUCCESS, music_db_art_sweep());
   TEST_ASSERT_EQUAL_INT(2, tracks_with_art(0, ""));

   TEST_ASSERT_EQUAL_INT(SUCCESS, s_plex->sync(&s_stopping));
   TEST_ASSERT_EQUAL_INT(4, s_fetches);
   char one[MUSIC_ART_NAME_MAX];
   expected_art(0, one);
   TEST_ASSERT_EQUAL_INT(2, tracks_with_art(0, one));
   TEST_ASSERT_EQUAL_INT(SUCCESS, music_art_check(one));
}

int main(void) {
   UNITY_BEGIN();
   RUN_TEST(test_art_fetched_once_and_kept);
   RUN_TEST(test_art_retried_after_unreachable);
   RUN_TEST(test_art_fetched_when_library_unchanged);
   RUN_TEST(test_art_not_fetched_while_stopping);
   RUN_TEST(test_art_fetched_again_after_cache_lost);
   return UNITY_END();
}
