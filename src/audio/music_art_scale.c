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
 * Downscaling for album art thumbnails (see music_art_scale.h).
 */

#include "audio/music_art_scale.h"

#include "dawn_error.h"

/* Channels a pixel may have (gray to RGBA) */
#define SCALE_MAX_CHANNELS 4

void music_art_fit(int w, int h, int size, int *out_w, int *out_h) {
   int longest = w > h ? w : h;
   if (longest <= size) {
      *out_w = w;
      *out_h = h;
      return;
   }
   /* Rounded to the nearest pixel, the longest edge exactly size */
   long long ow = ((long long)w * size + longest / 2) / longest;
   long long oh = ((long long)h * size + longest / 2) / longest;
   *out_w = ow < 1 ? 1 : (int)ow;
   *out_h = oh < 1 ? 1 : (int)oh;
}

int music_art_box_scale(const uint8_t *src,
                        int sw,
                        int sh,
                        size_t stride,
                        int n,
                        uint8_t *dst,
                        int dw,
                        int dh) {
   if (!src || !dst || n < 1 || n > SCALE_MAX_CHANNELS || dw < 1 || dh < 1 || dw > sw || dh > sh ||
       stride < (size_t)sw * (size_t)n) {
      return FAILURE;
   }
   /* In units where a source pixel is dw wide and dh tall, output pixel
    * (x, y) covers [x*sw, (x+1)*sw) x [y*sh, (y+1)*sh): each source pixel's
    * overlap with it is a whole number of units, so a pixel the output's edge
    * cuts counts for just its covered part, and the weights of one output
    * pixel total sw*sh exactly */
   unsigned long long area = (unsigned long long)sw * (unsigned long long)sh;
   for (int y = 0; y < dh; y++) {
      long long ya = (long long)y * sh;
      long long yb = ya + sh;
      int sy0 = (int)(ya / dh);
      int sy1 = (int)((yb - 1) / dh); /* last source row it touches */
      for (int x = 0; x < dw; x++) {
         long long xa = (long long)x * sw;
         long long xb = xa + sw;
         int sx0 = (int)(xa / dw);
         int sx1 = (int)((xb - 1) / dw);
         unsigned long long sum[SCALE_MAX_CHANNELS] = { 0 };
         for (int sy = sy0; sy <= sy1; sy++) {
            long long top = (long long)sy * dh;
            long long wy = (yb < top + dh ? yb : top + dh) - (ya > top ? ya : top);
            const uint8_t *p = src + (size_t)sy * stride + (size_t)sx0 * (size_t)n;
            for (int sx = sx0; sx <= sx1; sx++, p += n) {
               long long left = (long long)sx * dw;
               long long wx = (xb < left + dw ? xb : left + dw) - (xa > left ? xa : left);
               unsigned long long w = (unsigned long long)(wx * wy);
               for (int c = 0; c < n; c++) {
                  sum[c] += (unsigned long long)p[c] * w;
               }
            }
         }
         uint8_t *o = dst + ((size_t)y * (size_t)dw + (size_t)x) * (size_t)n;
         for (int c = 0; c < n; c++) {
            o[c] = (uint8_t)((sum[c] + area / 2) / area);
         }
      }
   }
   return SUCCESS;
}
