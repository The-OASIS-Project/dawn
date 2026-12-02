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
 * Image formats by their bytes (see core/image_sniff.h).
 */

#include "core/image_sniff.h"

#include <string.h>

/* Where a BMP file gives its DIB header's size, and the sizes that exist:
 * BITMAPCOREHEADER, BITMAPINFOHEADER, V2, V3, V4, V5 */
#define BMP_DIB_SIZE_OFFSET 14
static const uint32_t k_bmp_dib_sizes[] = { 12, 40, 52, 56, 108, 124 };

/* The formats, each once: its name (image_sniff()'s answer) and MIME type */
enum {
   FMT_JPG,
   FMT_PNG,
   FMT_WEBP,
   FMT_GIF,
   FMT_BMP,
   FMT_COUNT
};
static const struct {
   const char *ext;
   const char *mime;
} k_formats[FMT_COUNT] = {
   [FMT_JPG] = { "jpg", "image/jpeg" },   [FMT_PNG] = { "png", "image/png" },
   [FMT_WEBP] = { "webp", "image/webp" }, [FMT_GIF] = { "gif", "image/gif" },
   [FMT_BMP] = { "bmp", "image/bmp" },
};

/* Each format's signature: JPEG's SOI marker and first marker's FF; PNG's 8-byte
 * header; WebP's "RIFF", a 4-byte size, then "WEBP"; GIF's version string */
const char *image_sniff(const uint8_t *data, size_t size) {
   if (!data) {
      return NULL;
   }
   if (size >= 3 && data[0] == 0xFF && data[1] == 0xD8 && data[2] == 0xFF) {
      return k_formats[FMT_JPG].ext;
   }
   if (size >= 8 && memcmp(data, "\x89PNG\r\n\x1a\n", 8) == 0) {
      return k_formats[FMT_PNG].ext;
   }
   if (size >= 12 && memcmp(data, "RIFF", 4) == 0 && memcmp(data + 8, "WEBP", 4) == 0) {
      return k_formats[FMT_WEBP].ext;
   }
   if (size >= 6 && (memcmp(data, "GIF87a", 6) == 0 || memcmp(data, "GIF89a", 6) == 0)) {
      return k_formats[FMT_GIF].ext;
   }
   /* "BM" alone is weak: also require a known DIB header size */
   if (size >= BMP_DIB_SIZE_OFFSET + 4 && data[0] == 'B' && data[1] == 'M') {
      const uint8_t *s = data + BMP_DIB_SIZE_OFFSET;
      uint32_t hdr = (uint32_t)s[0] | ((uint32_t)s[1] << 8) | ((uint32_t)s[2] << 16) |
                     ((uint32_t)s[3] << 24);
      for (size_t i = 0; i < sizeof(k_bmp_dib_sizes) / sizeof(k_bmp_dib_sizes[0]); i++) {
         if (hdr == k_bmp_dib_sizes[i]) {
            return k_formats[FMT_BMP].ext;
         }
      }
   }
   return NULL;
}

const char *image_ext_mime(const char *ext) {
   for (size_t i = 0; ext && i < FMT_COUNT; i++) {
      if (strcmp(ext, k_formats[i].ext) == 0) {
         return k_formats[i].mime;
      }
   }
   return NULL;
}
