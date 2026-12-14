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
 * Memory import: a DAWN memory file (JSON) or pasted text read into rows,
 * each bounded to the field limits and filtered as it is read.  A version 2
 * file's own lists: memory_import_parse_v2.c.
 */

#define MEMORY_IMPORT_INTERNAL_ALLOWED
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include "core/memory_filter.h"
#include "core/outside_kind.h"
#include "memory/memory_db.h"
#include "memory/memory_export.h"
#include "memory/memory_import_internal.h"
#include "memory/memory_similarity.h"
#include "utils/string_utils.h"

/* The oldest export format, and the newest this build reads (a newer one is
 * refused). */
#define IMPORT_FILE_VERSION 1
#define IMPORT_FILE_VERSION_MAX 2
/* A pasted line shorter than this is noise, not a memory. */
#define IMPORT_TEXT_MIN_LEN 3
/* Rows the first allocation holds (the list doubles as it fills). */
#define IMPORT_ROWS_INITIAL 256
/* The text export's heading over its preferences ("## Preferences"). */
#define IMPORT_TEXT_PREFS_HEADING "preferences"
/* Separates a preference's category from its value in the text export. */
#define IMPORT_TEXT_PREF_SEP ": "

#define ERR_NOT_DAWN "This isn't a DAWN memory file."
#define ERR_NEWER "This file is from a newer DAWN; update to import it."
#define ERR_TOO_MANY_LINES_FMT \
   "Too many lines; a pasted list holds up to %d. Split it and import the parts."
#define ERR_TOO_MANY_ROWS_FMT "Too many rows; a memory file holds up to %d."

/* A file's confidence for a new row: in [0, the import default].  A file can
 * lower a row's confidence, never claim more than an import is given (a
 * foreign file must not pass for the user's own "remember", 1.0).  The user's
 * own backup (@p trust): in [0, 1], as written. */
static float clamp_confidence(double raw, bool trust) {
   const double most = trust ? 1.0 : MEMORY_IMPORT_DEFAULT_CONFIDENCE;
   if (!isfinite(raw)) {
      return MEMORY_IMPORT_DEFAULT_CONFIDENCE;
   }
   return raw < 0.0 ? 0.0f : (raw > most ? (float)most : (float)raw);
}

/* Refuse the import with @p error (to the user) of kind @p reason (to the log). */
void memory_import_fail(memory_import_state_t *imp, const char *reason, const char *error) {
   imp->reason = reason;
   imp->error = error;
}

void memory_import_set_error_count(memory_import_state_t *imp,
                                   const char *reason,
                                   const char *fmt,
                                   int n) {
   snprintf(imp->error_buf, sizeof(imp->error_buf), fmt, n);
   memory_import_fail(imp, reason, imp->error_buf);
}

size_t memory_import_file_bound(const memory_import_state_t *imp, size_t size) {
   return imp->trust ? SIZE_MAX : size;
}

char *memory_import_bounded_copy(const char *src, size_t size, bool *shortened) {
   const size_t len = strlen(src);
   const size_t keep = len < size ? len : size - 1;
   char *out = malloc(keep + 1);
   if (!out) {
      return NULL;
   }
   memcpy(out, src, keep);
   out[keep] = '\0';
   if (keep < len) {
      *shortened = true;
      utf8_trim_incomplete(out);
   }
   sanitize_utf8_for_json(out);
   return out;
}

bool memory_import_add_row(memory_import_state_t *imp,
                           memory_import_row_kind_t kind,
                           int *index_out) {
   if (imp->n == imp->cap) {
      const int grown = imp->cap ? imp->cap * 2 : IMPORT_ROWS_INITIAL;
      memory_db_import_row_t *rows = realloc(imp->rows, (size_t)grown * sizeof(*rows));
      if (!rows) {
         return false;
      }
      imp->rows = rows;
      memory_import_row_extra_t *extra = realloc(imp->extra, (size_t)grown * sizeof(*extra));
      if (!extra) {
         return false;
      }
      imp->extra = extra;
      imp->cap = grown;
   }
   const int i = imp->n++;
   memset(&imp->rows[i], 0, sizeof(imp->rows[i]));
   memset(&imp->extra[i], 0, sizeof(imp->extra[i]));
   imp->rows[i].kind = kind;
   imp->rows[i].created_at = (int64_t)time(NULL);
   imp->rows[i].confidence = MEMORY_IMPORT_DEFAULT_CONFIDENCE;
   imp->rows[i].outside = OUTSIDE_UNKNOWN; /* the file isn't DAWN's to vouch for */
   imp->extra[i].file_outside = OUTSIDE_UNKNOWN;
   *index_out = i;
   return true;
}

/* The injection filter's verdict on @p text: a hit is kept, stored as outside
 * text so it can't replace clean rows or reach the user-memory block; in the
 * user's own backup (trust) it is listed and keeps the file's tag. */
void memory_import_filter_row(memory_import_state_t *imp, int i, const char *text) {
   if (memory_filter_match(text)) {
      imp->extra[i].flagged = true;
      if (imp->trust) {
         return;
      }
      imp->extra[i].marked = true;
      if (!outside_is_tainted(imp->rows[i].outside)) {
         imp->rows[i].outside = OUTSIDE_DOCUMENT;
      }
   }
}

void memory_import_set_fact_text(memory_import_state_t *imp, int i, const char *text, size_t size) {
   memory_import_row_extra_t *x = &imp->extra[i];
   memory_db_import_row_t *row = &imp->rows[i];
   row->fact.origin = MEMORY_ORIGIN_IMPORT; /* the user's own word, whoever wrote the file */
   x->text = memory_import_bounded_copy(text, size, &x->shortened);
   x->fold = x->text ? memory_text_fold(x->text) : NULL;
   if (!x->text || !x->fold || !x->fold[0]) {
      row->outcome = MEMORY_IMPORT_INVALID;
      return;
   }
   row->fact.text = x->text;
   row->fact.fold = x->fold;
   row->fact.hash = memory_normalize_and_hash(x->text);
   if (x->shortened) {
      /* Also matched as given: a fact stored whole matches its whole text. */
      x->fold_full = memory_text_fold(text);
      if (!x->fold_full) {
         row->outcome = MEMORY_IMPORT_INVALID;
         return;
      }
      row->fact.fold_full = x->fold_full;
      row->fact.hash_full = memory_normalize_and_hash(text);
   }
   row->source = "explicit"; /* a literal: the row arrays move as they grow */
   memory_import_filter_row(imp, i, x->text);
}

/* =============================================================================
 * Parsing
 * ============================================================================= */

int64_t memory_import_json_int64(json_object *obj, const char *key) {
   json_object *v = NULL;
   return json_object_object_get_ex(obj, key, &v) && json_object_is_type(v, json_type_int)
              ? json_object_get_int64(v)
              : 0;
}

const char *memory_import_json_str(json_object *obj, const char *key) {
   json_object *v = NULL;
   return json_object_object_get_ex(obj, key, &v) && json_object_is_type(v, json_type_string)
              ? json_object_get_string(v)
              : NULL;
}

void memory_import_parse_common(memory_import_state_t *imp, int i, json_object *item, int64_t now) {
   memory_db_import_row_t *row = &imp->rows[i];
   json_object *v = NULL;
   if (json_object_object_get_ex(item, "confidence", &v) &&
       (json_object_is_type(v, json_type_double) || json_object_is_type(v, json_type_int))) {
      row->confidence = clamp_confidence(json_object_get_double(v), imp->trust);
   }
   const int64_t created = memory_import_json_int64(item, "created_at");
   if (created > 0 && created <= now) {
      row->created_at = created;
   }
   if (json_object_object_get_ex(item, "outside", &v) && json_object_is_type(v, json_type_int)) {
      const int64_t outside = json_object_get_int64(v);
      if (outside >= OUTSIDE_NONE && outside <= OUTSIDE_KIND_MAX) {
         row->outside = (int)outside;
      }
   }
   imp->extra[i].file_outside = row->outside;
}

bool memory_import_parse_fact(memory_import_state_t *imp,
                              json_object *item,
                              int64_t now,
                              int *index_out) {
   int i = 0;
   if (!memory_import_add_row(imp, MEMORY_IMPORT_ROW_FACT, &i)) {
      return false;
   }
   *index_out = i;
   const char *text = json_object_is_type(item, json_type_object)
                          ? memory_import_json_str(item, "fact_text")
                          : NULL;
   if (!text || !text[0]) {
      imp->rows[i].outcome = MEMORY_IMPORT_INVALID;
      return true;
   }
   memory_import_parse_common(imp, i, item, now);
   memory_import_set_fact_text(imp, i, text,
                               memory_import_file_bound(imp, MEMORY_IMPORT_FILE_FACT_MAX));
   json_object *v = NULL;
   if (imp->trust && json_object_object_get_ex(item, "origin", &v) &&
       json_object_is_type(v, json_type_int)) {
      /* A note's gloss is made by its note, which the file doesn't carry. */
      const int64_t origin = json_object_get_int64(v);
      if (origin >= MEMORY_ORIGIN_CONVERSATION && origin < MEMORY_ORIGIN_NOTE) {
         imp->rows[i].fact.origin = (int)origin;
      }
   }
   /* Exports before whole texts cut every fact to memory_fact_t's
    * MEMORY_FACT_TEXT_MAX - 1 bytes. */
   imp->rows[i].fact.old_cut = strlen(text) == MEMORY_FACT_TEXT_MAX - 1;
   const char *source = memory_import_json_str(item, "source");
   if (source && strcmp(source, "inferred") == 0) {
      imp->rows[i].source = "inferred";
   }
   const int64_t expires = memory_import_json_int64(item, "expires_at");
   if (expires > 0 && imp->rows[i].outcome == MEMORY_IMPORT_PENDING) {
      imp->rows[i].fact.expires_at = expires;
      /* Passed by the store's own rule: with expiry switched off a fact past
       * its expires_at is still current here, so it is matched and kept.  A
       * saved copy put back restores it as it was (hidden while expiry is
       * on, until the store's prune). */
      if (memory_db_fact_expiry_hidden(expires) && !imp->opts->from_saved) {
         imp->rows[i].outcome = MEMORY_IMPORT_EXPIRED;
      }
   }
   return true;
}

void memory_import_set_preference(memory_import_state_t *imp,
                                  int i,
                                  const char *category,
                                  const char *value) {
   memory_db_import_row_t *row = &imp->rows[i];
   memory_import_row_extra_t *x = &imp->extra[i];
   row->source = "import";
   if (!category || !value || !category[0] || !value[0]) {
      row->outcome = MEMORY_IMPORT_INVALID;
      return;
   }
   x->category = memory_import_bounded_copy(category,
                                            memory_import_file_bound(imp, MEMORY_CATEGORY_MAX),
                                            &x->shortened);
   x->text = memory_import_bounded_copy(value, memory_import_file_bound(imp, MEMORY_PREF_VALUE_MAX),
                                        &x->shortened);
   if (!x->category || !x->text || !x->category[0] || !x->text[0]) {
      row->outcome = MEMORY_IMPORT_INVALID;
      return;
   }
   row->pref.category = x->category;
   row->pref.value = x->text;
   memory_import_filter_row(imp, i, x->category);
   memory_import_filter_row(imp, i, x->text);
}

bool memory_import_parse_preference(memory_import_state_t *imp,
                                    json_object *item,
                                    int64_t now,
                                    int *index_out) {
   int i = 0;
   if (!memory_import_add_row(imp, MEMORY_IMPORT_ROW_PREFERENCE, &i)) {
      return false;
   }
   *index_out = i;
   const bool is_obj = json_object_is_type(item, json_type_object);
   if (is_obj) {
      memory_import_parse_common(imp, i, item, now);
   }
   memory_import_set_preference(imp, i, is_obj ? memory_import_json_str(item, "category") : NULL,
                                is_obj ? memory_import_json_str(item, "value") : NULL);
   const char *source = is_obj ? memory_import_json_str(item, "source") : NULL;
   if (source && strcmp(source, "explicit") == 0) {
      imp->rows[i].source = "explicit";
   } else if (source && strcmp(source, "inferred") == 0) {
      imp->rows[i].source = "inferred";
   }
   return true;
}

/* A v1 file's entities and their relations: counted, not imported. */
static void count_graph(memory_import_state_t *imp, json_object *root) {
   json_object *entities = NULL;
   if (!json_object_object_get_ex(root, "entities", &entities) ||
       !json_object_is_type(entities, json_type_array)) {
      return;
   }
   const size_t n = json_object_array_length(entities);
   imp->entities = (int)n;
   for (size_t k = 0; k < n; k++) {
      json_object *rels = NULL;
      json_object *e = json_object_array_get_idx(entities, k);
      if (json_object_is_type(e, json_type_object) &&
          json_object_object_get_ex(e, "relations", &rels) &&
          json_object_is_type(rels, json_type_array)) {
         imp->relations += (int)json_object_array_length(rels);
      }
   }
}

json_object *memory_import_json_list(json_object *root, const char *key, bool *bad) {
   json_object *v = NULL;
   if (!json_object_object_get_ex(root, key, &v) || json_object_is_type(v, json_type_null)) {
      return NULL;
   }
   if (!json_object_is_type(v, json_type_array)) {
      *bad = true;
      return NULL;
   }
   return v;
}

void memory_import_parse_json(memory_import_state_t *imp, const char *body, size_t len) {
   json_tokener *tok = json_tokener_new();
   json_object *root = tok ? json_tokener_parse_ex(tok, body, (int)len) : NULL;
   const bool parsed = tok && json_tokener_get_error(tok) == json_tokener_success;
   json_tokener_free(tok);
   if (!parsed || !json_object_is_type(root, json_type_object)) {
      json_object_put(root);
      memory_import_fail(imp, "not a DAWN file", ERR_NOT_DAWN);
      return;
   }
   json_object *v = NULL;
   const char *format = memory_import_json_str(root, "format");
   const bool has_format = json_object_object_get_ex(root, "format", &v);
   const bool has_version = json_object_object_get_ex(root, "version", &v);
   const bool version_int = has_version && json_object_is_type(v, json_type_int);
   const int64_t version = version_int ? json_object_get_int64(v) : IMPORT_FILE_VERSION;
   imp->version = version > IMPORT_FILE_VERSION_MAX ? IMPORT_FILE_VERSION_MAX + 1 : (int)version;
   bool bad = (has_format && (!format || strcmp(format, "dawn_memory") != 0)) ||
              (has_version && !version_int) || version < IMPORT_FILE_VERSION;
   const int64_t now = (int64_t)time(NULL);
   if (!bad && imp->version == IMPORT_FILE_VERSION_MAX) {
      const int64_t exported = memory_import_json_int64(root, "exported_at");
      imp->exported_at = exported > 0 && exported <= now ? exported : 0;
      memory_import_parse_v2(imp, root, now);
      json_object_put(root);
      return;
   }
   json_object *facts = memory_import_json_list(root, "facts", &bad);
   json_object *prefs = memory_import_json_list(root, "preferences", &bad);
   bad = bad || (!facts && !prefs); /* an object with neither isn't a memory file */
   if (bad || imp->version > IMPORT_FILE_VERSION_MAX) {
      memory_import_fail(imp, bad ? "not a DAWN file" : "newer version",
                         bad ? ERR_NOT_DAWN : ERR_NEWER);
      json_object_put(root);
      return;
   }
   const size_t rows = (facts ? json_object_array_length(facts) : 0) +
                       (prefs ? json_object_array_length(prefs) : 0);
   if (rows > MEMORY_IMPORT_MAX_ROWS) {
      memory_import_set_error_count(imp, "too many rows", ERR_TOO_MANY_ROWS_FMT,
                                    MEMORY_IMPORT_MAX_ROWS);
      json_object_put(root);
      return;
   }
   const int64_t exported = memory_import_json_int64(root, "exported_at");
   imp->exported_at = exported > 0 && exported <= now ? exported : 0;
   bool ok = true;
   int index = 0;
   for (size_t k = 0; ok && facts && k < json_object_array_length(facts); k++) {
      ok = memory_import_parse_fact(imp, json_object_array_get_idx(facts, k), now, &index);
   }
   for (size_t k = 0; ok && prefs && k < json_object_array_length(prefs); k++) {
      ok = memory_import_parse_preference(imp, json_object_array_get_idx(prefs, k), now, &index);
   }
   count_graph(imp, root);
   json_object_put(root);
   if (!ok) {
      memory_import_fail(imp, "out of memory", "Out of memory");
   }
}

/* Whether heading line [@p s, @p e) ("## Preferences", any number of '#')
 * names the text export's preferences. */
static bool prefs_heading(const char *s, const char *e) {
   while (s < e && (*s == '#' || *s == ' ' || *s == '\t')) {
      s++;
   }
   const size_t len = strlen(IMPORT_TEXT_PREFS_HEADING);
   return (size_t)(e - s) == len && strncasecmp(s, IMPORT_TEXT_PREFS_HEADING, len) == 0;
}

/* Under the preferences heading, @p line's category when it is a stored
 * preference's shape, "key: value", with the separator cut off to end it; else
 * NULL.  In a pasted list the key has no spaces, so a line of prose ("Prefers
 * concise answers", "Prefers two editors: vim and emacs") is a fact; in DAWN's
 * own text export (@p any_key) every line there is a preference, whose
 * category may hold spaces (the consolidator stores what the model wrote). */
static char *pref_category(char *line, bool any_key) {
   char *sep = strstr(line, IMPORT_TEXT_PREF_SEP);
   if (!sep || sep == line) {
      return NULL;
   }
   for (const char *c = line; c < sep && !any_key; c++) {
      if (*c == ' ' || *c == '\t') {
         return NULL;
      }
   }
   *sep = '\0';
   return line;
}

/* Line @p line as a row: a fact, or under the preferences heading a
 * "key: value" line a preference. */
static void text_row(memory_import_state_t *imp, int i, char *line, bool in_prefs, bool old_cut) {
   imp->rows[i].confidence = MEMORY_IMPORT_TEXT_CONFIDENCE;
   if (in_prefs && pref_category(line, imp->dawn_text)) {
      imp->rows[i].kind = MEMORY_IMPORT_ROW_PREFERENCE;
      memory_import_set_preference(imp, i, line,
                                   line + strlen(line) + strlen(IMPORT_TEXT_PREF_SEP));
      return;
   }
   /* DAWN's own export is matched exactly, its facts whole, as a JSON file's;
    * a pasted list also by near-duplicates, its lines cut to a fact's
    * MEMORY_FACT_TEXT_MAX - 1 bytes. */
   imp->rows[i].fact.near_check = !imp->dawn_text;
   if (strlen(line) < IMPORT_TEXT_MIN_LEN) {
      imp->rows[i].outcome = MEMORY_IMPORT_INVALID;
   } else if (imp->dawn_text) {
      memory_import_set_fact_text(imp, i, line, MEMORY_IMPORT_FILE_FACT_MAX);
      imp->rows[i].fact.old_cut = old_cut;
   } else {
      memory_import_set_fact_text(imp, i, line, MEMORY_FACT_TEXT_MAX);
   }
}

/* Whether @p body starts (after blank lines) with the text export's title. */
bool memory_import_is_dawn_text(const char *body, size_t len) {
   const char *p = body;
   const char *end = body + len;
   while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) {
      p++;
   }
   const size_t n = strlen(MEMORY_EXPORT_TEXT_TITLE);
   if ((size_t)(end - p) < n || memcmp(p, MEMORY_EXPORT_TEXT_TITLE, n) != 0) {
      return false;
   }
   p += n;
   while (p < end && (*p == ' ' || *p == '\t' || *p == '\r')) {
      p++;
   }
   return p == end || *p == '\n';
}

/* One memory per line: blank lines skipped, a "- " or "* " bullet taken off.
 * A heading is skipped too, and sets what the lines under it are: under
 * "Preferences" (the text export's) "category: value" preferences, else facts. */
void memory_import_parse_text(memory_import_state_t *imp, const char *body, size_t len) {
   const char *p = body;
   const char *end = body + len;
   bool in_prefs = false;
   while (p < end && !imp->error) {
      const char *nl = memchr(p, '\n', (size_t)(end - p));
      const char *line_end = nl ? nl : end;
      const char *s = p;
      p = nl ? nl + 1 : end;
      while (s < line_end && (*s == ' ' || *s == '\t')) {
         s++;
      }
      const char *e = line_end;
      while (e > s && e[-1] == '\r') {
         e--;
      }
      const char *untrimmed_end = e;
      while (e > s && (e[-1] == ' ' || e[-1] == '\t')) {
         e--;
      }
      if (s == e) {
         continue;
      }
      if (*s == '#') {
         in_prefs = prefs_heading(s, e);
         continue;
      }
      if (e - s >= 2 && (s[0] == '-' || s[0] == '*') && s[1] == ' ') {
         s += 2;
      }
      if (imp->dawn_text && imp->n >= MEMORY_IMPORT_MAX_ROWS) {
         memory_import_set_error_count(imp, "too many rows", ERR_TOO_MANY_ROWS_FMT,
                                       MEMORY_IMPORT_MAX_ROWS);
         break;
      }
      if (!imp->dawn_text && imp->n >= MEMORY_IMPORT_MAX_TEXT_LINES) {
         memory_import_set_error_count(imp, "too many lines", ERR_TOO_MANY_LINES_FMT,
                                       MEMORY_IMPORT_MAX_TEXT_LINES);
         break;
      }
      int i = 0;
      char *line = NULL;
      if (memory_import_add_row(imp, MEMORY_IMPORT_ROW_FACT, &i)) {
         // NOLINTNEXTLINE(clang-analyzer-optin.portability.UnixAPI): e > s (empty lines skipped)
         line = malloc((size_t)(e - s) + 1);
      }
      if (!line) {
         memory_import_fail(imp, "out of memory", "Out of memory");
         break;
      }
      memcpy(line, s, (size_t)(e - s));
      line[e - s] = '\0';
      /* Text exports before whole texts cut a fact at MEMORY_FACT_TEXT_MAX - 1
       * bytes, as the JSON did.  Measured before the trailing spaces went: a
       * cut can end on one. */
      const bool old_cut = (size_t)(untrimmed_end - s) == MEMORY_FACT_TEXT_MAX - 1;
      text_row(imp, i, line, in_prefs, old_cut);
      free(line);
   }
}
