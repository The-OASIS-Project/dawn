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
 * Album art cache: <dir>/<first two hex>/<hash>.<ext>, with each cover's
 * thumbnails beside it as <hash>.t<size>.<jpg|png>.  Images are checked by
 * their signature only; nothing here decodes one (music_art_thumb.c does).
 */

#define _GNU_SOURCE /* strcasestr */
#include "audio/music_art.h"

#include <ctype.h>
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
#include "core/image_sniff.h"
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

/* Whether @p s starts with an art name's hash: MUSIC_ART_HASH_HEX lower-case
 * hex digits (stops at the first other byte, so a short string is safe) */
static bool hash_hex_ok(const char *s) {
   for (int i = 0; i < MUSIC_ART_HASH_HEX; i++) {
      char c = s[i];
      if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
         return false;
      }
   }
   return true;
}

bool music_art_name_valid(const char *name) {
   if (!name || !hash_hex_ok(name)) {
      return false;
   }
   if (name[MUSIC_ART_HASH_HEX] != '.') {
      return false;
   }
   return image_ext_mime(name + MUSIC_ART_HASH_HEX + 1) != NULL;
}

int music_art_path(const char *name, char *out, size_t out_size) {
   if (!music_art_name_valid(name) || !s_dir[0] || !out ||
       (size_t)snprintf(out, out_size, "%s/%.*s/%s", s_dir, ART_SUBDIR_CHARS, name, name) >=
           out_size) {
      return FAILURE;
   }
   return SUCCESS;
}

int music_art_check(const char *name) {
   char path[ART_PATH_MAX];
   struct stat st;
   if (music_art_path(name, path, sizeof(path)) != SUCCESS) {
      return FAILURE;
   }
   if (stat(path, &st) == 0) {
      return S_ISREG(st.st_mode) ? SUCCESS : FAILURE;
   }
   return errno == ENOENT ? MUSIC_ART_NONE : FAILURE;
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

/* Write @p data as @p final (named @p base) in the subfolder of the hash
 * @p hex, unless a file of that name is there.  A cover's name is its bytes'
 * hash, so one there holds these bytes; a thumbnail's is its cover's hash and
 * size, so one there was made from the same cover (how thumbnails are made
 * mustn't change without changing their names).  The scanner thread is the
 * only writer: the leftover-temp unlink below would remove another writer's. */
static int put_file(const char *hex,
                    const char *base,
                    const char *final,
                    const uint8_t *data,
                    size_t size) {
   char sub[ART_PATH_MAX];
   char tmp[ART_PATH_MAX];
   snprintf(sub, sizeof(sub), "%s/%.*s", s_dir, ART_SUBDIR_CHARS, hex);
   snprintf(tmp, sizeof(tmp), "%s/%.*s/" ART_TMP_PREFIX "%s", s_dir, ART_SUBDIR_CHARS, hex, base);

   int fd = open(final, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
   if (fd >= 0) {
      close(fd);
      return SUCCESS;
   }
   if (ensure_dir(s_dir) != SUCCESS || ensure_dir(sub) != SUCCESS) {
      return FAILURE;
   }
   unlink(tmp); /* one left by a crash */
   fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, ART_FILE_MODE);
   if (fd < 0) {
      OLOG_WARNING("Album art: can't write %s: %s", tmp, strerror(errno));
      return FAILURE;
   }
   /* On disk before it gets its name: a power cut must not leave an empty
    * file under a name that is served as these bytes for good */
   int rc = write_all(fd, data, size);
   if (rc == SUCCESS && fsync(fd) != 0) {
      rc = FAILURE;
   }
   if (close(fd) != 0) {
      rc = FAILURE;
   }
   /* Put in place only where nothing is (link() never replaces a file); one
    * already there holds the same bytes */
   if (rc == SUCCESS && link(tmp, final) != 0 && errno != EEXIST) {
      rc = FAILURE;
   }
   if (rc != SUCCESS) {
      OLOG_WARNING("Album art: can't store %s: %s", final, strerror(errno));
   }
   unlink(tmp);
   return rc;
}

int music_art_store(const uint8_t *data, size_t size, char name[MUSIC_ART_NAME_MAX]) {
   name[0] = '\0';
   const char *ext = image_sniff(data, size);
   if (!ext || size > AUDIO_PICTURE_MAX_BYTES || !s_dir[0]) {
      return MUSIC_ART_SKIPPED;
   }
   unsigned char hash[ART_HASH_BYTES];
   char hex[MUSIC_ART_HASH_HEX + 1];
   crypto_generichash(hash, sizeof(hash), data, size, NULL, 0);
   sodium_bin2hex(hex, sizeof(hex), hash, sizeof(hash));

   char base[MUSIC_ART_NAME_MAX];
   char final[ART_PATH_MAX];
   snprintf(base, sizeof(base), "%s.%s", hex, ext);
   snprintf(final, sizeof(final), "%s/%.*s/%s", s_dir, ART_SUBDIR_CHARS, hex, base);
   if (put_file(hex, base, final, data, size) != SUCCESS) {
      return FAILURE;
   }
   snprintf(name, MUSIC_ART_NAME_MAX, "%s", base);
   return SUCCESS;
}

/* A file name's place in the cover order (lower is better); false if it isn't one */
static bool cover_rank(const char *fname, int *rank_out) {
   const char *dot = strrchr(fname, '.');
   if (!dot || dot == fname) {
      return false;
   }
   const char *ext = dot + 1;
   /* A known image extension, any case ("Cover.JPG", "folder.jpeg") */
   char lower[sizeof("webp")];
   size_t el = strlen(ext);
   if (el >= sizeof(lower)) {
      return false;
   }
   for (size_t i = 0; i <= el; i++) {
      lower[i] = (char)tolower((unsigned char)ext[i]);
   }
   if (strcmp(lower, "jpeg") != 0 && !image_ext_mime(lower)) {
      return false;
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
   /* (No image extension holds these words, so the whole name can be searched) */
   if ((strcasestr(fname, "cover") || strcasestr(fname, "front")) && !strcasestr(fname, "back")) {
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

/* Read all of @p fd, a regular non-empty file of at most AUDIO_PICTURE_MAX_BYTES,
 * into a malloc'd buffer: SUCCESS, MUSIC_ART_SKIPPED (not such a file), or
 * FAILURE (it couldn't be read now) */
static int read_fd_capped(int fd, uint8_t **out, size_t *len_out) {
   struct stat st;
   *out = NULL;
   *len_out = 0;
   if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
       (uint64_t)st.st_size > AUDIO_PICTURE_MAX_BYTES) {
      return MUSIC_ART_SKIPPED;
   }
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
   if (!buf || got != size) {
      free(buf);
      return FAILURE;
   }
   *out = buf;
   *len_out = size;
   return SUCCESS;
}

int music_art_read(const char *name, uint8_t **data_out, size_t *len_out) {
   char path[ART_PATH_MAX];
   *data_out = NULL;
   *len_out = 0;
   if (music_art_path(name, path, sizeof(path)) != SUCCESS) {
      return FAILURE;
   }
   int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
   if (fd < 0) {
      return FAILURE;
   }
   int rc = read_fd_capped(fd, data_out, len_out);
   close(fd);
   return rc;
}

int music_art_store_file(const char *path, char name[MUSIC_ART_NAME_MAX]) {
   int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
   if (fd < 0) {
      /* Gone or a link: never a cover.  Not readable (EACCES) is tried again:
       * fixing its permissions changes neither its size nor its mtime */
      if (errno == ENOENT || errno == ELOOP) {
         return MUSIC_ART_SKIPPED;
      }
      OLOG_WARNING("Album art: can't read %s (%s); trying again next scan", path, strerror(errno));
      return FAILURE;
   }
   uint8_t *buf = NULL;
   size_t size = 0;
   int rc = read_fd_capped(fd, &buf, &size);
   close(fd);
   if (rc == SUCCESS) {
      rc = music_art_store(buf, size, name);
   }
   free(buf);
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
      int rc = music_art_store_file(path, name);
      if (rc != MUSIC_ART_SKIPPED) {
         return rc;
      }
      OLOG_DEBUG("Album art: %s isn't a usable image", path);
   }
   return MUSIC_ART_NONE;
}

/* The formats a thumbnail is written in, in the order a lookup tries them */
static const char *const k_thumb_exts[] = { "jpg", "png" };
#define THUMB_EXT_COUNT (sizeof(k_thumb_exts) / sizeof(k_thumb_exts[0]))

static bool thumb_ext_ok(const char *ext) {
   for (size_t i = 0; ext && i < THUMB_EXT_COUNT; i++) {
      if (strcmp(ext, k_thumb_exts[i]) == 0) {
         return true;
      }
   }
   return false;
}

/* Whether @p fname is a thumbnail ("<hash>.t<size>.<jpg|png>") */
static bool is_thumb_name(const char *fname) {
   if (!hash_hex_ok(fname)) {
      return false;
   }
   const char *rest = fname + MUSIC_ART_HASH_HEX;
   char *end = NULL;
   if (rest[0] != '.' || rest[1] != 't' || !isdigit((unsigned char)rest[2])) {
      return false;
   }
   long size = strtol(rest + 2, &end, 10);
   return music_art_thumb_size_ok((int)size) && end[0] == '.' && thumb_ext_ok(end + 1);
}

/* A thumbnail's hash against an art name's (names sort by hash first) */
static int hash_cmp(const void *a, const void *b) {
   return strncmp(*(const char *const *)a, *(const char *const *)b, MUSIC_ART_HASH_HEX);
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
      int dfd = dir ? dirfd(dir) : -1;
      if (dfd < 0) {
         if (dir) {
            closedir(dir);
         }
         continue;
      }
      struct dirent *e;
      while ((e = readdir(dir)) != NULL) {
         bool tmp = strncmp(e->d_name, ART_TMP_PREFIX, sizeof(ART_TMP_PREFIX) - 1) == 0;
         if (!tmp) {
            const char *key = e->d_name;
            bool thumb = is_thumb_name(key);
            if (!thumb && !music_art_name_valid(key)) {
               continue; /* not ours */
            }
            if (count &&
                bsearch(&key, in_use, count, sizeof(in_use[0]), thumb ? hash_cmp : name_cmp)) {
               continue; /* still used (a thumbnail: its cover) */
            }
         }
         if (unlinkat(dfd, e->d_name, 0) == 0) {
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

const int music_art_thumb_sizes[MUSIC_ART_THUMB_COUNT] = { MUSIC_ART_THUMB_SMALL,
                                                           MUSIC_ART_THUMB_LARGE,
                                                           MUSIC_ART_THUMB_XLARGE };

bool music_art_thumb_size_ok(int size) {
   for (int i = 0; i < MUSIC_ART_THUMB_COUNT; i++) {
      if (size == music_art_thumb_sizes[i]) {
         return true;
      }
   }
   return false;
}

bool music_art_has_thumbs(const char *name) {
#ifdef HAVE_ART_THUMBS
   return music_art_name_valid(name) && thumb_ext_ok(strrchr(name, '.') + 1);
#else
   (void)name;
   return false; /* built without MuPDF or libjpeg: never made */
#endif
}

int music_art_thumb_path(const char *name, int size, const char *ext, char *out, size_t out_size) {
   if (!music_art_name_valid(name) || !music_art_thumb_size_ok(size) || !thumb_ext_ok(ext) ||
       !s_dir[0] || !out ||
       (size_t)snprintf(out, out_size, "%s/%.*s/%.*s.t%d.%s", s_dir, ART_SUBDIR_CHARS, name,
                        MUSIC_ART_HASH_HEX, name, size, ext) >= out_size) {
      return FAILURE;
   }
   return SUCCESS;
}

int music_art_thumb_find(const char *name,
                         int size,
                         char *out,
                         size_t out_size,
                         const char **ext_out) {
   for (size_t i = 0; i < THUMB_EXT_COUNT; i++) {
      struct stat st;
      if (music_art_thumb_path(name, size, k_thumb_exts[i], out, out_size) != SUCCESS) {
         return FAILURE;
      }
      if (stat(out, &st) == 0 && S_ISREG(st.st_mode)) {
         if (ext_out) {
            *ext_out = k_thumb_exts[i];
         }
         return SUCCESS;
      }
   }
   return MUSIC_ART_NONE;
}

int music_art_store_thumb(const char *name,
                          int size,
                          const char *ext,
                          const uint8_t *data,
                          size_t len) {
   char final[ART_PATH_MAX];
   if (!data || len == 0 ||
       music_art_thumb_path(name, size, ext, final, sizeof(final)) != SUCCESS) {
      return FAILURE;
   }
   return put_file(name, strrchr(final, '/') + 1, final, data, len);
}

int music_art_each(int (*fn)(const char *name, void *ctx), void *ctx) {
   if (!s_dir[0] || !fn) {
      return FAILURE;
   }
   DIR *top = opendir(s_dir);
   if (!top) {
      return errno == ENOENT ? SUCCESS : FAILURE;
   }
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
      bool more = true;
      while (more && (e = readdir(dir)) != NULL) {
         if (music_art_name_valid(e->d_name)) {
            more = fn(e->d_name, ctx) == SUCCESS;
         }
      }
      closedir(dir);
      if (!more) {
         break;
      }
   }
   closedir(top);
   return SUCCESS;
}
