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
   for (int y = 0; y < dh; y++) {
      /* This output row's source rows: [y0, y1), at least one */
      int y0 = (int)((long long)y * sh / dh);
      int y1 = (int)((long long)(y + 1) * sh / dh);
      for (int x = 0; x < dw; x++) {
         int x0 = (int)((long long)x * sw / dw);
         int x1 = (int)((long long)(x + 1) * sw / dw);
         unsigned long long sum[SCALE_MAX_CHANNELS] = { 0 };
         for (int sy = y0; sy < y1; sy++) {
            const uint8_t *p = src + (size_t)sy * stride + (size_t)x0 * (size_t)n;
            for (int sx = x0; sx < x1; sx++, p += n) {
               for (int c = 0; c < n; c++) {
                  sum[c] += p[c];
               }
            }
         }
         unsigned long long area = (unsigned long long)(y1 - y0) * (unsigned long long)(x1 - x0);
         uint8_t *o = dst + ((size_t)y * (size_t)dw + (size_t)x) * (size_t)n;
         for (int c = 0; c < n; c++) {
            o[c] = (uint8_t)((sum[c] + area / 2) / area);
         }
      }
   }
   return SUCCESS;
}
