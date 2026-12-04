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
 * Album art thumbnails: each cover in the cache at each thumbnail size
 * (MUSIC_ART_THUMB_SMALL, _LARGE, _XLARGE), made by the music scanner after its
 * sweep.  A cover that has some sizes gets the rest; those it has are kept.
 */

#ifndef MUSIC_ART_THUMB_H
#define MUSIC_ART_THUMB_H

#include <stdatomic.h>

/** The largest cover decoded, per side, checked before any decoding (MuPDF's
 *  allocations are capped too: a smaller image can still be large) */
#define MUSIC_ART_THUMB_MAX_SIDE 8192

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Make the thumbnails each cover in the cache lacks
 *
 * Decodes the covers music_art_has_thumbs() accepts, JPEG and PNG (MuPDF),
 * never one larger per side than MUSIC_ART_THUMB_MAX_SIDE, and writes each
 * size as a JPEG, or a PNG where the cover has transparency.  Another format,
 * a JPEG that EXIF says to rotate, or a cover that fails to decode gets none,
 * and the route serves the full cover for it.  A cover that fails to decode
 * isn't tried again until the daemon restarts; one that can't be read or
 * written is tried again next cycle.  Call on the scanner thread, after the sweep (the cache then
 * holds only covers in use).  Built without MuPDF or libjpeg, does nothing.
 *
 * @param stopping Checked before each cover: set, the pass stops (NULL: never)
 * @return SUCCESS, or FAILURE if the cache can't be read or MuPDF can't start
 */
int music_art_thumbs_make(const atomic_bool *stopping);

#ifdef __cplusplus
}
#endif

#endif /* MUSIC_ART_THUMB_H */
