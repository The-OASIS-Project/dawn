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
 * Album art cache: images named by a hash of their bytes, so a cover embedded
 * in every track of an album is stored once and a name never changes meaning.
 * Filled by the music scanner (on its thread); read by whatever serves art.
 */

#ifndef MUSIC_ART_H
#define MUSIC_ART_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Hex characters of an art name's hash (128 bits) */
#define MUSIC_ART_HASH_HEX 32

/** An art name, "<hash>.<ext>", with its NUL */
#define MUSIC_ART_NAME_MAX 40

/** Thumbnail sizes, in pixels on the longest edge (served with ?size=).  The
 *  list of them is music_art_thumb_sizes (music_art.c); a new size is a
 *  constant, an entry there, MUSIC_ART_THUMB_MAX if it is the largest, and a
 *  feature flag music_art_size_<n> (clients ask only for sizes advertised). */
#define MUSIC_ART_THUMB_SMALL 64
#define MUSIC_ART_THUMB_LARGE 128
#define MUSIC_ART_THUMB_XLARGE 256
/** The largest size: every cover is decoded to at least this, so raising it
 *  raises every cover's decode cost (a 1000 px JPEG decodes at 250 for 128,
 *  500 for 256, whole for 512) */
#define MUSIC_ART_THUMB_MAX MUSIC_ART_THUMB_XLARGE
/** How many sizes there are */
#define MUSIC_ART_THUMB_COUNT 3

/** The thumbnail sizes, smallest first */
extern const int music_art_thumb_sizes[MUSIC_ART_THUMB_COUNT];

/** music_art_from_folder(): the folder has no cover */
#define MUSIC_ART_NONE 2

/** music_art_store(): the bytes can't be art (not an image, too big) or no
 *  cache is set; trying again won't change that, unlike a FAILURE to write */
#define MUSIC_ART_SKIPPED 3

/**
 * @brief Set the cache directory (created on the first store)
 *
 * Called once at startup, before the scanner runs.
 *
 * @return SUCCESS, or FAILURE if @p dir is empty or too long
 */
int music_art_init(const char *dir);

/**
 * @brief Whether @p name is an art name: 32 lower-case hex digits, a dot and a
 *        format image_sniff() returns, with nothing after
 */
bool music_art_name_valid(const char *name);

/**
 * @brief The cache file of an art name (whether or not it exists)
 *
 * @param name An art name (checked with music_art_name_valid())
 * @param out Its path
 * @param out_size Size of @p out
 * @return SUCCESS, or FAILURE for a name that isn't an art name, no cache set,
 *         or a path that doesn't fit
 */
int music_art_path(const char *name, char *out, size_t out_size);

/**
 * @brief Whether an art name's file is in the cache
 *
 * @param name An art name
 * @return SUCCESS (there), MUSIC_ART_NONE (gone: the cache or the file was
 *         removed), or FAILURE (can't tell: a bad name, no cache set, an I/O error)
 */
int music_art_check(const char *name);

/**
 * @brief Store an image in the cache (once per distinct image)
 *
 * @param data The image bytes
 * @param size Their length
 * @param name Its art name on SUCCESS
 * @return SUCCESS, MUSIC_ART_SKIPPED if the bytes aren't an image or are over
 *         AUDIO_PICTURE_MAX_BYTES or no cache is set, or FAILURE if they can't
 *         be written
 */
int music_art_store(const uint8_t *data, size_t size, char name[MUSIC_ART_NAME_MAX]);

/**
 * @brief Store an image file (a cover in a folder, a downloaded one)
 *
 * Only a regular file of at most AUDIO_PICTURE_MAX_BYTES is read; a link isn't
 * followed.
 *
 * @param path The file
 * @param name Its art name on SUCCESS
 * @return As music_art_store(); a file that is gone or a link is
 *         MUSIC_ART_SKIPPED, and one that can't be read now (permissions, a
 *         disk hiccup) FAILURE, so its folder is tried again
 */
int music_art_store_file(const char *path, char name[MUSIC_ART_NAME_MAX]);

/**
 * @brief Whether a file name is one music_art_from_folder() would take as a cover
 */
bool music_art_is_cover_name(const char *fname);

/**
 * @brief Store a folder's cover image, found by its file name
 *
 * In this order, names compared ignoring case, ties by name: cover.*, front.*,
 * folder.*, album.*, poster.*, a name containing "cover" or "front" (but not
 * "back"), AlbumArt_*_Large.*, AlbumArtSmall.*; extensions jpg, jpeg, png,
 * webp, gif, bmp.  No other image counts.  A name that turns out not to be an
 * image (or is a link, or too big) is passed over for the next.
 *
 * @param folder The folder's path
 * @param name Its art name on SUCCESS
 * @return SUCCESS, MUSIC_ART_NONE, or FAILURE if the folder can't be read or
 *         its cover can't be written
 */
int music_art_from_folder(const char *folder, char name[MUSIC_ART_NAME_MAX]);

/**
 * @brief Read a cached cover whole (at most AUDIO_PICTURE_MAX_BYTES)
 *
 * @param name The cover's art name
 * @param data_out Its bytes, malloc'd (free() them); NULL unless SUCCESS
 * @param len_out Their length
 * @return SUCCESS, MUSIC_ART_SKIPPED (not a regular file, empty or too large),
 *         or FAILURE (a bad name, or it can't be read now)
 */
int music_art_read(const char *name, uint8_t **data_out, size_t *len_out);

/**
 * @brief Remove cached images no track names, with their thumbnails (and any
 *        half-written file)
 *
 * Call on the thread that stores art, with no store in progress.
 *
 * @param in_use Art names still used, sorted with strcmp
 * @param count How many
 * @param removed_out Files removed (may be NULL)
 * @return SUCCESS, or FAILURE if the cache can't be read
 */
int music_art_sweep(const char *const *in_use, size_t count, int *removed_out);

/**
 * @brief Whether @p size is a thumbnail size (MUSIC_ART_THUMB_SMALL, _LARGE or
 *        _XLARGE)
 *
 * @param size A size in pixels
 */
bool music_art_thumb_size_ok(int size);

/**
 * @brief Whether a cover gets thumbnails: JPEG and PNG do.  Others (WebP, which
 *        MuPDF can't read; GIF and BMP, rare as covers and decoded by MuPDF's
 *        own older loaders) are served whole, and so is every cover in a build
 *        without MuPDF or libjpeg (no HAVE_ART_THUMBS).
 *
 * @param name The cover's art name
 */
bool music_art_has_thumbs(const char *name);

/**
 * @brief A cover's thumbnail path: "<cache>/<xx>/<hash>.t<size>.<ext>"
 *
 * @param name The cover's art name
 * @param size A thumbnail size
 * @param ext "jpg" (an opaque cover's) or "png" (one with transparency)
 * @param out The path
 * @param out_size Its buffer's size
 * @return SUCCESS, or FAILURE for a bad name, size or format, or no cache
 */
int music_art_thumb_path(const char *name, int size, const char *ext, char *out, size_t out_size);

/**
 * @brief The cover's thumbnail of @p size that exists, if one does
 *
 * @param name The cover's art name
 * @param size A thumbnail size
 * @param out Its path
 * @param out_size Its buffer's size
 * @param ext_out Its format ("jpg" or "png"; may be NULL)
 * @return SUCCESS, MUSIC_ART_NONE when there is none, or FAILURE for a bad name
 *         or size
 */
int music_art_thumb_find(const char *name,
                         int size,
                         char *out,
                         size_t out_size,
                         const char **ext_out);

/**
 * @brief Store a cover's thumbnail (written whole before it gets its name)
 *
 * Call on the thread that stores art.  A thumbnail already there is kept: one
 * is made the same way from the same cover, so a change to how thumbnails are
 * made must change their names.
 *
 * @param name The cover's art name
 * @param size A thumbnail size
 * @param ext Its format: "jpg" or "png"
 * @param data The thumbnail
 * @param len Its length
 * @return SUCCESS or FAILURE (logged)
 */
int music_art_store_thumb(const char *name,
                          int size,
                          const char *ext,
                          const uint8_t *data,
                          size_t len);

/**
 * @brief Call @p fn with each cover in the cache (not thumbnails), in no order
 *
 * @param fn Called with the art name; a return other than SUCCESS stops the walk
 * @param ctx Passed to @p fn
 * @return SUCCESS, or FAILURE if the cache can't be read
 */
int music_art_each(int (*fn)(const char *name, void *ctx), void *ctx);

#ifdef __cplusplus
}
#endif

#endif /* MUSIC_ART_H */
