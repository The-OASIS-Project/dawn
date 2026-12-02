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
 * Album art cache: <dir>/<first two hex>/<hash>.<ext>.  Images are checked by
 * their signature only; nothing here decodes one.
 */

#include "audio/music_art.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <sodium.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "audio/audio_decoder.h"
#include "dawn_error.h"
#include "logging.h"

/* Bytes of hash in an art name */
#define ART_HASH_BYTES (MUSIC_ART_HASH_HEX / 2)
/* Characters of the hash naming its subfolder */
#define ART_SUBDIR_CHARS 2
/* A folder's cover candidates tried, best first; more are rare */
#define ART_FOLDER_CANDIDATES 8
/* Prefix of a file being written */
#define ART_TMP_PREFIX ".tmp-"
/* Permissions of the cache's folders and files: DAWN's own data */
#define ART_DIR_MODE 0750
#define ART_FILE_MODE 0640
/* The cache directory's longest path */
#define ART_DIR_MAX (PATH_MAX / 2)
/* A path in the cache: <dir>/<sub>/<name or temp name> */
#define ART_PATH_MAX (ART_DIR_MAX + MUSIC_ART_NAME_MAX + 16)

static char s_dir[ART_DIR_MAX];

int music_art_init(const char *dir) {
   if (!dir || !dir[0] || strlen(dir) >= sizeof(s_dir)) {
      return FAILURE;
   }
   snprintf(s_dir, sizeof(s_dir), "%s", dir);
   return SUCCESS;
}

/* Where a BMP file gives its DIB header's size, and the sizes that exist:
 * BITMAPCOREHEADER, BITMAPINFOHEADER, V2, V3, V4, V5 */
#define BMP_DIB_SIZE_OFFSET 14
static const uint32_t k_bmp_dib_sizes[] = { 12, 40, 52, 56, 108, 124 };

const char *music_art_sniff(const uint8_t *data, size_t size) {
   const uint8_t *d = data;
   size_t n = size;
   if (!d) {
      return NULL;
   }
   if (n >= 3 && d[0] == 0xFF && d[1] == 0xD8 && d[2] == 0xFF) {
      return "jpg";
   }
   if (n >= 8 && memcmp(d, "\x89PNG\r\n\x1a\n", 8) == 0) {
      return "png";
   }
   if (n >= 12 && memcmp(d, "RIFF", 4) == 0 && memcmp(d + 8, "WEBP", 4) == 0) {
      return "webp";
   }
   if (n >= 6 && (memcmp(d, "GIF87a", 6) == 0 || memcmp(d, "GIF89a", 6) == 0)) {
      return "gif";
   }
   /* "BM" alone is weak: also require a known DIB header size */
   if (n >= BMP_DIB_SIZE_OFFSET + 4 && d[0] == 'B' && d[1] == 'M') {
      const uint8_t *s = d + BMP_DIB_SIZE_OFFSET;
      uint32_t hdr = (uint32_t)s[0] | ((uint32_t)s[1] << 8) | ((uint32_t)s[2] << 16) |
                     ((uint32_t)s[3] << 24);
      for (size_t i = 0; i < sizeof(k_bmp_dib_sizes) / sizeof(k_bmp_dib_sizes[0]); i++) {
         if (hdr == k_bmp_dib_sizes[i]) {
            return "bmp";
         }
      }
   }
   return NULL;
}

static const char *const k_exts[] = { "jpg", "png", "webp", "gif", "bmp" };

bool music_art_name_valid(const char *name) {
   if (!name) {
      return false;
   }
   for (int i = 0; i < MUSIC_ART_HASH_HEX; i++) {
      char c = name[i];
      if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
         return false;
      }
   }
   if (name[MUSIC_ART_HASH_HEX] != '.') {
      return false;
   }
   const char *ext = name + MUSIC_ART_HASH_HEX + 1;
   for (size_t i = 0; i < sizeof(k_exts) / sizeof(k_exts[0]); i++) {
      if (strcmp(ext, k_exts[i]) == 0) {
         return true;
      }
   }
   return false;
}

/* mkdir that's fine when it exists */
static int ensure_dir(const char *path) {
   if (mkdir(path, ART_DIR_MODE) == 0 || errno == EEXIST) {
      return SUCCESS;
   }
   OLOG_WARNING("Album art: can't create %s: %s", path, strerror(errno));
   return FAILURE;
}

static int write_all(int fd, const uint8_t *data, size_t size) {
   while (size > 0) {
      ssize_t w = write(fd, data, size);
      if (w < 0) {
         if (errno == EINTR) {
            continue;
         }
         return FAILURE;
      }
      data += w;
      size -= (size_t)w;
   }
   return SUCCESS;
}

int music_art_store(const uint8_t *data, size_t size, char name[MUSIC_ART_NAME_MAX]) {
   name[0] = '\0';
   const char *ext = music_art_sniff(data, size);
   if (!ext || size > AUDIO_PICTURE_MAX_BYTES || !s_dir[0]) {
      return MUSIC_ART_SKIPPED;
   }
   unsigned char hash[ART_HASH_BYTES];
   char hex[MUSIC_ART_HASH_HEX + 1];
   crypto_generichash(hash, sizeof(hash), data, size, NULL, 0);
   sodium_bin2hex(hex, sizeof(hex), hash, sizeof(hash));

   char sub[ART_PATH_MAX];
   char final[ART_PATH_MAX];
   char tmp[ART_PATH_MAX];
   snprintf(sub, sizeof(sub), "%s/%.*s", s_dir, ART_SUBDIR_CHARS, hex);
   snprintf(final, sizeof(final), "%s/%.*s/%s.%s", s_dir, ART_SUBDIR_CHARS, hex, hex, ext);
   snprintf(tmp, sizeof(tmp), "%s/%.*s/" ART_TMP_PREFIX "%s", s_dir, ART_SUBDIR_CHARS, hex, hex);

   if (access(final, F_OK) != 0) {
      if (ensure_dir(s_dir) != SUCCESS || ensure_dir(sub) != SUCCESS) {
         return FAILURE;
      }
      int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, ART_FILE_MODE);
      if (fd < 0) {
         OLOG_WARNING("Album art: can't write %s: %s", tmp, strerror(errno));
         return FAILURE;
      }
      int rc = write_all(fd, data, size);
      if (close(fd) != 0) {
         rc = FAILURE;
      }
      if (rc != SUCCESS || rename(tmp, final) != 0) {
         OLOG_WARNING("Album art: can't store %s: %s", final, strerror(errno));
         unlink(tmp);
         return FAILURE;
      }
   }
   snprintf(name, MUSIC_ART_NAME_MAX, "%s.%s", hex, ext);
   return SUCCESS;
}

/* Whether the stem (len bytes) contains word, ignoring case */
static bool stem_has(const char *stem, size_t len, const char *word) {
   size_t wl = strlen(word);
   for (size_t i = 0; i + wl <= len; i++) {
      if (strncasecmp(stem + i, word, wl) == 0) {
         return true;
      }
   }
   return false;
}

/* A file name's place in the cover order (lower is better); false if it isn't one */
static bool cover_rank(const char *fname, int *rank_out) {
   const char *dot = strrchr(fname, '.');
   if (!dot || dot == fname) {
      return false;
   }
   const char *ext = dot + 1;
   if (strcasecmp(ext, "jpeg") != 0) {
      bool known = false;
      for (size_t i = 0; i < sizeof(k_exts) / sizeof(k_exts[0]) && !known; i++) {
         known = strcasecmp(ext, k_exts[i]) == 0;
      }
      if (!known) {
         return false;
      }
   }
   size_t len = (size_t)(dot - fname);
   static const char *const exact[] = { "cover", "front", "folder", "album", "poster" };
   for (int i = 0; i < (int)(sizeof(exact) / sizeof(exact[0])); i++) {
      if (len == strlen(exact[i]) && strncasecmp(fname, exact[i], len) == 0) {
         *rank_out = i;
         return true;
      }
   }
   int next = (int)(sizeof(exact) / sizeof(exact[0]));
   if ((stem_has(fname, len, "cover") || stem_has(fname, len, "front")) &&
       !stem_has(fname, len, "back")) {
      *rank_out = next;
      return true;
   }
   /* Windows Media Player's: AlbumArt_{GUID}_Large, then AlbumArtSmall */
   static const char wmp[] = "albumart_";
   static const char large[] = "_large";
   if (len > sizeof(wmp) - 1 + sizeof(large) - 1 && strncasecmp(fname, wmp, sizeof(wmp) - 1) == 0 &&
       strncasecmp(fname + len - (sizeof(large) - 1), large, sizeof(large) - 1) == 0) {
      *rank_out = next + 1;
      return true;
   }
   if (len == sizeof("albumartsmall") - 1 && strncasecmp(fname, "albumartsmall", len) == 0) {
      *rank_out = next + 2;
      return true;
   }
   return false;
}

bool music_art_is_cover_name(const char *fname) {
   int rank = 0;
   return fname && cover_rank(fname, &rank);
}

typedef struct {
   int rank;
   char name[NAME_MAX + 1];
} art_candidate_t;

static int candidate_cmp(const art_candidate_t *a, const art_candidate_t *b) {
   if (a->rank != b->rank) {
      return a->rank - b->rank;
   }
   return strcmp(a->name, b->name);
}

/* Read a regular file of at most the size cap and store it (as
 * music_art_store()).  A file that is gone, a link or not ours to read is
 * MUSIC_ART_SKIPPED; a read that fails (a disk or share hiccup) is FAILURE, so
 * the scan tries the folder again. */
static int store_file(const char *path, char name[MUSIC_ART_NAME_MAX]) {
   int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
   if (fd < 0) {
      return (errno == ENOENT || errno == ELOOP || errno == EACCES) ? MUSIC_ART_SKIPPED : FAILURE;
   }
   struct stat st;
   int rc = MUSIC_ART_SKIPPED;
   if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0 &&
       (uint64_t)st.st_size <= AUDIO_PICTURE_MAX_BYTES) {
      size_t size = (size_t)st.st_size;
      uint8_t *buf = malloc(size);
      size_t got = 0;
      while (buf && got < size) {
         ssize_t r = read(fd, buf + got, size - got);
         if (r < 0 && errno == EINTR) {
            continue;
         }
         if (r <= 0) {
            break;
         }
         got += (size_t)r;
      }
      rc = (buf && got == size) ? music_art_store(buf, size, name) : FAILURE;
      free(buf);
   }
   close(fd);
   return rc;
}

int music_art_from_folder(const char *folder, char name[MUSIC_ART_NAME_MAX]) {
   name[0] = '\0';
   DIR *dir = opendir(folder);
   if (!dir) {
      return errno == ENOENT ? MUSIC_ART_NONE : FAILURE;
   }
   art_candidate_t cand[ART_FOLDER_CANDIDATES];
   int count = 0;
   struct dirent *e;
   while ((e = readdir(dir)) != NULL) {
      int rank = 0;
      if (!cover_rank(e->d_name, &rank)) {
         continue;
      }
      art_candidate_t c = { .rank = rank };
      snprintf(c.name, sizeof(c.name), "%s", e->d_name);
      /* Insert in order; past the cap, the worst falls off */
      int at = count;
      while (at > 0 && candidate_cmp(&c, &cand[at - 1]) < 0) {
         at--;
      }
      if (at >= ART_FOLDER_CANDIDATES) {
         continue;
      }
      int last = count < ART_FOLDER_CANDIDATES ? count : ART_FOLDER_CANDIDATES - 1;
      memmove(&cand[at + 1], &cand[at], (size_t)(last - at) * sizeof(cand[0]));
      cand[at] = c;
      if (count < ART_FOLDER_CANDIDATES) {
         count++;
      }
   }
   closedir(dir);

   for (int i = 0; i < count; i++) {
      char path[PATH_MAX + NAME_MAX + 2];
      if (snprintf(path, sizeof(path), "%s/%s", folder, cand[i].name) >= PATH_MAX) {
         continue;
      }
      int rc = store_file(path, name);
      if (rc != MUSIC_ART_SKIPPED) {
         return rc;
      }
      OLOG_DEBUG("Album art: %s isn't a usable image", path);
   }
   return MUSIC_ART_NONE;
}

static int name_cmp(const void *a, const void *b) {
   return strcmp(*(const char *const *)a, *(const char *const *)b);
}

int music_art_sweep(const char *const *in_use, size_t count, int *removed_out) {
   if (removed_out) {
      *removed_out = 0;
   }
   if (!s_dir[0]) {
      return FAILURE;
   }
   DIR *top = opendir(s_dir);
   if (!top) {
      return errno == ENOENT ? SUCCESS : FAILURE;
   }
   int removed = 0;
   struct dirent *sd;
   while ((sd = readdir(top)) != NULL) {
      if (strlen(sd->d_name) != ART_SUBDIR_CHARS || sd->d_name[0] == '.') {
         continue;
      }
      char sub[ART_PATH_MAX];
      snprintf(sub, sizeof(sub), "%s/%.*s", s_dir, ART_SUBDIR_CHARS, sd->d_name);
      DIR *dir = opendir(sub);
      if (!dir) {
         continue;
      }
      struct dirent *e;
      while ((e = readdir(dir)) != NULL) {
         bool tmp = strncmp(e->d_name, ART_TMP_PREFIX, sizeof(ART_TMP_PREFIX) - 1) == 0;
         if (!tmp) {
            const char *key = e->d_name;
            if (!music_art_name_valid(key) ||
                (count && bsearch(&key, in_use, count, sizeof(in_use[0]), name_cmp))) {
               continue; /* not ours, or still used */
            }
         }
         if (unlinkat(dirfd(dir), e->d_name, 0) == 0) {
            removed++;
         } else {
            OLOG_WARNING("Album art: can't remove %s/%s: %s", sub, e->d_name, strerror(errno));
         }
      }
      closedir(dir);
   }
   closedir(top);
   if (removed_out) {
      *removed_out = removed;
   }
   return SUCCESS;
}
