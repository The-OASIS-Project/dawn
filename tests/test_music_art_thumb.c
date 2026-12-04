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
 * Unit tests for the album art thumbnail pass (music_art_thumb.c): covers get
 * every size as JPEGs (PNGs with transparency), a cover with some sizes gets
 * the rest, a small one keeps its size, an
 * oversized, too-large-to-decode, corrupt or EXIF-rotated one gets none, WebP
 * and GIF are skipped, the stop flag is honoured.  Covers are made with MuPDF
 * and libjpeg here, and thumbnails decoded with MuPDF.
 */

#define _XOPEN_SOURCE 700
#include <limits.h>
#include <mupdf/fitz.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

/* After stdio.h and stddef.h: it uses FILE and size_t without including them */
#include <jpeglib.h>

#include "audio/music_art.h"
#include "audio/music_art_thumb.h"
#include "dawn_error.h"
#include "test_files.h"
#include "unity.h"

static char s_root[64];
static char s_cache[128];
static fz_context *s_ctx;

void setUp(void) {
   snprintf(s_root, sizeof(s_root), "/tmp/test_music_art_thumb_XXXXXX");
   TEST_ASSERT_NOT_NULL(mkdtemp(s_root));
   snprintf(s_cache, sizeof(s_cache), "%s/cache", s_root);
   TEST_ASSERT_EQUAL_INT(SUCCESS, music_art_init(s_cache));
   s_ctx = fz_new_context(NULL, NULL, FZ_STORE_DEFAULT);
   TEST_ASSERT_NOT_NULL(s_ctx);
}

void tearDown(void) {
   fz_drop_context(s_ctx);
   test_rm_tree(s_root);
}

/* Store a w x h PNG of a diagonal gradient as a cover, with an alpha channel
 * at half opacity when @p alpha; its art name in @p name */
static void cover_png_alpha(int w, int h, int alpha, char name[MUSIC_ART_NAME_MAX]) {
   fz_pixmap *pix = fz_new_pixmap(s_ctx, fz_device_rgb(s_ctx), w, h, NULL, alpha);
   for (int y = 0; y < h; y++) {
      unsigned char *row = pix->samples + y * pix->stride;
      for (int x = 0; x < w; x++) {
         unsigned char *px = row + x * pix->n;
         px[0] = (unsigned char)(x * 255 / w);
         px[1] = (unsigned char)(y * 255 / h);
         px[2] = 99;
         if (alpha) {
            px[3] = 128;
         }
      }
   }
   fz_buffer *png = fz_new_buffer_from_pixmap_as_png(s_ctx, pix, fz_default_color_params);
   unsigned char *data = NULL;
   size_t len = fz_buffer_storage(s_ctx, png, &data);
   TEST_ASSERT_EQUAL_INT(SUCCESS, music_art_store(data, len, name));
   fz_drop_buffer(s_ctx, png);
   fz_drop_pixmap(s_ctx, pix);
}

static void cover_png(int w, int h, char name[MUSIC_ART_NAME_MAX]) {
   cover_png_alpha(w, h, 0, name);
}

/* A thumbnail's size, decoded; false when it isn't there.  Its format in
 * *ext_out when not NULL. */
static bool thumb_size_ext(const char *name, int size, int *w, int *h, const char **ext_out) {
   char path[PATH_MAX];
   const char *ext = NULL;
   if (music_art_thumb_find(name, size, path, sizeof(path), &ext) != SUCCESS) {
      return false;
   }
   if (ext_out) {
      *ext_out = ext;
   }
   fz_image *img = fz_new_image_from_file(s_ctx, path);
   *w = img->w;
   *h = img->h;
   fz_drop_image(s_ctx, img);
   return true;
}

static bool thumb_size(const char *name, int size, int *w, int *h) {
   return thumb_size_ext(name, size, w, h, NULL);
}

static void test_every_size(void) {
   char name[MUSIC_ART_NAME_MAX];
   cover_png(600, 400, name);
   TEST_ASSERT_EQUAL_INT(SUCCESS, music_art_thumbs_make(NULL));
   int w = 0, h = 0;
   const char *ext = NULL;
   TEST_ASSERT_TRUE(thumb_size_ext(name, MUSIC_ART_THUMB_SMALL, &w, &h, &ext));
   TEST_ASSERT_EQUAL_STRING("jpg", ext); /* opaque: JPEG */
   TEST_ASSERT_EQUAL_INT(64, w);
   TEST_ASSERT_EQUAL_INT(43, h);
   TEST_ASSERT_TRUE(thumb_size(name, MUSIC_ART_THUMB_LARGE, &w, &h));
   TEST_ASSERT_EQUAL_INT(128, w);
   TEST_ASSERT_EQUAL_INT(85, h);
   TEST_ASSERT_TRUE(thumb_size(name, MUSIC_ART_THUMB_XLARGE, &w, &h));
   TEST_ASSERT_EQUAL_INT(256, w);
   TEST_ASSERT_EQUAL_INT(171, h);

   /* Made once: a second pass finds nothing to do and leaves them */
   int before = test_count_files(s_cache);
   TEST_ASSERT_EQUAL_INT(SUCCESS, music_art_thumbs_make(NULL));
   TEST_ASSERT_EQUAL_INT(before, test_count_files(s_cache));
}

static void test_small_cover_keeps_its_size(void) {
   char name[MUSIC_ART_NAME_MAX];
   cover_png(40, 30, name);
   TEST_ASSERT_EQUAL_INT(SUCCESS, music_art_thumbs_make(NULL));
   int w = 0, h = 0;
   TEST_ASSERT_TRUE(thumb_size(name, MUSIC_ART_THUMB_SMALL, &w, &h));
   TEST_ASSERT_EQUAL_INT(40, w);
   TEST_ASSERT_EQUAL_INT(30, h);
   TEST_ASSERT_TRUE(thumb_size(name, MUSIC_ART_THUMB_LARGE, &w, &h));
   TEST_ASSERT_EQUAL_INT(40, w);
   TEST_ASSERT_TRUE(thumb_size(name, MUSIC_ART_THUMB_XLARGE, &w, &h));
   TEST_ASSERT_EQUAL_INT(40, w);
}

/* A cover that has some sizes (an install upgraded to a new size) gets the
 * missing one, and keeps the files it had */
static void test_new_size_added(void) {
   char name[MUSIC_ART_NAME_MAX];
   cover_png(600, 400, name);
   TEST_ASSERT_EQUAL_INT(SUCCESS, music_art_thumbs_make(NULL));
   char kept[PATH_MAX], gone[PATH_MAX];
   TEST_ASSERT_EQUAL_INT(SUCCESS, music_art_thumb_find(name, MUSIC_ART_THUMB_SMALL, kept,
                                                       sizeof(kept), NULL));
   TEST_ASSERT_EQUAL_INT(SUCCESS, music_art_thumb_find(name, MUSIC_ART_THUMB_XLARGE, gone,
                                                       sizeof(gone), NULL));
   struct stat before, after;
   TEST_ASSERT_EQUAL_INT(0, stat(kept, &before));
   TEST_ASSERT_EQUAL_INT(0, unlink(gone));

   TEST_ASSERT_EQUAL_INT(SUCCESS, music_art_thumbs_make(NULL));
   int w = 0, h = 0;
   TEST_ASSERT_TRUE(thumb_size(name, MUSIC_ART_THUMB_XLARGE, &w, &h));
   TEST_ASSERT_EQUAL_INT(256, w);
   TEST_ASSERT_EQUAL_INT(0, stat(kept, &after));
   TEST_ASSERT_EQUAL_UINT64(before.st_ino, after.st_ino); /* not rewritten */
}

/* A cover declaring more than the side limit is refused from its header */
static void test_oversized_refused(void) {
   char big[MUSIC_ART_NAME_MAX];
   cover_png(9000, 1, big);
   TEST_ASSERT_EQUAL_INT(SUCCESS, music_art_thumbs_make(NULL));
   int w = 0, h = 0;
   TEST_ASSERT_FALSE(thumb_size(big, MUSIC_ART_THUMB_SMALL, &w, &h));
   TEST_ASSERT_FALSE(thumb_size(big, MUSIC_ART_THUMB_LARGE, &w, &h));
}

/* WebP is stored (the WebUI shows it) but MuPDF can't read it: skipped */
static void test_webp_skipped(void) {
   static const uint8_t webp[] = { 'R', 'I', 'F', 'F', 4, 0, 0, 0, 'W', 'E', 'B', 'P', 'V', 'P' };
   char name[MUSIC_ART_NAME_MAX];
   TEST_ASSERT_EQUAL_INT(SUCCESS, music_art_store(webp, sizeof(webp), name));
   TEST_ASSERT_EQUAL_INT(SUCCESS, music_art_thumbs_make(NULL));
   int w = 0, h = 0;
   TEST_ASSERT_FALSE(thumb_size(name, MUSIC_ART_THUMB_SMALL, &w, &h));
   TEST_ASSERT_EQUAL_INT(1, test_count_files(s_cache));
}

/* Append a PNG chunk: length, type, data, CRC */
static void png_chunk(uint8_t **out,
                      size_t *len,
                      const char *type,
                      const uint8_t *data,
                      uint32_t n) {
   uint8_t *grown = realloc(*out, *len + 12 + n);
   TEST_ASSERT_NOT_NULL(grown);
   *out = grown;
   uint8_t *p = grown + *len;
   p[0] = (uint8_t)(n >> 24);
   p[1] = (uint8_t)(n >> 16);
   p[2] = (uint8_t)(n >> 8);
   p[3] = (uint8_t)n;
   memcpy(p + 4, type, 4);
   if (n) {
      memcpy(p + 8, data, n);
   }
   uint32_t crc = (uint32_t)crc32(crc32(0, NULL, 0), p + 4, 4 + n);
   p[8 + n] = (uint8_t)(crc >> 24);
   p[9 + n] = (uint8_t)(crc >> 16);
   p[10 + n] = (uint8_t)(crc >> 8);
   p[11 + n] = (uint8_t)crc;
   *len += 12 + n;
}

/* A PNG of @p side x @p side transparent RGBA pixels, deflated as it is made
 * (a few KB, though it decodes to side*side*4 bytes) */
static uint8_t *bomb_png(uint32_t side, size_t *len_out) {
   static const uint8_t sig[] = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n' };
   uint8_t *out = malloc(sizeof(sig));
   TEST_ASSERT_NOT_NULL(out);
   memcpy(out, sig, sizeof(sig));
   size_t len = sizeof(sig);
   const uint8_t ihdr[] = { (uint8_t)(side >> 24),
                            (uint8_t)(side >> 16),
                            (uint8_t)(side >> 8),
                            (uint8_t)side,
                            (uint8_t)(side >> 24),
                            (uint8_t)(side >> 16),
                            (uint8_t)(side >> 8),
                            (uint8_t)side,
                            8,
                            6,
                            /* RGBA */ 0,
                            0,
                            0 };
   png_chunk(&out, &len, "IHDR", ihdr, sizeof(ihdr));

   size_t row_len = 1 + (size_t)side * 4; /* filter byte, then pixels */
   uint8_t *row = calloc(1, row_len);
   size_t cap = 1 << 20;
   uint8_t *z = malloc(cap);
   TEST_ASSERT_NOT_NULL(row);
   TEST_ASSERT_NOT_NULL(z);
   z_stream zs = { 0 };
   TEST_ASSERT_EQUAL_INT(Z_OK, deflateInit(&zs, Z_BEST_COMPRESSION));
   zs.next_out = z;
   zs.avail_out = (uInt)cap;
   for (uint32_t y = 0; y < side; y++) {
      zs.next_in = row;
      zs.avail_in = (uInt)row_len;
      TEST_ASSERT_EQUAL_INT(Z_OK, deflate(&zs, Z_NO_FLUSH));
      TEST_ASSERT_TRUE(zs.avail_out > 0);
   }
   TEST_ASSERT_EQUAL_INT(Z_STREAM_END, deflate(&zs, Z_FINISH));
   png_chunk(&out, &len, "IDAT", z, (uint32_t)zs.total_out);
   deflateEnd(&zs);
   free(z);
   free(row);
   png_chunk(&out, &len, "IEND", NULL, 0);
   *len_out = len;
   return out;
}

/* Within the side limit but too much to decode: a PNG decodes whole (only
 * JPEG decodes reduced), 8000 x 8000 RGBA is 256 MB, and the allocation budget
 * refuses it */
static void test_decode_budget(void) {
   size_t len = 0;
   uint8_t *png = bomb_png(8000, &len);
   char name[MUSIC_ART_NAME_MAX];
   TEST_ASSERT_EQUAL_INT(SUCCESS, music_art_store(png, len, name));
   free(png);

   TEST_ASSERT_EQUAL_INT(SUCCESS, music_art_thumbs_make(NULL));
   int w = 0, h = 0;
   TEST_ASSERT_FALSE(thumb_size(name, MUSIC_ART_THUMB_SMALL, &w, &h));

   /* A cover after it still gets its thumbnails: the budget is all returned */
   char good[MUSIC_ART_NAME_MAX];
   cover_png(200, 200, good);
   TEST_ASSERT_EQUAL_INT(SUCCESS, music_art_thumbs_make(NULL));
   TEST_ASSERT_TRUE(thumb_size(good, MUSIC_ART_THUMB_SMALL, &w, &h));
}

/* Transparency is kept: an RGBA cover's thumbnail has alpha */
static void test_rgba_png(void) {
   char name[MUSIC_ART_NAME_MAX];
   cover_png_alpha(300, 300, 1, name);
   TEST_ASSERT_EQUAL_INT(SUCCESS, music_art_thumbs_make(NULL));
   char path[PATH_MAX];
   const char *ext = NULL;
   TEST_ASSERT_EQUAL_INT(SUCCESS, music_art_thumb_find(name, MUSIC_ART_THUMB_LARGE, path,
                                                       sizeof(path), &ext));
   TEST_ASSERT_EQUAL_STRING("png", ext);
   fz_image *img = fz_new_image_from_file(s_ctx, path);
   fz_pixmap *pix = fz_get_pixmap_from_image(s_ctx, img, NULL, NULL, NULL, NULL);
   TEST_ASSERT_EQUAL_INT(MUSIC_ART_THUMB_LARGE, pix->w);
   TEST_ASSERT_TRUE(pix->alpha);
   fz_drop_pixmap(s_ctx, pix);
   fz_drop_image(s_ctx, img);
}

/* GIF covers are served whole: MuPDF's GIF loader isn't run on outside bytes */
static void test_gif_skipped(void) {
   static const uint8_t gif[] = { 'G',  'I',  'F',  '8',  '9',  'a',  0x01, 0x00, 0x01, 0x00, 0x80,
                                  0x00, 0x00, 0xFF, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x21, 0xF9, 0x04,
                                  0x01, 0x00, 0x00, 0x00, 0x00, 0x2C, 0x00, 0x00, 0x00, 0x00, 0x01,
                                  0x00, 0x01, 0x00, 0x00, 0x02, 0x02, 0x44, 0x01, 0x00, 0x3B };
   char name[MUSIC_ART_NAME_MAX];
   TEST_ASSERT_EQUAL_INT(SUCCESS, music_art_store(gif, sizeof(gif), name));
   TEST_ASSERT_EQUAL_INT(SUCCESS, music_art_thumbs_make(NULL));
   int w = 0, h = 0;
   TEST_ASSERT_FALSE(thumb_size(name, MUSIC_ART_THUMB_SMALL, &w, &h));
}

/* Store a w x h JPEG of a diagonal gradient as a cover, with @p app1 (EXIF
 * data, or NULL) as its APP1 marker; its art name in @p name */
static void cover_jpeg(int w,
                       int h,
                       const uint8_t *app1,
                       unsigned app1_len,
                       char name[MUSIC_ART_NAME_MAX]) {
   unsigned char *rgb = malloc((size_t)w * (size_t)h * 3);
   TEST_ASSERT_NOT_NULL(rgb);
   for (int y = 0; y < h; y++) {
      for (int x = 0; x < w; x++) {
         unsigned char *px = rgb + ((size_t)y * (size_t)w + (size_t)x) * 3;
         px[0] = (unsigned char)(x * 255 / w);
         px[1] = (unsigned char)(y * 255 / h);
         px[2] = 99;
      }
   }
   struct jpeg_compress_struct c;
   struct jpeg_error_mgr err;
   unsigned char *jpg = NULL;
   unsigned long len = 0;
   c.err = jpeg_std_error(&err);
   jpeg_create_compress(&c);
   jpeg_mem_dest(&c, &jpg, &len);
   c.image_width = (JDIMENSION)w;
   c.image_height = (JDIMENSION)h;
   c.input_components = 3;
   c.in_color_space = JCS_RGB;
   jpeg_set_defaults(&c);
   jpeg_start_compress(&c, TRUE);
   if (app1) {
      jpeg_write_marker(&c, JPEG_APP0 + 1, app1, app1_len);
   }
   while (c.next_scanline < c.image_height) {
      JSAMPROW row = rgb + (size_t)c.next_scanline * (size_t)w * 3;
      jpeg_write_scanlines(&c, &row, 1);
   }
   jpeg_finish_compress(&c);
   jpeg_destroy_compress(&c);
   free(rgb);
   TEST_ASSERT_EQUAL_INT(SUCCESS, music_art_store(jpg, len, name));
   free(jpg);
}

/* A JPEG cover, the common case: both sizes made, aspect kept, written as
 * JPEG (the reduced decode isn't pinned here: the sizes come out the same) */
static void test_jpeg_cover(void) {
   char name[MUSIC_ART_NAME_MAX];
   cover_jpeg(999, 601, NULL, 0, name);
   TEST_ASSERT_EQUAL_INT(SUCCESS, music_art_thumbs_make(NULL));
   int w = 0, h = 0;
   const char *ext = NULL;
   TEST_ASSERT_TRUE(thumb_size_ext(name, MUSIC_ART_THUMB_SMALL, &w, &h, &ext));
   TEST_ASSERT_EQUAL_STRING("jpg", ext);
   TEST_ASSERT_EQUAL_INT(64, w);
   TEST_ASSERT_EQUAL_INT(39, h); /* 601 * 64 / 999, rounded */
   TEST_ASSERT_TRUE(thumb_size_ext(name, MUSIC_ART_THUMB_LARGE, &w, &h, &ext));
   TEST_ASSERT_EQUAL_STRING("jpg", ext);
   TEST_ASSERT_EQUAL_INT(128, w);
   TEST_ASSERT_EQUAL_INT(77, h); /* 601 * 128 / 999, rounded */
   TEST_ASSERT_TRUE(thumb_size_ext(name, MUSIC_ART_THUMB_XLARGE, &w, &h, &ext));
   TEST_ASSERT_EQUAL_STRING("jpg", ext);
   TEST_ASSERT_EQUAL_INT(256, w);
   TEST_ASSERT_EQUAL_INT(154, h); /* 601 * 256 / 999, rounded */
}

/* A JPEG whose EXIF data says to rotate it gets no thumbnails (they would be
 * sideways; browsers show the full cover upright) */
static void test_exif_rotated_skipped(void) {
   /* APP1: "Exif", a little-endian TIFF header, one IFD entry Orientation = 6 */
   static const uint8_t exif[] = { 'E', 'x', 'i', 'f', 0,    0,    'I', 'I', 42, 0, 8, 0,
                                   0,   0,   1,   0,   0x12, 0x01, 3,   0,   1,  0, 0, 0,
                                   6,   0,   0,   0,   0,    0,    0,   0,   0,  0 };
   char name[MUSIC_ART_NAME_MAX];
   cover_jpeg(200, 100, exif, sizeof(exif), name);
   TEST_ASSERT_EQUAL_INT(SUCCESS, music_art_thumbs_make(NULL));
   int w = 0, h = 0;
   TEST_ASSERT_FALSE(thumb_size(name, MUSIC_ART_THUMB_SMALL, &w, &h));
}

/* A PNG signature over garbage is stored (covers are checked by signature)
 * but gets no thumbnails, and the pass goes on to the next cover */
static void test_corrupt_cover(void) {
   static const uint8_t bad[] = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n', 'n', 'o', 'p', 'e' };
   char broken[MUSIC_ART_NAME_MAX], good[MUSIC_ART_NAME_MAX];
   TEST_ASSERT_EQUAL_INT(SUCCESS, music_art_store(bad, sizeof(bad), broken));
   cover_png(200, 200, good);
   TEST_ASSERT_EQUAL_INT(SUCCESS, music_art_thumbs_make(NULL));
   int w = 0, h = 0;
   TEST_ASSERT_FALSE(thumb_size(broken, MUSIC_ART_THUMB_SMALL, &w, &h));
   TEST_ASSERT_TRUE(thumb_size(good, MUSIC_ART_THUMB_SMALL, &w, &h));
}

static void test_stop_flag(void) {
   char name[MUSIC_ART_NAME_MAX];
   cover_png(300, 300, name);
   atomic_bool stopping = true;
   TEST_ASSERT_EQUAL_INT(SUCCESS, music_art_thumbs_make(&stopping));
   int w = 0, h = 0;
   TEST_ASSERT_FALSE(thumb_size(name, MUSIC_ART_THUMB_SMALL, &w, &h));
}

int main(void) {
   UNITY_BEGIN();
   RUN_TEST(test_every_size);
   RUN_TEST(test_small_cover_keeps_its_size);
   RUN_TEST(test_new_size_added);
   RUN_TEST(test_oversized_refused);
   RUN_TEST(test_webp_skipped);
   RUN_TEST(test_decode_budget);
   RUN_TEST(test_rgba_png);
   RUN_TEST(test_gif_skipped);
   RUN_TEST(test_jpeg_cover);
   RUN_TEST(test_exif_rotated_skipped);
   RUN_TEST(test_corrupt_cover);
   RUN_TEST(test_stop_flag);
   return UNITY_END();
}
