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
 * the project author(s).
 *
 * A Replace's saved copy of what the user's memory was: one version 2 file
 * per user under <data_dir>/memory-exports/, written durably before the
 * Replace commits and put in place after (see memory_export.h for the steps
 * and what a stop between them leaves).  Each copy is named only from the
 * user id, never from anything a request sends.
 */

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <json-c/json.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>

#include "config/dawn_config.h"
#include "dawn_error.h"
#include "logging.h"
#include "memory/memory_db_export.h"
#include "memory/memory_db_import.h"
#include "memory/memory_export.h"
#include "memory/memory_import.h"

#define SAVED_PREFIX "saved-u"
#define SAVED_EXT ".json"
#define SAVED_TMP SAVED_EXT ".tmp" /* being written */
#define SAVED_NEW SAVED_EXT ".new" /* written whole, not yet in place */
#define DAY_SECONDS 86400
/* A token byte written as hex: two characters. */
#define HEX_PER_BYTE 2
/* How far into a ".new" its "copy" token is looked for (it is on the first
 * line, after the format, version and time). */
#define TOKEN_HEAD_MAX 256
#define TOKEN_KEY "\"copy\":\""


static bool saved_file(int user_id, const char *ext, char *path, size_t size) {
   char dir[CONFIG_PATH_MAX];
   if (user_id <= 0 || !memory_export_dir(dir, sizeof(dir), false)) {
      return false;
   }
   const int len = snprintf(path, size, "%s/" SAVED_PREFIX "%d%s", dir, user_id, ext);
   return len > 0 && (size_t)len < size;
}

bool memory_export_saved_path(int user_id, char *path, size_t size) {
   return saved_file(user_id, SAVED_EXT, path, size);
}

/* The directory's entries made durable (a rename is in the directory). */
static bool sync_dir(void) {
   char dir[CONFIG_PATH_MAX];
   if (!memory_export_dir(dir, sizeof(dir), false)) {
      return false;
   }
   const int fd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
   if (fd < 0) {
      return false;
   }
   const bool ok = fsync(fd) == 0;
   close(fd);
   return ok;
}

int memory_export_saved_new_token(char out[MEMORY_EXPORT_COPY_TOKEN_LEN + 1]) {
   unsigned char raw[MEMORY_EXPORT_COPY_TOKEN_LEN / HEX_PER_BYTE];
   if (getrandom(raw, sizeof(raw), 0) != (ssize_t)sizeof(raw)) {
      out[0] = '\0';
      return FAILURE;
   }
   for (size_t i = 0; i < sizeof(raw); i++) {
      snprintf(out + HEX_PER_BYTE * i, HEX_PER_BYTE + 1, "%02x", raw[i]); /* with its NUL */
   }
   return SUCCESS;
}

int memory_export_saved_write(int user_id,
                              const memory_export_snapshot_t *snap,
                              const char *token) {
   char dir[CONFIG_PATH_MAX];
   char tmp[CONFIG_PATH_MAX + NAME_MAX];
   char fresh[CONFIG_PATH_MAX + NAME_MAX];
   if (!snap || !token || !token[0] || user_id <= 0 || !memory_export_dir(dir, sizeof(dir), true) ||
       !saved_file(user_id, SAVED_TMP, tmp, sizeof(tmp)) ||
       !saved_file(user_id, SAVED_NEW, fresh, sizeof(fresh))) {
      return FAILURE;
   }
   const int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
   if (fd < 0) {
      OLOG_ERROR("memory_export: can't make user %d's saved copy: %s", user_id, strerror(errno));
      return FAILURE;
   }
   bool ok = memory_export_write_snapshot(snap, MEMORY_EXPORT_JSON, token, fd, NULL) == SUCCESS &&
             fsync(fd) == 0;
   /* Put back reads the copy whole, as any import: one past that can't be. */
   struct stat st;
   const bool too_large = ok && fstat(fd, &st) == 0 &&
                          (unsigned long long)st.st_size > MEMORY_IMPORT_MAX_BYTES;
   ok = close(fd) == 0 && ok && !too_large;
   /* Once renamed, the ".new" is this call's: a failure after that removes
    * it; one before leaves whatever ".new" was there. */
   const bool renamed = ok && rename(tmp, fresh) == 0;
   ok = renamed && sync_dir();
   if (!ok) {
      if (too_large) {
         OLOG_WARNING("memory_export: user %d's memory is too large to keep a copy of", user_id);
      } else {
         OLOG_ERROR("memory_export: writing user %d's saved copy failed: %s", user_id,
                    strerror(errno));
      }
      unlink(tmp);
      if (renamed) {
         unlink(fresh);
      }
      return too_large ? MEMORY_EXPORT_SAVED_TOO_LARGE : FAILURE;
   }
   return SUCCESS;
}

int memory_export_saved_promote(int user_id) {
   char fresh[CONFIG_PATH_MAX + NAME_MAX];
   char path[CONFIG_PATH_MAX + NAME_MAX];
   if (!saved_file(user_id, SAVED_NEW, fresh, sizeof(fresh)) ||
       !saved_file(user_id, SAVED_EXT, path, sizeof(path))) {
      return FAILURE;
   }
   const bool ok = rename(fresh, path) == 0 && sync_dir();
   const int err = errno;
   if (!ok) {
      OLOG_ERROR("memory_export: user %d's saved copy not put in place: %s", user_id,
                 strerror(err));
      return FAILURE;
   }
   /* In place: the mark has done its work (the next start clears it if this
    * doesn't). */
   (void)memory_db_replace_clear_marks(user_id);
   return SUCCESS;
}

void memory_export_saved_discard(int user_id) {
   char path[CONFIG_PATH_MAX + NAME_MAX];
   if (saved_file(user_id, SAVED_NEW, path, sizeof(path))) {
      unlink(path);
   }
   if (saved_file(user_id, SAVED_TMP, path, sizeof(path))) {
      unlink(path);
   }
}

int memory_export_saved_read(int user_id, char **body, size_t *len, time_t *saved_at) {
   *body = NULL;
   *len = 0;
   char path[CONFIG_PATH_MAX + NAME_MAX];
   if (!memory_export_saved_path(user_id, path, sizeof(path))) {
      return MEMORY_EXPORT_SAVED_NONE; /* no directory: never saved */
   }
   const int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
   if (fd < 0) {
      return errno == ENOENT ? MEMORY_EXPORT_SAVED_NONE : FAILURE;
   }
   struct stat st;
   char *buf = NULL;
   bool ok = fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0 &&
             (unsigned long long)st.st_size <= MEMORY_IMPORT_MAX_BYTES &&
             (buf = malloc((size_t)st.st_size + 1)) != NULL;
   size_t at = 0;
   while (ok && at < (size_t)st.st_size) {
      const ssize_t n = read(fd, buf + at, (size_t)st.st_size - at);
      if (n < 0 && errno == EINTR) {
         continue;
      }
      ok = n > 0;
      at += ok ? (size_t)n : 0;
   }
   close(fd);
   if (!ok) {
      OLOG_ERROR("memory_export: user %d's saved copy couldn't be read", user_id);
      free(buf);
      return FAILURE;
   }
   buf[at] = '\0';
   *body = buf;
   *len = at;
   if (saved_at) {
      *saved_at = st.st_mtime;
   }
   return SUCCESS;
}

time_t memory_export_saved_at(int user_id) {
   char path[CONFIG_PATH_MAX + NAME_MAX];
   struct stat st;
   if (!memory_export_saved_path(user_id, path, sizeof(path)) || lstat(path, &st) != 0 ||
       !S_ISREG(st.st_mode)) {
      return 0;
   }
   return st.st_mtime;
}

struct json_object *memory_export_saved_copy_json(time_t at) {
   json_object *o = json_object_new_object();
   json_object_object_add(o, "at", json_object_new_int64((int64_t)at));
   json_object_object_add(o, "until",
                          json_object_new_int64((int64_t)at +
                                                (int64_t)MEMORY_EXPORT_SAVED_DAYS * DAY_SECONDS));
   return o;
}

void memory_export_saved_remove(int user_id) {
   static const char *const k_ext[] = { SAVED_EXT, SAVED_NEW, SAVED_TMP };
   char path[CONFIG_PATH_MAX + NAME_MAX];
   for (size_t i = 0; i < sizeof(k_ext) / sizeof(k_ext[0]); i++) {
      if (saved_file(user_id, k_ext[i], path, sizeof(path)) && unlink(path) == 0 && i == 0) {
         OLOG_INFO("memory_export: user %d's saved copy removed", user_id);
      }
   }
}

/* Each "saved-*" entry of the directory, with its path, to @p fn.  false when
 * the directory couldn't be read whole (one that isn't there is read whole). */
static bool each_saved(void (*fn)(const char *path, const char *name, void *arg), void *arg) {
   char dir[CONFIG_PATH_MAX];
   errno = 0;
   if (!memory_export_dir(dir, sizeof(dir), false)) {
      return errno == ENOENT;
   }
   DIR *d = opendir(dir);
   if (!d) {
      return errno == ENOENT;
   }
   const struct dirent *ent;
   bool whole = true;
   for (;;) {
      errno = 0;
      ent = readdir(d);
      if (!ent) {
         whole = errno == 0;
         break;
      }
      if (strncmp(ent->d_name, SAVED_PREFIX, strlen(SAVED_PREFIX)) != 0) {
         continue;
      }
      char path[CONFIG_PATH_MAX + NAME_MAX + 2];
      snprintf(path, sizeof(path), "%s/%s", dir, ent->d_name);
      fn(path, ent->d_name, arg);
   }
   closedir(d);
   return whole;
}

static void sweep_one(const char *path, const char *name, void *arg) {
   (void)name;
   const time_t cutoff = *(const time_t *)arg;
   struct stat st;
   if (lstat(path, &st) == 0 && S_ISREG(st.st_mode) && st.st_mtime < cutoff && unlink(path) == 0) {
      OLOG_INFO("memory_export: a saved copy older than %d days removed", MEMORY_EXPORT_SAVED_DAYS);
   }
}

void memory_export_saved_sweep(time_t now) {
   time_t cutoff = now - (time_t)MEMORY_EXPORT_SAVED_DAYS * DAY_SECONDS;
   (void)each_saved(sweep_one, &cutoff);
}

/* Whether @p name ends with @p ext. */
static bool ends_with(const char *name, const char *ext) {
   const size_t n = strlen(name);
   const size_t e = strlen(ext);
   return n > e && strcmp(name + n - e, ext) == 0;
}

/* The "copy" token on @p path's first line into @p token ("" when there is
 * none, or it isn't one); false when the file couldn't be read. */
static bool file_token(const char *path, char *token, size_t size) {
   token[0] = '\0';
   char head[TOKEN_HEAD_MAX + 1];
   const int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
   if (fd < 0) {
      return false;
   }
   const ssize_t n = read(fd, head, TOKEN_HEAD_MAX);
   close(fd);
   if (n <= 0) {
      return n == 0; /* empty: read, and no token */
   }
   head[n] = '\0';
   char *nl = strchr(head, '\n');
   if (nl) {
      *nl = '\0';
   }
   const char *at = strstr(head, TOKEN_KEY);
   if (!at) {
      return true;
   }
   at += strlen(TOKEN_KEY);
   size_t len = strspn(at, "0123456789abcdef");
   if (len != MEMORY_EXPORT_COPY_TOKEN_LEN || at[len] != '"' || len >= size) {
      return true;
   }
   memcpy(token, at, len);
   token[len] = '\0';
   return true;
}

/* The user a "saved-u<id>.json.new" is for (0 when the name isn't one). */
static int new_copy_user(const char *name) {
   char *end = NULL;
   const long id = strtol(name + strlen(SAVED_PREFIX), &end, 10);
   return id > 0 && id < INT_MAX && end && strcmp(end, SAVED_NEW) == 0 ? (int)id : 0;
}

/* What became of a waiting ".new". */
typedef enum {
   WAITING_PLACED,        /* its Replace committed: put in place, its mark cleared */
   WAITING_NOT_COMMITTED, /* no committed mark is its token (or it has none) */
   WAITING_UNDECIDED,     /* the file or the mark couldn't be read */
   WAITING_NOT_PLACED,    /* committed, but the rename failed */
} waiting_t;

/* Decide @p user_id's ".new" at @p path: put it in place when its token is the
 * user's committed mark.  Nothing is removed here. */
static waiting_t settle_waiting(int user_id, const char *path) {
   char token[MEMORY_EXPORT_COPY_TOKEN_LEN + 1];
   char mark[MEMORY_EXPORT_COPY_TOKEN_LEN + 2];
   if (!file_token(path, token, sizeof(token))) {
      return WAITING_UNDECIDED; /* not read: perhaps the only copy, so kept */
   }
   if (user_id <= 0 || !token[0]) {
      return WAITING_NOT_COMMITTED; /* a damaged file is never put over a good one */
   }
   if (memory_db_replace_copy_mark(user_id, mark, sizeof(mark)) != MEMORY_DB_SUCCESS) {
      return WAITING_UNDECIDED;
   }
   if (strcmp(mark, token) != 0) {
      return WAITING_NOT_COMMITTED;
   }
   char target[CONFIG_PATH_MAX + NAME_MAX + 2];
   const size_t keep = strlen(path) - strlen(".new");
   if (keep >= sizeof(target)) {
      return WAITING_NOT_PLACED;
   }
   memcpy(target, path, keep);
   target[keep] = '\0';
   if (rename(path, target) != 0) {
      OLOG_ERROR("memory_export: user %d's waiting copy not put in place: %s", user_id,
                 strerror(errno));
      return WAITING_NOT_PLACED;
   }
   if (!sync_dir()) {
      return WAITING_NOT_PLACED; /* not durable: the mark stays, as a promote's */
   }
   (void)memory_db_replace_clear_marks(user_id);
   OLOG_WARNING("memory_export: user %d's saved copy a Replace left waiting was put in place",
                user_id);
   return WAITING_PLACED;
}

int memory_export_saved_settle(int user_id) {
   char path[CONFIG_PATH_MAX + NAME_MAX];
   struct stat st;
   if (!saved_file(user_id, SAVED_NEW, path, sizeof(path)) || lstat(path, &st) != 0 ||
       !S_ISREG(st.st_mode)) {
      return SUCCESS; /* nothing waits */
   }
   switch (settle_waiting(user_id, path)) {
      case WAITING_PLACED:
      case WAITING_NOT_COMMITTED: /* a copy of nothing lost: this Replace's own replaces it */
         return SUCCESS;
      default:
         return FAILURE;
   }
}

static void recover_one(const char *path, const char *name, void *arg) {
   bool *undecided = arg;
   struct stat st;
   if (lstat(path, &st) != 0) {
      *undecided = *undecided || errno != ENOENT; /* not looked at: perhaps a copy */
      return;
   }
   if (!S_ISREG(st.st_mode)) {
      return;
   }
   if (ends_with(name, SAVED_TMP)) {
      unlink(path); /* half written */
      return;
   }
   if (!ends_with(name, SAVED_NEW)) {
      return;
   }
   switch (settle_waiting(new_copy_user(name), path)) {
      case WAITING_NOT_COMMITTED:
         /* No copy of anything the store lost: the older copy stays. */
         if (unlink(path) == 0) {
            OLOG_WARNING("memory_export: a saved copy of a Replace that didn't commit removed");
         }
         break;
      case WAITING_UNDECIDED:
      case WAITING_NOT_PLACED:
         *undecided = true; /* left as it is, its mark too */
         break;
      case WAITING_PLACED:
         break;
   }
}

void memory_export_saved_recover(void) {
   bool undecided = false;
   const bool whole = each_saved(recover_one, &undecided);
   /* Every copy that had a mark is placed or removed: none is needed now.
    * Unless one couldn't be decided, or the directory couldn't be read whole:
    * then files and marks stay for the next. */
   if (whole && !undecided) {
      (void)memory_db_replace_clear_marks(0);
   }
}
