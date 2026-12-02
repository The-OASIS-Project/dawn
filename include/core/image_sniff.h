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
 * Image formats by their bytes: which of the formats DAWN stores some bytes
 * are (their signature, never their name or a declared type), and each
 * format's MIME type.  Nothing here decodes an image.
 */

#ifndef IMAGE_SNIFF_H
#define IMAGE_SNIFF_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief The image format of some bytes, by their signature
 *
 * @param data The bytes (may be NULL)
 * @param size Their length
 * @return "jpg", "png", "webp", "gif" or "bmp", or NULL if they're none of these
 */
const char *image_sniff(const uint8_t *data, size_t size);

/**
 * @brief The MIME type of a format image_sniff() returns
 *
 * @param ext A format name as image_sniff() returns it (may be NULL)
 * @return "image/jpeg" and so on, or NULL for any other string
 */
const char *image_ext_mime(const char *ext);

#ifdef __cplusplus
}
#endif

#endif /* IMAGE_SNIFF_H */
