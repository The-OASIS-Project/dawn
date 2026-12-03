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
 * Downscaling for album art thumbnails: the size a cover gets, and an
 * area-average (box) filter over 8-bit pixels.  Pure functions.
 */

#ifndef MUSIC_ART_SCALE_H
#define MUSIC_ART_SCALE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief The size of a @p w x @p h image fitted to @p size on its longest edge,
 *        aspect kept, never enlarged (each side at least 1)
 *
 * @param w Source width (> 0)
 * @param h Source height (> 0)
 * @param size The longest edge wanted (> 0)
 * @param out_w Fitted width
 * @param out_h Fitted height
 */
void music_art_fit(int w, int h, int size, int *out_w, int *out_h);

/**
 * @brief Downscale by averaging each output pixel's area of the source
 *
 * Each output pixel is the exact area-weighted mean of the source it covers,
 * a source pixel its edge cuts counting for just the covered part, so detail
 * finer than the output (text, stripes, halftone) averages out instead of
 * aliasing, at any ratio.
 * @p dw and @p dh must not exceed @p sw and @p sh.
 *
 * @param src Source pixels, @p n bytes each
 * @param sw Source width
 * @param sh Source height
 * @param stride Bytes from one source row to the next
 * @param n Bytes (channels) per pixel, 1 to 4
 * @param dst Output, @p dw * @p dh * @p n bytes, rows packed
 * @param dw Output width
 * @param dh Output height
 * @return SUCCESS, or FAILURE for arguments out of range
 */
int music_art_box_scale(const uint8_t *src,
                        int sw,
                        int sh,
                        size_t stride,
                        int n,
                        uint8_t *dst,
                        int dw,
                        int dh);

#ifdef __cplusplus
}
#endif

#endif /* MUSIC_ART_SCALE_H */
