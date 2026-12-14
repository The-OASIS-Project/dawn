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
 * Unit tests for the album art cache (music_art.c): image signatures, art
 * names, storing, a folder's cover by file name, the sweep, and thumbnails'
 * place in the cache.
 */

#define _XOPEN_SOURCE 700
#include <limits.h>
#include <sodium.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "audio/audio_decoder.h"
#include "audio/music_art.h"
#include "core/image_sniff.h"
#include "dawn_error.h"
#include "test_files.h"
#include "unity.h"

static char s_root[64];   /* scratch for one test */
static char s_cache[128]; /* the art cache inside it */

static const uint8_t k_jpg[] = { 0xFF, 0xD8, 0xFF, 0xE0, 'j', 'p', 'g', '1' };
static const uint8_t k_jpg2[] = { 0xFF, 0xD8, 0xFF, 0xE0, 'j', 'p', 'g', '2' };
static const uint8_t k_png[] = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n', 'p', 'n', 'g' };

void setUp(void) {
   snprintf(s_root, sizeof(s_root), "/tmp/test_music_art_XXXXXX");
   TEST_ASSERT_NOT_NULL(mkdtemp(s_root));
   snprintf(s_cache, sizeof(s_cache), "%s/cache", s_root);
   TEST_ASSERT_EQUAL_INT(SUCCESS, music_art_init(s_cache));
}

void tearDown(void) {
   test_rm_tree(s_root);
}

/* Write bytes to <root>/<rel>, making its folder */
static void put(const char *rel, const void *data, size_t size) {
   char path[PATH_MAX + 64];
   snprintf(path, sizeof(path), "%s/%s", s_root, rel);
   char *slash = strrchr(path, '/');
   *slash = '\0';
   mkdir(path, 0700);
   *slash = '/';
   FILE *f = fopen(path, "wb");
   TEST_ASSERT_NOT_NULL(f);
   fwrite(data, 1, size, f);
   fclose(f);
}

/* The art name the cache gives these bytes */
static void name_of(const uint8_t *data, size_t size, char out[MUSIC_ART_NAME_MAX]) {
   TEST_ASSERT_EQUAL_INT(SUCCESS, music_art_store(data, size, out));
}

/* A folder's cover, as music_art_from_folder() picks it */
static int folder_cover(const char *rel, char out[MUSIC_ART_NAME_MAX]) {
   char path[PATH_MAX + 64];
   snprintf(path, sizeof(path), "%s/%s", s_root, rel);
   return music_art_from_folder(path, out);
}

static int files_in_cache(void) {
   return test_count_files(s_cache);
}

static void test_sniff(void) {
   TEST_ASSERT_EQUAL_STRING("jpg", image_sniff(k_jpg, sizeof(k_jpg)));
   TEST_ASSERT_EQUAL_STRING("png", image_sniff(k_png, sizeof(k_png)));
   TEST_ASSERT_EQUAL_STRING("gif", image_sniff((const uint8_t *)"GIF89a....", 10));
   TEST_ASSERT_EQUAL_STRING("webp", image_sniff((const uint8_t *)"RIFF\1\0\0\0WEBPVP8 ", 16));
   uint8_t bmp[18] = { 'B', 'M' };
   bmp[14] = 40;
   TEST_ASSERT_EQUAL_STRING("bmp", image_sniff(bmp, sizeof(bmp)));
   bmp[14] = 7; /* "BM" with no known header: some other file */
   TEST_ASSERT_NULL(image_sniff(bmp, sizeof(bmp)));
   TEST_ASSERT_NULL(image_sniff((const uint8_t *)"<html>", 6));
   TEST_ASSERT_NULL(image_sniff(k_jpg, 2)); /* too short */
   TEST_ASSERT_NULL(image_sniff((const uint8_t *)"RIFF\1\0\0\0WAVE", 12));
}

static void test_name_valid(void) {
   TEST_ASSERT_TRUE(music_art_name_valid("0123456789abcdef0123456789abcdef.jpg"));
   TEST_ASSERT_TRUE(music_art_name_valid("0123456789abcdef0123456789abcdef.webp"));
   TEST_ASSERT_FALSE(music_art_name_valid("0123456789ABCDEF0123456789abcdef.jpg"));
   TEST_ASSERT_FALSE(music_art_name_valid("0123456789abcdef0123456789abcde.jpg"));
   TEST_ASSERT_FALSE(music_art_name_valid("0123456789abcdef0123456789abcdef.jpeg"));
   TEST_ASSERT_FALSE(music_art_name_valid("0123456789abcdef0123456789abcdef.jpg/"));
   TEST_ASSERT_FALSE(music_art_name_valid("0123456789abcdef0123456789abcdef"));
   TEST_ASSERT_FALSE(music_art_name_valid("../3456789abcdef0123456789abcdef.jpg"));
   TEST_ASSERT_FALSE(music_art_name_valid(""));
   TEST_ASSERT_FALSE(music_art_name_valid(NULL));
}

/* The same image is one file under one name; a non-image is skipped */
static void test_store(void) {
   char a[MUSIC_ART_NAME_MAX], b[MUSIC_ART_NAME_MAX], c[MUSIC_ART_NAME_MAX];
   name_of(k_jpg, sizeof(k_jpg), a);
   name_of(k_jpg, sizeof(k_jpg), b);
   name_of(k_png, sizeof(k_png), c);
   TEST_ASSERT_TRUE(music_art_name_valid(a));
   TEST_ASSERT_EQUAL_STRING(a, b);
   TEST_ASSERT_EQUAL_STRING("png", strrchr(c, '.') + 1);
   TEST_ASSERT_EQUAL_INT(2, files_in_cache());

   char path[PATH_MAX];
   snprintf(path, sizeof(path), "%s/%.2s/%s", s_cache, a, a);
   struct stat st;
   TEST_ASSERT_EQUAL_INT(0, stat(path, &st));
   TEST_ASSERT_EQUAL_INT((int)sizeof(k_jpg), (int)st.st_size);

   char none[MUSIC_ART_NAME_MAX];
   TEST_ASSERT_EQUAL_INT(MUSIC_ART_SKIPPED, music_art_store((const uint8_t *)"text", 4, none));
   TEST_ASSERT_EQUAL_STRING("", none);
}

/* The cover names in order; anything else in the folder never counts */
static void test_folder_order(void) {
   char want[MUSIC_ART_NAME_MAX], got[MUSIC_ART_NAME_MAX];

   put("a/folder.jpg", k_jpg, sizeof(k_jpg));
   put("a/Cover.PNG", k_png, sizeof(k_png));
   name_of(k_png, sizeof(k_png), want);
   TEST_ASSERT_EQUAL_INT(SUCCESS, folder_cover("a", got));
   TEST_ASSERT_EQUAL_STRING(want, got);

   /* WMP's: the large one over the small one, both after named covers */
   put("b/AlbumArtSmall.jpg", k_jpg, sizeof(k_jpg));
   put("b/AlbumArt_{8EB71444-9452-42F1-A78B-0A656DDC2202}_Large.jpg", k_jpg2, sizeof(k_jpg2));
   name_of(k_jpg2, sizeof(k_jpg2), want);
   TEST_ASSERT_EQUAL_INT(SUCCESS, folder_cover("b", got));
   TEST_ASSERT_EQUAL_STRING(want, got);

   /* A name with "cover" in it, but not a back cover */
   put("c/Back Cover.jpg", k_jpg, sizeof(k_jpg));
   put("c/Gracie Folds - Pink Elephant - cover.png", k_png, sizeof(k_png));
   name_of(k_png, sizeof(k_png), want);
   TEST_ASSERT_EQUAL_INT(SUCCESS, folder_cover("c", got));
   TEST_ASSERT_EQUAL_STRING(want, got);

   /* Other pictures aren't album art */
   put("d/artist_-_album.jpg", k_jpg, sizeof(k_jpg));
   put("d/Back Cover.jpg", k_jpg, sizeof(k_jpg));
   put("d/Thumbs.db", "x", 1);
   put("d/cover.txt", k_jpg, sizeof(k_jpg));
   TEST_ASSERT_EQUAL_INT(MUSIC_ART_NONE, folder_cover("d", got));
   TEST_ASSERT_EQUAL_STRING("", got);

   TEST_ASSERT_EQUAL_INT(MUSIC_ART_NONE, folder_cover("missing", got));
}

/* A cover name that isn't an image, or is a link, gives way to the next */
static void test_folder_skips_bad_candidates(void) {
   char want[MUSIC_ART_NAME_MAX], got[MUSIC_ART_NAME_MAX];
   put("e/cover.jpg", "<html>not a picture</html>", 26);
   put("e/folder.jpg", k_jpg2, sizeof(k_jpg2));
   name_of(k_jpg2, sizeof(k_jpg2), want);
   TEST_ASSERT_EQUAL_INT(SUCCESS, folder_cover("e", got));
   TEST_ASSERT_EQUAL_STRING(want, got);

   put("f/real.png", k_png, sizeof(k_png));
   char target[PATH_MAX], link[PATH_MAX];
   snprintf(target, sizeof(target), "%s/f/real.png", s_root);
   snprintf(link, sizeof(link), "%s/f/cover.png", s_root);
   TEST_ASSERT_EQUAL_INT(0, symlink(target, link));
   TEST_ASSERT_EQUAL_INT(MUSIC_ART_NONE, folder_cover("f", got));
}

/* Count the covers music_art_each() visits */
static int count_cover(const char *name, void *ctx) {
   (void)name;
   (*(int *)ctx)++;
   return SUCCESS;
}

static void test_thumbs_and_sweep(void) {
   TEST_ASSERT_TRUE(music_art_thumb_size_ok(MUSIC_ART_THUMB_SMALL));
   TEST_ASSERT_TRUE(music_art_thumb_size_ok(MUSIC_ART_THUMB_LARGE));
   TEST_ASSERT_TRUE(music_art_thumb_size_ok(MUSIC_ART_THUMB_XLARGE));
   /* Covers decode to MUSIC_ART_THUMB_MAX, so it must be the largest size, or
    * a larger one would be scaled up from a smaller decode */
   for (int i = 0; i < MUSIC_ART_THUMB_COUNT; i++) {
      TEST_ASSERT_TRUE(music_art_thumb_sizes[i] <= MUSIC_ART_THUMB_MAX);
      TEST_ASSERT_TRUE(i == 0 || music_art_thumb_sizes[i] > music_art_thumb_sizes[i - 1]);
   }
   TEST_ASSERT_FALSE(music_art_thumb_size_ok(96));

   char keep[MUSIC_ART_NAME_MAX], drop[MUSIC_ART_NAME_MAX];
   name_of(k_jpg, sizeof(k_jpg), keep);
   name_of(k_png, sizeof(k_png), drop);
   char path[PATH_MAX], want[PATH_MAX];
   TEST_ASSERT_EQUAL_INT(SUCCESS, music_art_thumb_path(keep, MUSIC_ART_THUMB_SMALL, "jpg", path,
                                                       sizeof(path)));
   snprintf(want, sizeof(want), "%s/%.2s/%.32s.t%d.jpg", s_cache, keep, keep,
            MUSIC_ART_THUMB_SMALL);
   TEST_ASSERT_EQUAL_STRING(want, path);
   TEST_ASSERT_EQUAL_INT(FAILURE, music_art_thumb_path(keep, 96, "jpg", path, sizeof(path)));
   TEST_ASSERT_EQUAL_INT(FAILURE, music_art_thumb_path(keep, 64, "gif", path, sizeof(path)));
   TEST_ASSERT_EQUAL_INT(FAILURE, music_art_thumb_path("nope.jpg", 64, "jpg", path, sizeof(path)));

   /* Which covers get thumbnails (none in a build that can't make them) */
#ifdef HAVE_ART_THUMBS
   TEST_ASSERT_TRUE(music_art_has_thumbs(keep));
   TEST_ASSERT_TRUE(music_art_has_thumbs(drop));
#else
   TEST_ASSERT_FALSE(music_art_has_thumbs(keep));
#endif
   TEST_ASSERT_FALSE(music_art_has_thumbs("0123456789abcdef0123456789abcdef.gif"));
   TEST_ASSERT_FALSE(music_art_has_thumbs("0123456789abcdef0123456789abcdef.webp"));

   /* One cover's thumbnails as JPEGs, the other's as PNGs; found either way */
   for (int i = 0; i < MUSIC_ART_THUMB_COUNT; i++) {
      int size = music_art_thumb_sizes[i];
      TEST_ASSERT_EQUAL_INT(SUCCESS,
                            music_art_store_thumb(keep, size, "jpg", k_jpg, sizeof(k_jpg)));
      TEST_ASSERT_EQUAL_INT(SUCCESS,
                            music_art_store_thumb(drop, size, "png", k_png, sizeof(k_png)));
   }
   const char *ext = NULL;
   TEST_ASSERT_EQUAL_INT(SUCCESS, music_art_thumb_find(keep, MUSIC_ART_THUMB_SMALL, path,
                                                       sizeof(path), &ext));
   TEST_ASSERT_EQUAL_STRING("jpg", ext);
   TEST_ASSERT_EQUAL_INT(SUCCESS, music_art_thumb_find(drop, MUSIC_ART_THUMB_LARGE, path,
                                                       sizeof(path), &ext));
   TEST_ASSERT_EQUAL_STRING("png", ext);
   /* Not a thumbnail of ours: an unknown size, upper case */
   char odd[PATH_MAX], upper[PATH_MAX];
   snprintf(odd, sizeof(odd), "cache/%.2s/%.32s.t96.png", keep, keep);
   snprintf(upper, sizeof(upper), "cache/%.2s/%.32s.T64.png", keep, keep);
   put(odd, "x", 1);
   put(upper, "x", 1);
   /* Two covers, each with every size, and the two that aren't ours */
   TEST_ASSERT_EQUAL_INT(2 + 2 * MUSIC_ART_THUMB_COUNT + 2, files_in_cache());

   /* The walk visits covers, not thumbnails */
   int covers = 0;
   TEST_ASSERT_EQUAL_INT(SUCCESS, music_art_each(count_cover, &covers));
   TEST_ASSERT_EQUAL_INT(2, covers);

   /* A thumbnail stays with its cover and goes with it */
   const char *in_use[] = { keep };
   int removed = 0;
   TEST_ASSERT_EQUAL_INT(SUCCESS, music_art_sweep(in_use, 1, &removed));
   TEST_ASSERT_EQUAL_INT(1 + MUSIC_ART_THUMB_COUNT, removed); /* drop and its thumbnails */
   TEST_ASSERT_EQUAL_INT(1 + MUSIC_ART_THUMB_COUNT + 2, files_in_cache());
   for (int i = 0; i < MUSIC_ART_THUMB_COUNT; i++) {
      TEST_ASSERT_EQUAL_INT(SUCCESS, music_art_thumb_find(keep, music_art_thumb_sizes[i], path,
                                                          sizeof(path), NULL));
      TEST_ASSERT_EQUAL_INT(MUSIC_ART_NONE, music_art_thumb_find(drop, music_art_thumb_sizes[i],
                                                                 path, sizeof(path), NULL));
   }
}

/* Unused images and half-written files go; used ones and other files stay */
static void test_sweep(void) {
   char keep[MUSIC_ART_NAME_MAX], drop[MUSIC_ART_NAME_MAX];
   name_of(k_jpg, sizeof(k_jpg), keep);
   name_of(k_png, sizeof(k_png), drop);
   char tmp[PATH_MAX], other[PATH_MAX];
   snprintf(tmp, sizeof(tmp), "cache/%.2s/.tmp-%s", keep, keep);
   snprintf(other, sizeof(other), "cache/%.2s/README", keep);
   put(tmp, "x", 1);
   put(other, "x", 1);
   TEST_ASSERT_EQUAL_INT(4, files_in_cache());

   const char *in_use[] = { keep };
   int removed = 0;
   TEST_ASSERT_EQUAL_INT(SUCCESS, music_art_sweep(in_use, 1, &removed));
   TEST_ASSERT_EQUAL_INT(2, removed);
   TEST_ASSERT_EQUAL_INT(2, files_in_cache()); /* keep + README */

   TEST_ASSERT_EQUAL_INT(SUCCESS, music_art_sweep(NULL, 0, &removed));
   TEST_ASSERT_EQUAL_INT(1, removed);
}

/* A Vorbis picture comment: a FLAC picture block in base64, checked length by
 * length; the front cover wins over an earlier picture of another type */
static void test_vorbis_picture(void) {
   /* type 3, mime "image/jpeg", no description, 16 bytes of dims, 8 bytes of data */
   uint8_t block[64];
   size_t n = 0;
   const uint8_t head[] = { 0, 0, 0, 3, 0, 0, 0, 10 };
   memcpy(block + n, head, sizeof(head));
   n += sizeof(head);
   memcpy(block + n, "image/jpeg", 10);
   n += 10;
   memset(block + n, 0, 4 + 16);
   n += 20;
   const uint8_t len[] = { 0, 0, 0, sizeof(k_jpg) };
   memcpy(block + n, len, 4);
   n += 4;
   memcpy(block + n, k_jpg, sizeof(k_jpg));
   n += sizeof(k_jpg);

   char b64[160];
   sodium_bin2base64(b64, sizeof(b64), block, n, sodium_base64_VARIANT_ORIGINAL);
   char comment[200];
   int clen = snprintf(comment, sizeof(comment), "METADATA_BLOCK_PICTURE=%s", b64);

   audio_picture_t pic = { 0 };
   audio_picture_offer(&pic, "image/png", 9, 0, k_png, sizeof(k_png)); /* an earlier, other type */
   audio_picture_take_vorbis_comment(&pic, comment, (size_t)clen);
   TEST_ASSERT_EQUAL_INT(AUDIO_PICTURE_TYPE_FRONT, pic.type);
   TEST_ASSERT_EQUAL_INT((int)sizeof(k_jpg), (int)pic.size);
   TEST_ASSERT_EQUAL_MEMORY(k_jpg, pic.data, sizeof(k_jpg));
   audio_picture_free(&pic);

   /* Truncated: the data length runs past the block */
   sodium_bin2base64(b64, sizeof(b64), block, n - 3, sodium_base64_VARIANT_ORIGINAL);
   clen = snprintf(comment, sizeof(comment), "metadata_block_picture=%s", b64);
   audio_picture_take_vorbis_comment(&pic, comment, (size_t)clen);
   TEST_ASSERT_NULL(pic.data);

   /* A link is never taken */
   audio_picture_offer(&pic, "-->", 3, 3, (const uint8_t *)"http://x", 8);
   TEST_ASSERT_NULL(pic.data);

   /* COVERART: bare base64 image bytes */
   sodium_bin2base64(b64, sizeof(b64), k_png, sizeof(k_png), sodium_base64_VARIANT_ORIGINAL);
   clen = snprintf(comment, sizeof(comment), "COVERART=%s", b64);
   audio_picture_take_vorbis_comment(&pic, comment, (size_t)clen);
   TEST_ASSERT_EQUAL_INT((int)sizeof(k_png), (int)pic.size);
   audio_picture_free(&pic);

   /* Other comments are ignored */
   audio_picture_take_vorbis_comment(&pic, "TITLE=Song", 10);
   TEST_ASSERT_NULL(pic.data);
}

/* Each format's MIME type, and an art name's cache file */
static void test_mime_and_path(void) {
   TEST_ASSERT_EQUAL_STRING("image/jpeg", image_ext_mime("jpg"));
   TEST_ASSERT_EQUAL_STRING("image/webp", image_ext_mime("webp"));
   TEST_ASSERT_NULL(image_ext_mime("jpeg"));
   TEST_ASSERT_NULL(image_ext_mime("svg"));
   TEST_ASSERT_NULL(image_ext_mime(NULL));

   char path[PATH_MAX];
   TEST_ASSERT_EQUAL_INT(SUCCESS, music_art_path("0123456789abcdef0123456789abcdef.png", path,
                                                 sizeof(path)));
   char want[PATH_MAX];
   snprintf(want, sizeof(want), "%s/01/0123456789abcdef0123456789abcdef.png", s_cache);
   TEST_ASSERT_EQUAL_STRING(want, path);
   TEST_ASSERT_EQUAL_INT(FAILURE, music_art_path("../etc/passwd", path, sizeof(path)));
   TEST_ASSERT_EQUAL_INT(FAILURE, music_art_path("0123456789abcdef0123456789abcdef.png", path, 8));
}

/* A cover in the cache, one gone, and a name that can't be checked */
static void test_check(void) {
   char name[MUSIC_ART_NAME_MAX];
   TEST_ASSERT_EQUAL_INT(SUCCESS, music_art_store(k_jpg, sizeof(k_jpg), name));
   TEST_ASSERT_EQUAL_INT(SUCCESS, music_art_check(name));
   test_rm_tree(s_cache);
   TEST_ASSERT_EQUAL_INT(MUSIC_ART_NONE, music_art_check(name));
   TEST_ASSERT_EQUAL_INT(FAILURE, music_art_check("../etc/passwd"));
}

int main(void) {
   UNITY_BEGIN();
   RUN_TEST(test_sniff);
   RUN_TEST(test_name_valid);
   RUN_TEST(test_mime_and_path);
   RUN_TEST(test_check);
   RUN_TEST(test_store);
   RUN_TEST(test_folder_order);
   RUN_TEST(test_folder_skips_bad_candidates);
   RUN_TEST(test_sweep);
   RUN_TEST(test_thumbs_and_sweep);
   RUN_TEST(test_vorbis_picture);
   return UNITY_END();
}
