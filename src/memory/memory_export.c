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
 * Memory export: the user's memories as DAWN's complete file (JSON, version
 * 2) or as a plain list, written from one snapshot (memory_db_export.c) with
 * no lock held, row by row, each text whole.  The version 2 file is exactly
 * what memory_import_parse_v2.c reads: one row per line, entities, facts
 * (current, then history), preferences, summaries, relations, contacts.
 */

#include "memory/memory_export.h"

#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <locale.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "config/dawn_config.h"
#include "dawn_error.h"
#include "logging.h"
#include "memory/memory_db.h"
#include "memory/memory_db_export.h"
#include "memory/memory_import.h"

/* Bytes gathered before each write(2). */
#define OUT_BUFFER_SIZE (64u * 1024u)
/* Room for one number with its key ("\"superseded_at\":-9223372036854775808"). */
#define NUMBER_MAX 64
/* Shortest-first digits that bring a float confidence back exactly. */
#define CONFIDENCE_DIGITS_MIN 6
#define CONFIDENCE_DIGITS_MAX 9
/* Temporary export files: "export-u<id>-XXXXXX". */
#define TEMP_PREFIX "export-"

typedef struct {
   int fd;
   size_t n;
   bool failed;
   char buf[OUT_BUFFER_SIZE];
} out_t;

static void out_flush(out_t *o) {
   size_t at = 0;
   while (!o->failed && at < o->n) {
      const ssize_t w = write(o->fd, o->buf + at, o->n - at);
      if (w < 0 && errno == EINTR) {
         continue;
      }
      if (w <= 0) {
         o->failed = true;
         break;
      }
      at += (size_t)w;
   }
   o->n = 0;
}

static void out_put(out_t *o, const char *data, size_t len) {
   while (len > 0 && !o->failed) {
      if (o->n == sizeof(o->buf)) {
         out_flush(o);
      }
      const size_t room = sizeof(o->buf) - o->n;
      const size_t take = len < room ? len : room;
      memcpy(o->buf + o->n, data, take);
      o->n += take;
      data += take;
      len -= take;
   }
}

static void out_str(out_t *o, const char *s) {
   out_put(o, s, strlen(s));
}

/* @p s as a JSON string: quotes, backslashes and control bytes escaped, every
 * other byte as stored (UTF-8 passes through). */
static void out_json_str(out_t *o, const char *s) {
   out_put(o, "\"", 1);
   const char *run = s;
   for (const char *c = s; *c; c++) {
      const unsigned char b = (unsigned char)*c;
      if (b >= 0x20 && b != '"' && b != '\\') {
         continue;
      }
      out_put(o, run, (size_t)(c - run));
      run = c + 1;
      char esc[8];
      switch (b) {
         case '"':
            out_put(o, "\\\"", 2);
            break;
         case '\\':
            out_put(o, "\\\\", 2);
            break;
         case '\n':
            out_put(o, "\\n", 2);
            break;
         case '\r':
            out_put(o, "\\r", 2);
            break;
         case '\t':
            out_put(o, "\\t", 2);
            break;
         default:
            snprintf(esc, sizeof(esc), "\\u%04x", b);
            out_put(o, esc, 6);
            break;
      }
   }
   out_put(o, run, strlen(run));
   out_put(o, "\"", 1);
}

/* ,"key":"value": a field after the row's first. */
static void field_str(out_t *o, const char *key, const char *value) {
   out_put(o, ",\"", 2);
   out_str(o, key);
   out_put(o, "\":", 2);
   out_json_str(o, value);
}

static void field_int(out_t *o, const char *key, int64_t value) {
   char num[NUMBER_MAX];
   const int len = snprintf(num, sizeof(num), ",\"%s\":%lld", key, (long long)value);
   out_put(o, num, (size_t)len);
}

/* An optional number: left out when 0. */
static void field_opt(out_t *o, const char *key, int64_t value) {
   if (value != 0) {
      field_int(o, key, value);
   }
}

/* @p num with the locale's decimal point (a comma in some, should the process
 * take one: the terminal UI takes only the user's characters) written as JSON's '.'. */
static void json_decimal_point(char *num) {
   const char *dp = localeconv()->decimal_point;
   const size_t n = dp ? strlen(dp) : 0;
   char *at = n > 0 && strcmp(dp, ".") != 0 ? strstr(num, dp) : NULL;
   if (at) {
      *at = '.';
      memmove(at + 1, at + n, strlen(at + n) + 1);
   }
}

/* A confidence as the float the store's readers hold (the nightly decay
 * leaves a double product), in as few digits as bring that float back ("0.95",
 * not 0.949999988079071), so a file reads as written and a restored store
 * writes the same file. */
static void field_confidence(out_t *o, double value) {
   const float f = isfinite(value) ? (float)value : 0.0f; /* "nan" isn't JSON */
   char num[NUMBER_MAX];
   int digits = CONFIDENCE_DIGITS_MIN;
   for (; digits < CONFIDENCE_DIGITS_MAX; digits++) {
      snprintf(num, sizeof(num), "%.*g", digits, (double)f);
      if ((float)strtod(num, NULL) == f) { /* both in the process's locale */
         break;
      }
   }
   snprintf(num, sizeof(num), "%.*g", digits, (double)f);
   json_decimal_point(num);
   out_str(o, ",\"confidence\":");
   out_str(o, num);
}

/* Opens row @p i of a list: "{" after a line break, a comma before all but
 * the first.  The row's first field is written by the caller without its
 * leading comma. */
static void row_open(out_t *o, int i) {
   out_str(o, i ? ",\n{" : "\n{");
}

static void list_open(out_t *o, const char *name) {
   out_put(o, ",\n\"", 3);
   out_str(o, name);
   out_put(o, "\":[", 3);
}

static void write_entities(out_t *o, const memory_export_snapshot_t *s, bool photos) {
   list_open(o, "entities");
   for (int i = 0; i < s->entity_count; i++) {
      const memory_export_entity_t *e = &s->entities[i];
      row_open(o, i);
      char num[NUMBER_MAX];
      out_put(o, num, (size_t)snprintf(num, sizeof(num), "\"id\":%lld", (long long)e->id));
      field_str(o, "name", e->name);
      field_str(o, "entity_type", e->entity_type);
      field_int(o, "first_seen", e->first_seen);
      field_opt(o, "last_seen", e->last_seen);
      field_int(o, "mention_count", e->mention_count);
      field_opt(o, "alias_of", e->alias_of);
      if (e->is_user_self) {
         out_str(o, ",\"is_user_self\":true");
      }
      if (photos && e->photo_id) {
         field_str(o, "photo", e->photo_id);
      }
      out_put(o, "}", 1);
   }
   out_put(o, "]", 1);
}

static void write_facts(out_t *o, const memory_export_snapshot_t *s) {
   list_open(o, "facts");
   for (int i = 0; i < s->fact_count; i++) {
      const memory_export_fact_t *f = &s->facts[i];
      row_open(o, i);
      char num[NUMBER_MAX];
      out_put(o, num, (size_t)snprintf(num, sizeof(num), "\"id\":%lld", (long long)f->id));
      field_str(o, "fact_text", f->text);
      field_confidence(o, f->confidence);
      field_str(o, "source", f->source);
      field_int(o, "origin", f->origin);
      field_int(o, "outside", f->outside);
      field_int(o, "created_at", f->created_at);
      field_opt(o, "expires_at", f->expires_at);
      field_opt(o, "subject", f->subject);
      if (f->superseded_by) {
         field_int(o, "superseded_by", f->superseded_by);
         field_opt(o, "superseded_kind", f->superseded_kind);
         field_opt(o, "superseded_at", f->superseded_at);
      }
      field_opt(o, "merged_from", f->merged_from);
      out_put(o, "}", 1);
   }
   out_put(o, "]", 1);
}

static void write_prefs(out_t *o, const memory_export_snapshot_t *s) {
   list_open(o, "preferences");
   for (int i = 0; i < s->pref_count; i++) {
      const memory_export_pref_t *p = &s->prefs[i];
      row_open(o, i);
      out_put(o, "\"category\":", 11);
      out_json_str(o, p->category);
      field_str(o, "value", p->value);
      field_confidence(o, p->confidence);
      field_str(o, "source", p->source);
      field_int(o, "created_at", p->created_at);
      field_opt(o, "updated_at", p->updated_at);
      field_int(o, "reinforcement_count", p->reinforcement_count);
      field_int(o, "outside", p->outside);
      out_put(o, "}", 1);
   }
   out_put(o, "]", 1);
}

static void write_summaries(out_t *o, const memory_export_snapshot_t *s) {
   list_open(o, "summaries");
   for (int i = 0; i < s->summary_count; i++) {
      const memory_export_summary_t *m = &s->summaries[i];
      row_open(o, i);
      out_put(o, "\"summary\":", 10);
      out_json_str(o, m->summary);
      if (m->topics) {
         field_str(o, "topics", m->topics);
      }
      if (m->sentiment) {
         field_str(o, "sentiment", m->sentiment);
      }
      field_int(o, "created_at", m->created_at);
      field_opt(o, "message_count", m->message_count);
      field_opt(o, "duration_seconds", m->duration_seconds);
      out_str(o, m->consolidated ? ",\"consolidated\":true" : ",\"consolidated\":false");
      field_int(o, "outside", m->outside);
      out_put(o, "}", 1);
   }
   out_put(o, "]", 1);
}

static void write_relations(out_t *o, const memory_export_snapshot_t *s) {
   list_open(o, "relations");
   for (int i = 0; i < s->relation_count; i++) {
      const memory_export_relation_t *r = &s->relations[i];
      row_open(o, i);
      char num[NUMBER_MAX];
      if (r->subject) {
         out_put(o, num,
                 (size_t)snprintf(num, sizeof(num), "\"subject\":%lld,", (long long)r->subject));
      }
      out_put(o, "\"relation\":", 11);
      out_json_str(o, r->relation);
      if (r->object) {
         field_int(o, "object", r->object);
      } else if (r->value) {
         field_str(o, "value", r->value);
      }
      field_opt(o, "fact", r->fact);
      field_confidence(o, r->confidence);
      field_int(o, "mention_count", r->mention_count);
      field_int(o, "created_at", r->created_at);
      field_opt(o, "valid_from", r->valid_from);
      field_opt(o, "valid_to", r->valid_to);
      field_opt(o, "closed_by", r->closed_by);
      field_opt(o, "merged_from_fact", r->merged_from_fact);
      field_int(o, "outside", r->outside);
      out_put(o, "}", 1);
   }
   out_put(o, "]", 1);
}

static void write_contacts(out_t *o, const memory_export_snapshot_t *s) {
   list_open(o, "contacts");
   for (int i = 0; i < s->contact_count; i++) {
      const memory_export_contact_t *c = &s->contacts[i];
      row_open(o, i);
      char num[NUMBER_MAX];
      if (c->entity) {
         out_put(o, num,
                 (size_t)snprintf(num, sizeof(num), "\"entity\":%lld,", (long long)c->entity));
      }
      out_put(o, "\"field_type\":", 13);
      out_json_str(o, c->field_type);
      field_str(o, "value", c->value);
      field_str(o, "label", c->label);
      field_int(o, "created_at", c->created_at);
      out_put(o, "}", 1);
   }
   out_put(o, "]", 1);
}

static void write_json(out_t *o, const memory_export_snapshot_t *s, const char *copy_token) {
   char head[NUMBER_MAX * 2];
   const int len = snprintf(head, sizeof(head),
                            "{\"format\":\"dawn_memory\",\"version\":%d,\"exported_at\":%lld",
                            MEMORY_EXPORT_VERSION, (long long)time(NULL));
   out_put(o, head, (size_t)len);
   if (copy_token) {
      /* A saved copy's mark of the Replace that wrote it (first line, so the
       * start's recovery reads it without parsing the file). */
      out_str(o, ",\"copy\":");
      out_json_str(o, copy_token);
   }
   write_entities(o, s, copy_token != NULL);
   write_facts(o, s);
   write_prefs(o, s);
   write_summaries(o, s);
   write_relations(o, s);
   write_contacts(o, s);
   out_put(o, "}\n", 2);
}

/* @p s on one line (a line break as a space): the text export is one memory
 * per line, and its import reads it so. */
static void out_one_line(out_t *o, const char *s) {
   for (const char *c = s; *c; c++) {
      const char b = *c == '\n' || *c == '\r' ? ' ' : *c;
      out_put(o, &b, 1);
   }
}

/* Current facts, most confident first (the order the text export always had). */
static int cmp_confidence(const void *a, const void *b) {
   const memory_export_fact_t *x = *(const memory_export_fact_t *const *)a;
   const memory_export_fact_t *y = *(const memory_export_fact_t *const *)b;
   if (x->confidence != y->confidence) {
      return x->confidence > y->confidence ? -1 : 1;
   }
   return (x->id > y->id) - (x->id < y->id);
}

static bool write_text(out_t *o, const memory_export_snapshot_t *s) {
   const int n = s->current_count;
   const memory_export_fact_t **order = malloc((size_t)(n > 0 ? n : 1) * sizeof(*order));
   if (!order) {
      return false;
   }
   for (int i = 0; i < n; i++) {
      order[i] = &s->facts[i];
   }
   qsort(order, (size_t)n, sizeof(*order), cmp_confidence);
   out_str(o, MEMORY_EXPORT_TEXT_TITLE "\n\n");
   if (n > 0) {
      out_str(o, "## Facts\n");
      for (int i = 0; i < n; i++) {
         out_put(o, "- ", 2);
         out_one_line(o, order[i]->text);
         out_put(o, "\n", 1);
      }
      out_put(o, "\n", 1);
   }
   free(order);
   if (s->pref_count > 0) {
      out_str(o, "## Preferences\n");
      for (int i = 0; i < s->pref_count; i++) {
         out_put(o, "- ", 2);
         out_one_line(o, s->prefs[i].category);
         out_put(o, ": ", 2);
         out_one_line(o, s->prefs[i].value);
         out_put(o, "\n", 1);
      }
   }
   return true;
}

int memory_export_write_snapshot(const memory_export_snapshot_t *snap,
                                 memory_export_format_t format,
                                 const char *copy_token,
                                 int fd,
                                 memory_export_counts_t *counts) {
   if (counts) {
      memset(counts, 0, sizeof(*counts));
   }
   out_t *o = malloc(sizeof(*o));
   bool ok = o != NULL;
   if (ok) {
      o->fd = fd;
      o->n = 0;
      o->failed = false;
      if (format == MEMORY_EXPORT_TEXT) {
         ok = write_text(o, snap);
      } else {
         write_json(o, snap, copy_token);
      }
      out_flush(o);
      ok = ok && !o->failed;
   }
   free(o);
   if (ok && counts) {
      const bool text = format == MEMORY_EXPORT_TEXT;
      counts->facts = text ? snap->current_count : snap->fact_count;
      counts->preferences = snap->pref_count;
      counts->entities = text ? 0 : snap->entity_count;
      counts->summaries = text ? 0 : snap->summary_count;
      counts->relations = text ? 0 : snap->relation_count;
      counts->contacts = text ? 0 : snap->contact_count;
   }
   return ok ? SUCCESS : FAILURE;
}

int memory_export_write(int user_id,
                        memory_export_format_t format,
                        int fd,
                        memory_export_counts_t *counts) {
   if (counts) {
      memset(counts, 0, sizeof(*counts));
   }
   memory_export_snapshot_t snap;
   if (memory_db_export_snapshot(user_id, &snap) != MEMORY_DB_SUCCESS) {
      return FAILURE;
   }
   const int rc = memory_export_write_snapshot(&snap, format, NULL, fd, counts);
   memory_db_export_snapshot_free(&snap);
   if (rc != SUCCESS) {
      OLOG_ERROR("memory_export: writing user %d's export failed", user_id);
   }
   return rc;
}

bool memory_export_dir(char *out, size_t size, bool make) {
   const char *data = g_config.paths.data_dir_resolved;
   if (!data[0]) {
      OLOG_ERROR("memory_export: no data directory");
      return false;
   }
   const int len = snprintf(out, size, "%s/" MEMORY_EXPORT_DIR_NAME, data);
   if (len < 0 || (size_t)len >= size) {
      return false;
   }
   if (!make) {
      struct stat st;
      return stat(out, &st) == 0 && S_ISDIR(st.st_mode);
   }
   if (mkdir(out, 0700) != 0 && errno != EEXIST) {
      OLOG_ERROR("memory_export: can't make %s: %s", out, strerror(errno));
      return false;
   }
   /* A directory someone made wider than ours is narrowed to ours. */
   struct stat st;
   if (stat(out, &st) != 0 || !S_ISDIR(st.st_mode) ||
       ((st.st_mode & 0077) != 0 && chmod(out, 0700) != 0)) {
      OLOG_ERROR("memory_export: %s isn't a private directory", out);
      return false;
   }
   return true;
}

int memory_export_temp_file(int user_id,
                            memory_export_format_t format,
                            char *path,
                            size_t size,
                            memory_export_counts_t *counts) {
   char dir[CONFIG_PATH_MAX];
   if (user_id <= 0 || !memory_export_dir(dir, sizeof(dir), true)) {
      return FAILURE;
   }
   const int len = snprintf(path, size, "%s/" TEMP_PREFIX "u%d-XXXXXX", dir, user_id);
   if (len < 0 || (size_t)len >= size) {
      return FAILURE;
   }
   const int fd = mkstemp(path); /* 0600 */
   if (fd < 0) {
      OLOG_ERROR("memory_export: can't make a file in %s: %s", dir, strerror(errno));
      return FAILURE;
   }
   memory_export_counts_t written = { 0 };
   int rc = memory_export_write(user_id, format, fd, &written);
   if (counts) {
      *counts = written;
   }
   struct stat st;
   const long long rows = (long long)written.facts + written.preferences + written.entities +
                          written.summaries + written.relations + written.contacts;
   if (rc == SUCCESS && fstat(fd, &st) == 0 &&
       (st.st_size > (off_t)MEMORY_IMPORT_MAX_BYTES || rows > MEMORY_IMPORT_MAX_ROWS)) {
      /* Still written whole: a backup is never cut. */
      OLOG_WARNING("memory_export: user %d's export (%lld bytes, %lld rows) is past what an "
                   "import reads (%u bytes, %d rows)",
                   user_id, (long long)st.st_size, rows, MEMORY_IMPORT_MAX_BYTES,
                   MEMORY_IMPORT_MAX_ROWS);
   }
   if (close(fd) != 0) {
      rc = FAILURE;
   }
   if (rc != SUCCESS) {
      unlink(path);
   }
   return rc;
}

void memory_export_sweep(void) {
   char dir[CONFIG_PATH_MAX];
   if (!memory_export_dir(dir, sizeof(dir), false)) {
      return;
   }
   DIR *d = opendir(dir);
   if (!d) {
      return;
   }
   const struct dirent *ent;
   while ((ent = readdir(d)) != NULL) {
      if (strncmp(ent->d_name, TEMP_PREFIX, strlen(TEMP_PREFIX)) != 0) {
         continue;
      }
      char path[CONFIG_PATH_MAX + NAME_MAX + 2];
      snprintf(path, sizeof(path), "%s/%s", dir, ent->d_name);
      struct stat st;
      if (lstat(path, &st) == 0 && S_ISREG(st.st_mode) && unlink(path) == 0) {
         OLOG_INFO("memory_export: removed a leftover export file");
      }
   }
   closedir(d);
}
