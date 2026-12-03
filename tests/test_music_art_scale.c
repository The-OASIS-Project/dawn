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
 * Unit tests for album art thumbnail scaling (music_art_scale.c): the size a
 * cover gets, and the area-average downscale.
 */

#include <stdint.h>
#include <string.h>

#include "audio/music_art_scale.h"
#include "dawn_error.h"
#include "unity.h"

void setUp(void) {
}

void tearDown(void) {
}

static void test_fit(void) {
   int w = 0, h = 0;
   music_art_fit(1000, 1000, 128, &w, &h);
   TEST_ASSERT_EQUAL_INT(128, w);
   TEST_ASSERT_EQUAL_INT(128, h);
   music_art_fit(1200, 1000, 128, &w, &h); /* landscape: width is the longest */
   TEST_ASSERT_EQUAL_INT(128, w);
   TEST_ASSERT_EQUAL_INT(107, h);
   music_art_fit(500, 1000, 64, &w, &h); /* portrait */
   TEST_ASSERT_EQUAL_INT(32, w);
   TEST_ASSERT_EQUAL_INT(64, h);
   music_art_fit(40, 30, 64, &w, &h); /* never enlarged */
   TEST_ASSERT_EQUAL_INT(40, w);
   TEST_ASSERT_EQUAL_INT(30, h);
   music_art_fit(5000, 2, 64, &w, &h); /* a sliver keeps a pixel */
   TEST_ASSERT_EQUAL_INT(64, w);
   TEST_ASSERT_EQUAL_INT(1, h);
}

/* An even colour stays that colour */
static void test_uniform(void) {
   static uint8_t src[30 * 20 * 3];
   for (size_t i = 0; i < sizeof(src); i += 3) {
      src[i] = 10;
      src[i + 1] = 200;
      src[i + 2] = 77;
   }
   uint8_t dst[7 * 5 * 3];
   TEST_ASSERT_EQUAL_INT(SUCCESS, music_art_box_scale(src, 30, 20, 30 * 3, 3, dst, 7, 5));
   for (size_t i = 0; i < sizeof(dst); i += 3) {
      TEST_ASSERT_EQUAL_UINT8(10, dst[i]);
      TEST_ASSERT_EQUAL_UINT8(200, dst[i + 1]);
      TEST_ASSERT_EQUAL_UINT8(77, dst[i + 2]);
   }
}

/* One-pixel black and white stripes average to grey, not to one of them (a
 * nearest-pixel scale would pick black or white per column) */
static void test_stripes_average(void) {
   enum {
      SW = 100,
      SH = 10,
      DW = 10,
      DH = 1
   };
   static uint8_t src[SW * SH];
   for (int y = 0; y < SH; y++) {
      for (int x = 0; x < SW; x++) {
         src[y * SW + x] = (x % 2) ? 255 : 0;
      }
   }
   uint8_t dst[DW * DH];
   TEST_ASSERT_EQUAL_INT(SUCCESS, music_art_box_scale(src, SW, SH, SW, 1, dst, DW, DH));
   for (int i = 0; i < DW; i++) {
      TEST_ASSERT_UINT8_WITHIN(1, 128, dst[i]);
   }
}

/* Each output pixel is the mean of exactly its block; the stride is honoured */
static void test_blocks_and_stride(void) {
   /* 4x2 pixels in rows of 6 bytes (2 bytes padding), to 2x1 */
   const uint8_t src[] = { 0, 10, 100, 200, 9, 9, 20, 30, 50, 50, 9, 9 };
   uint8_t dst[2];
   TEST_ASSERT_EQUAL_INT(SUCCESS, music_art_box_scale(src, 4, 2, 6, 1, dst, 2, 1));
   TEST_ASSERT_EQUAL_UINT8(15, dst[0]);  /* (0+10+20+30)/4 */
   TEST_ASSERT_EQUAL_UINT8(100, dst[1]); /* (100+200+50+50)/4 */
}

/* A ratio that isn't whole: [0, 255, 0] repeating, 192 to 128 (1.5 : 1),
 * covers each output pixel with a pixel and a half, averaging 85 everywhere.
 * Whole-pixel bins (1, 2, 1, 2...) would alternate 0 and 128 instead. */
static void test_fractional_ratio(void) {
   enum {
      SW = 192,
      DW = 128
   };
   uint8_t src[SW];
   for (int x = 0; x < SW; x++) {
      src[x] = (x % 3 == 1) ? 255 : 0;
   }
   uint8_t dst[DW];
   TEST_ASSERT_EQUAL_INT(SUCCESS, music_art_box_scale(src, SW, 1, SW, 1, dst, DW, 1));
   for (int i = 0; i < DW; i++) {
      TEST_ASSERT_EQUAL_UINT8(85, dst[i]);
   }
   /* And vertically: the same column scaled down its height */
   uint8_t dst_v[DW];
   TEST_ASSERT_EQUAL_INT(SUCCESS, music_art_box_scale(src, 1, SW, 1, 1, dst_v, 1, DW));
   for (int i = 0; i < DW; i++) {
      TEST_ASSERT_EQUAL_UINT8(85, dst_v[i]);
   }
}

static void test_bad_arguments(void) {
   uint8_t px[16] = { 0 };
   uint8_t out[16];
   TEST_ASSERT_EQUAL_INT(FAILURE, music_art_box_scale(px, 2, 2, 2, 1, out, 3, 1)); /* larger */
   TEST_ASSERT_EQUAL_INT(FAILURE, music_art_box_scale(px, 2, 2, 1, 1, out, 1, 1)); /* stride */
   TEST_ASSERT_EQUAL_INT(FAILURE, music_art_box_scale(px, 2, 2, 2, 5, out, 1, 1)); /* channels */
   TEST_ASSERT_EQUAL_INT(FAILURE, music_art_box_scale(NULL, 2, 2, 2, 1, out, 1, 1));
}

int main(void) {
   UNITY_BEGIN();
   RUN_TEST(test_fit);
   RUN_TEST(test_uniform);
   RUN_TEST(test_stripes_average);
   RUN_TEST(test_blocks_and_stride);
   RUN_TEST(test_fractional_ratio);
   RUN_TEST(test_bad_arguments);
   return UNITY_END();
}
