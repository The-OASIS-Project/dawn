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
 * Memory import: parse a DAWN memory file or pasted text into rows, prepare
 * each (field limits, the injection filter, forget records, repeats within
 * the file), match and write them chunk by chunk (memory_db_import.c), and
 * report what became of every one.
 */

#include "memory/memory_import.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

#include "core/memory_filter.h"
#include "core/outside_kind.h"
#include "dawn_error.h"
#include "logging.h"
#include "memory/memory_db.h"
#include "memory/memory_db_import.h"
#include "memory/memory_embed_backfill.h"
#include "memory/memory_embeddings_internal.h"
#include "memory/memory_export.h"
#include "memory/memory_extraction.h"
#include "memory/memory_forget.h"
#include "memory/memory_similarity.h"
#include "memory/memory_stem.h"
#include "utils/string_utils.h"

/* The export format this build reads; a newer one is refused. */
#define IMPORT_FILE_VERSION 1
/* A pasted line shorter than this is noise, not a memory. */
#define IMPORT_TEXT_MIN_LEN 3
/* Rows the first allocation holds (the list doubles as it fills). */
#define IMPORT_ROWS_INITIAL 256
/* A UTF-8 byte order mark, which some editors put before a file's text. */
#define IMPORT_UTF8_BOM "\xEF\xBB\xBF"
/* The text export's heading over its preferences ("## Preferences"). */
#define IMPORT_TEXT_PREFS_HEADING "preferences"
/* Separates a preference's category from its value in the text export. */
#define IMPORT_TEXT_PREF_SEP ": "

#define ERR_NOT_DAWN "This isn't a DAWN memory file."
#define ERR_NEWER "This file is from a newer DAWN; update to import it."
#define ERR_EMPTY "Empty file"
#define ERR_TOO_MANY_LINES_FMT \
   "Too many lines; a pasted list holds up to %d. Split it and import the parts."
#define ERR_TOO_MANY_ROWS_FMT "Too many rows; a memory file holds up to %d."
#define ERR_BUSY "Memory is still being saved; try again in a minute."
#define ERR_STOPPED_FMT "Stopped after %d of %d; import the file again to finish."

/* What a row owns and how it was prepared (rows[i]'s, by index). */
typedef struct {
   char *text;
   char *category;
   char *fold;
   char *fold_full; /* a fact cut to fit: the fold of its text as given */
   char *stems;
   bool shortened;
   bool marked; /* the injection filter flagged it: stored as outside text */
} row_extra_t;

/* A forget record, by folded text. */
typedef struct {
   char *fold;
   char *text; /* as stored: an old export's cut row is matched by its first bytes */
   int64_t id;
} forget_entry_t;

typedef struct {
   const memory_import_opts_t *opts;
   bool json;
   bool dawn_text; /* DAWN's own text export: file rules, not a pasted list's */
   int version;
   int64_t exported_at; /* 0: missing, or not a time before now */
   int entities;        /* a v1 file's graph, not imported */
   int relations;
   memory_db_import_row_t *rows;
   row_extra_t *extra;
   int n;
   int cap;
   forget_entry_t *forgets; /* sorted by fold */
   int64_t *forget_ids;     /* in the same order */
   int n_forgets;
   int applied; /* rows decided before the import stopped (n when it didn't) */
   bool stopped;
   const char *error;
   const char *reason;  /* the error's kind, for the log (no text from the file) */
   char error_buf[160]; /* an error with a number in it (error points here) */
} import_t;

/* A file's confidence for a new row: in [0, the import default].  A file can
 * lower a row's confidence, never claim more than an import is given (a
 * foreign file must not pass for the user's own "remember", 1.0). */
static float clamp_confidence(double raw) {
   if (!isfinite(raw)) {
      return MEMORY_IMPORT_DEFAULT_CONFIDENCE;
   }
   return raw < 0.0 ? 0.0f
                    : (raw > MEMORY_IMPORT_DEFAULT_CONFIDENCE ? MEMORY_IMPORT_DEFAULT_CONFIDENCE
                                                              : (float)raw);
}

/* Refuse the import with @p error (to the user) of kind @p reason (to the log). */
static void fail(import_t *imp, const char *reason, const char *error) {
   imp->reason = reason;
   imp->error = error;
}

static void set_error_count(import_t *imp, const char *reason, const char *fmt, int n) {
   snprintf(imp->error_buf, sizeof(imp->error_buf), fmt, n);
   fail(imp, reason, imp->error_buf);
}

/* @p src bounded to @p size bytes (with the NUL) on a character boundary and
 * made valid UTF-8 (heap); *shortened when it was cut. */
static char *bounded_copy(const char *src, size_t size, bool *shortened) {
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

/* A new row, zeroed, its index into *index_out; false when out of memory.
 * The arrays move as they grow: a row keeps no pointer into them. */
static bool add_row(import_t *imp, memory_import_row_kind_t kind, int *index_out) {
   if (imp->n == imp->cap) {
      const int grown = imp->cap ? imp->cap * 2 : IMPORT_ROWS_INITIAL;
      memory_db_import_row_t *rows = realloc(imp->rows, (size_t)grown * sizeof(*rows));
      if (!rows) {
         return false;
      }
      imp->rows = rows;
      row_extra_t *extra = realloc(imp->extra, (size_t)grown * sizeof(*extra));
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
   *index_out = i;
   return true;
}

/* The injection filter's verdict on @p text: a hit is kept, stored as outside
 * text so it can't replace clean rows or reach the user-memory block. */
static void filter_row(import_t *imp, int i, const char *text) {
   if (memory_filter_match(text)) {
      imp->extra[i].marked = true;
      if (!outside_is_tainted(imp->rows[i].outside)) {
         imp->rows[i].outside = OUTSIDE_DOCUMENT;
      }
   }
}

/* Fact @p text into row @p i, bounded to @p size. */
static void set_fact_text(import_t *imp, int i, const char *text, size_t size) {
   row_extra_t *x = &imp->extra[i];
   memory_db_import_row_t *row = &imp->rows[i];
   x->text = bounded_copy(text, size, &x->shortened);
   x->fold = x->text ? memory_text_fold(x->text) : NULL;
   if (!x->text || !x->fold || !x->fold[0]) {
      row->outcome = MEMORY_IMPORT_INVALID;
      return;
   }
   row->text = x->text;
   row->fold = x->fold;
   row->hash = memory_normalize_and_hash(x->text);
   if (x->shortened) {
      /* Also matched as given: a fact stored whole matches its whole text. */
      x->fold_full = memory_text_fold(text);
      if (!x->fold_full) {
         row->outcome = MEMORY_IMPORT_INVALID;
         return;
      }
      row->fold_full = x->fold_full;
      row->hash_full = memory_normalize_and_hash(text);
   }
   row->source = "explicit"; /* a literal: the row arrays move as they grow */
   filter_row(imp, i, x->text);
}

/* =============================================================================
 * Parsing
 * ============================================================================= */

static int64_t json_int64(json_object *obj, const char *key) {
   json_object *v = NULL;
   return json_object_object_get_ex(obj, key, &v) && json_object_is_type(v, json_type_int)
              ? json_object_get_int64(v)
              : 0;
}

static const char *json_str(json_object *obj, const char *key) {
   json_object *v = NULL;
   return json_object_object_get_ex(obj, key, &v) && json_object_is_type(v, json_type_string)
              ? json_object_get_string(v)
              : NULL;
}

/* The fields every row of a file may give: confidence, created_at (a time
 * before now), outside (a known kind). */
static void parse_common(import_t *imp, int i, json_object *item, int64_t now) {
   memory_db_import_row_t *row = &imp->rows[i];
   json_object *v = NULL;
   if (json_object_object_get_ex(item, "confidence", &v) &&
       (json_object_is_type(v, json_type_double) || json_object_is_type(v, json_type_int))) {
      row->confidence = clamp_confidence(json_object_get_double(v));
   }
   const int64_t created = json_int64(item, "created_at");
   if (created > 0 && created <= now) {
      row->created_at = created;
   }
   if (json_object_object_get_ex(item, "outside", &v) && json_object_is_type(v, json_type_int)) {
      const int64_t outside = json_object_get_int64(v);
      if (outside >= OUTSIDE_NONE && outside <= OUTSIDE_KIND_MAX) {
         row->outside = (int)outside;
      }
   }
}

static bool parse_fact(import_t *imp, json_object *item, int64_t now) {
   int i = 0;
   if (!add_row(imp, MEMORY_IMPORT_ROW_FACT, &i)) {
      return false;
   }
   const char *text = json_object_is_type(item, json_type_object) ? json_str(item, "fact_text")
                                                                  : NULL;
   if (!text || !text[0]) {
      imp->rows[i].outcome = MEMORY_IMPORT_INVALID;
      return true;
   }
   parse_common(imp, i, item, now);
   set_fact_text(imp, i, text, MEMORY_IMPORT_FILE_FACT_MAX);
   /* Exports before whole texts cut every fact to memory_fact_t's 511 bytes. */
   imp->rows[i].old_cut = strlen(text) == MEMORY_FACT_TEXT_MAX - 1;
   const char *source = json_str(item, "source");
   if (source && strcmp(source, "inferred") == 0) {
      imp->rows[i].source = "inferred";
   }
   const int64_t expires = json_int64(item, "expires_at");
   if (expires > 0 && imp->rows[i].outcome == MEMORY_IMPORT_PENDING) {
      imp->rows[i].expires_at = expires;
      /* Passed by the store's own rule: with expiry switched off a fact past
       * its expires_at is still current here, so it is matched and kept. */
      if (memory_db_fact_expiry_hidden(expires)) {
         imp->rows[i].outcome = MEMORY_IMPORT_EXPIRED;
      }
   }
   return true;
}

/* Preference @p category = @p value into row @p i, bounded to the field
 * limits and filtered; invalid when either is empty. */
static void set_preference(import_t *imp, int i, const char *category, const char *value) {
   memory_db_import_row_t *row = &imp->rows[i];
   row_extra_t *x = &imp->extra[i];
   row->source = "import";
   if (!category || !value || !category[0] || !value[0]) {
      row->outcome = MEMORY_IMPORT_INVALID;
      return;
   }
   x->category = bounded_copy(category, MEMORY_CATEGORY_MAX, &x->shortened);
   x->text = bounded_copy(value, MEMORY_PREF_VALUE_MAX, &x->shortened);
   if (!x->category || !x->text || !x->category[0] || !x->text[0]) {
      row->outcome = MEMORY_IMPORT_INVALID;
      return;
   }
   row->category = x->category;
   row->text = x->text;
   filter_row(imp, i, x->category);
   filter_row(imp, i, x->text);
}

static bool parse_preference(import_t *imp, json_object *item, int64_t now) {
   int i = 0;
   if (!add_row(imp, MEMORY_IMPORT_ROW_PREFERENCE, &i)) {
      return false;
   }
   const bool is_obj = json_object_is_type(item, json_type_object);
   if (is_obj) {
      parse_common(imp, i, item, now);
   }
   set_preference(imp, i, is_obj ? json_str(item, "category") : NULL,
                  is_obj ? json_str(item, "value") : NULL);
   const char *source = is_obj ? json_str(item, "source") : NULL;
   if (source && strcmp(source, "explicit") == 0) {
      imp->rows[i].source = "explicit";
   } else if (source && strcmp(source, "inferred") == 0) {
      imp->rows[i].source = "inferred";
   }
   return true;
}

/* A v1 file's entities and their relations: counted, not imported. */
static void count_graph(import_t *imp, json_object *root) {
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

/* @p key's array of @p root (NULL when absent); *bad when it isn't one. */
static json_object *json_list(json_object *root, const char *key, bool *bad) {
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

static void parse_json(import_t *imp, const char *body, size_t len) {
   json_tokener *tok = json_tokener_new();
   json_object *root = tok ? json_tokener_parse_ex(tok, body, (int)len) : NULL;
   const bool parsed = tok && json_tokener_get_error(tok) == json_tokener_success;
   json_tokener_free(tok);
   if (!parsed || !json_object_is_type(root, json_type_object)) {
      json_object_put(root);
      fail(imp, "not a DAWN file", ERR_NOT_DAWN);
      return;
   }
   json_object *v = NULL;
   const char *format = json_str(root, "format");
   const bool has_format = json_object_object_get_ex(root, "format", &v);
   const bool has_version = json_object_object_get_ex(root, "version", &v);
   const bool version_int = has_version && json_object_is_type(v, json_type_int);
   imp->version = version_int ? (int)json_object_get_int64(v) : IMPORT_FILE_VERSION;
   bool bad = (has_format && (!format || strcmp(format, "dawn_memory") != 0)) ||
              (has_version && !version_int) || imp->version < IMPORT_FILE_VERSION;
   json_object *facts = json_list(root, "facts", &bad);
   json_object *prefs = json_list(root, "preferences", &bad);
   bad = bad || (!facts && !prefs); /* an object with neither isn't a memory file */
   if (bad || imp->version > IMPORT_FILE_VERSION) {
      fail(imp, bad ? "not a DAWN file" : "newer version", bad ? ERR_NOT_DAWN : ERR_NEWER);
      json_object_put(root);
      return;
   }
   const size_t rows = (facts ? json_object_array_length(facts) : 0) +
                       (prefs ? json_object_array_length(prefs) : 0);
   if (rows > MEMORY_IMPORT_MAX_ROWS) {
      set_error_count(imp, "too many rows", ERR_TOO_MANY_ROWS_FMT, MEMORY_IMPORT_MAX_ROWS);
      json_object_put(root);
      return;
   }
   const int64_t now = (int64_t)time(NULL);
   const int64_t exported = json_int64(root, "exported_at");
   imp->exported_at = exported > 0 && exported <= now ? exported : 0;
   bool ok = true;
   for (size_t k = 0; ok && facts && k < json_object_array_length(facts); k++) {
      ok = parse_fact(imp, json_object_array_get_idx(facts, k), now);
   }
   for (size_t k = 0; ok && prefs && k < json_object_array_length(prefs); k++) {
      ok = parse_preference(imp, json_object_array_get_idx(prefs, k), now);
   }
   count_graph(imp, root);
   json_object_put(root);
   if (!ok) {
      fail(imp, "out of memory", "Out of memory");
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
 * preference's shape, "key: value" with a key of no spaces (the text export
 * writes them so), with the separator cut off to end it; else NULL: a line of
 * prose ("Prefers concise answers", "Prefers two editors: vim and emacs") is
 * a fact. */
static char *pref_category(char *line) {
   char *sep = strstr(line, IMPORT_TEXT_PREF_SEP);
   if (!sep || sep == line) {
      return NULL;
   }
   for (const char *c = line; c < sep; c++) {
      if (*c == ' ' || *c == '\t') {
         return NULL;
      }
   }
   *sep = '\0';
   return line;
}

/* Line @p line as a row: a fact, or under the preferences heading a
 * "key: value" line a preference. */
static void text_row(import_t *imp, int i, char *line, bool in_prefs, bool old_cut) {
   imp->rows[i].confidence = MEMORY_IMPORT_TEXT_CONFIDENCE;
   if (in_prefs && pref_category(line)) {
      imp->rows[i].kind = MEMORY_IMPORT_ROW_PREFERENCE;
      set_preference(imp, i, line, line + strlen(line) + strlen(IMPORT_TEXT_PREF_SEP));
      return;
   }
   /* DAWN's own export is matched exactly, its facts whole, as a JSON file's;
    * a pasted list also by near-duplicates, its lines cut to a fact's 511. */
   imp->rows[i].near_check = !imp->dawn_text;
   if (strlen(line) < IMPORT_TEXT_MIN_LEN) {
      imp->rows[i].outcome = MEMORY_IMPORT_INVALID;
   } else if (imp->dawn_text) {
      set_fact_text(imp, i, line, MEMORY_IMPORT_FILE_FACT_MAX);
      imp->rows[i].old_cut = old_cut;
   } else {
      set_fact_text(imp, i, line, MEMORY_FACT_TEXT_MAX);
   }
}

/* Whether @p body starts (after blank lines) with the text export's title. */
static bool is_dawn_text(const char *body, size_t len) {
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
static void parse_text(import_t *imp, const char *body, size_t len) {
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
         set_error_count(imp, "too many rows", ERR_TOO_MANY_ROWS_FMT, MEMORY_IMPORT_MAX_ROWS);
         break;
      }
      if (!imp->dawn_text && imp->n >= MEMORY_IMPORT_MAX_TEXT_LINES) {
         set_error_count(imp, "too many lines", ERR_TOO_MANY_LINES_FMT,
                         MEMORY_IMPORT_MAX_TEXT_LINES);
         break;
      }
      int i = 0;
      char *line = add_row(imp, MEMORY_IMPORT_ROW_FACT, &i) ? malloc((size_t)(e - s) + 1) : NULL;
      if (!line) {
         fail(imp, "out of memory", "Out of memory");
         break;
      }
      memcpy(line, s, (size_t)(e - s));
      line[e - s] = '\0';
      /* Text exports before whole texts cut a fact at 511 bytes, as the JSON
       * did.  Measured before the trailing spaces went: a cut can end on one. */
      const bool old_cut = (size_t)(untrimmed_end - s) == MEMORY_FACT_TEXT_MAX - 1;
      text_row(imp, i, line, in_prefs, old_cut);
      free(line);
   }
}

/* =============================================================================
 * Planning: repeats within the file, forget records
 * ============================================================================= */

typedef struct {
   int kind;
   const char *key; /* a fact's folded text, a preference's category */
   int index;
} repeat_key_t;

static int cmp_repeat(const void *a, const void *b) {
   const repeat_key_t *ka = a;
   const repeat_key_t *kb = b;
   if (ka->kind != kb->kind) {
      return ka->kind - kb->kind;
   }
   const int c = strcmp(ka->key, kb->key);
   return c ? c : (ka->index > kb->index) - (ka->index < kb->index);
}

/* Each later row with the text (a fact) or category (a preference) of an
 * earlier one is decided by the first. */
static bool mark_repeats(import_t *imp) {
   repeat_key_t *keys = malloc((size_t)(imp->n ? imp->n : 1) * sizeof(*keys));
   if (!keys) {
      return false;
   }
   int m = 0;
   for (int i = 0; i < imp->n; i++) {
      const memory_db_import_row_t *row = &imp->rows[i];
      if (row->outcome == MEMORY_IMPORT_PENDING) {
         keys[m++] = (repeat_key_t){
            .kind = (int)row->kind,
            .key = row->kind == MEMORY_IMPORT_ROW_FACT ? row->fold : row->category,
            .index = i,
         };
      }
   }
   qsort(keys, (size_t)m, sizeof(*keys), cmp_repeat);
   for (int k = 1; k < m; k++) {
      if (keys[k].kind == keys[k - 1].kind && strcmp(keys[k].key, keys[k - 1].key) == 0) {
         const memory_db_import_row_t *prev = &imp->rows[keys[k - 1].index];
         imp->rows[keys[k].index].first = prev->first ? prev->first : prev;
      }
   }
   free(keys);
   return true;
}

/* Whether @p hay contains @p needle, ASCII case aside (as SQL LIKE). */
static bool contains_ci(const char *hay, const char *needle) {
   const size_t n = strlen(needle);
   const size_t h = strlen(hay);
   for (size_t i = 0; i + n <= h; i++) {
      if (strncasecmp(hay + i, needle, n) == 0) {
         return true;
      }
   }
   return false;
}

/* A pasted line that is a near-duplicate of an earlier one (the same
 * normalized hash, or contained in it at the near-duplicate threshold, the
 * check made against stored facts) is decided by it, so a preview (nothing
 * written) and a commit (the earlier one stored) agree.  At most
 * MEMORY_IMPORT_MAX_TEXT_LINES lines, so the pairwise pass stays small. */
static bool mark_near_repeats(import_t *imp) {
   int *primary = malloc((size_t)(imp->n ? imp->n : 1) * sizeof(int));
   if (!primary) {
      return false;
   }
   int m = 0;
   for (int i = 0; i < imp->n; i++) {
      memory_db_import_row_t *row = &imp->rows[i];
      if (!row->near_check || row->outcome != MEMORY_IMPORT_PENDING || row->first) {
         continue;
      }
      for (int k = 0; k < m; k++) {
         const memory_db_import_row_t *earlier = &imp->rows[primary[k]];
         if (earlier->hash == row->hash ||
             (contains_ci(earlier->text, row->text) &&
              memory_is_duplicate(row->text, earlier->text, MEMORY_SIMILARITY_THRESHOLD))) {
            row->first = earlier;
            row->first_near = true;
            break;
         }
      }
      if (!row->first) {
         primary[m++] = i;
      }
   }
   free(primary);
   return true;
}

static int cmp_forget(const void *a, const void *b) {
   return strcmp(((const forget_entry_t *)a)->fold, ((const forget_entry_t *)b)->fold);
}

/* The forget records made after the file (all, for pasted text or a file
 * without a time), each fact row given those naming it. */
/* A row at the old export's cut: a forget record longer than the cut whose
 * text starts with the row's bytes (the fact the row was cut from), or NULL. */
static const forget_entry_t *cut_forget(const import_t *imp, const memory_db_import_row_t *row) {
   const size_t len = memory_import_cut_prefix_len(row->text);
   for (int k = 0; k < imp->n_forgets; k++) {
      const char *text = imp->forgets[k].text;
      if (strlen(text) > MEMORY_FACT_TEXT_MAX - 1 && memcmp(text, row->text, len) == 0) {
         return &imp->forgets[k];
      }
   }
   return NULL;
}

static bool load_forgets(import_t *imp) {
   memory_forgotten_text_t *list = NULL;
   int count = 0;
   const int64_t since = imp->json && imp->exported_at > 0 ? imp->exported_at : 1;
   if (memory_db_forgotten_texts(imp->opts->user_id, since, &list, &count) != MEMORY_DB_SUCCESS) {
      return false;
   }
   bool ok = true;
   if (count > 0) {
      imp->forgets = calloc((size_t)count, sizeof(*imp->forgets));
      imp->forget_ids = calloc((size_t)count, sizeof(*imp->forget_ids));
      ok = imp->forgets && imp->forget_ids;
   }
   for (int k = 0; ok && k < count; k++) {
      char *fold = memory_text_fold(list[k].text);
      if (fold && fold[0]) {
         imp->forgets[imp->n_forgets].fold = fold;
         imp->forgets[imp->n_forgets].text = list[k].text; /* taken */
         list[k].text = NULL;
         imp->forgets[imp->n_forgets++].id = list[k].id;
      } else {
         free(fold);
      }
   }
   memory_db_forgotten_texts_free(list, count);
   if (!ok) {
      return false;
   }
   if (imp->n_forgets == 0) {
      return true;
   }
   qsort(imp->forgets, (size_t)imp->n_forgets, sizeof(*imp->forgets), cmp_forget);
   for (int k = 0; k < imp->n_forgets; k++) {
      imp->forget_ids[k] = imp->forgets[k].id;
   }
   for (int i = 0; i < imp->n; i++) {
      memory_db_import_row_t *row = &imp->rows[i];
      if (row->kind != MEMORY_IMPORT_ROW_FACT || row->outcome != MEMORY_IMPORT_PENDING) {
         continue;
      }
      /* As stored, or (a line cut to fit) as given: a forgotten long fact
       * is recognised whole. */
      const char *fold = row->fold;
      forget_entry_t key = { .fold = (char *)fold };
      const forget_entry_t *hit = bsearch(&key, imp->forgets, (size_t)imp->n_forgets,
                                          sizeof(*imp->forgets), cmp_forget);
      if (!hit && row->fold_full) {
         fold = row->fold_full;
         key.fold = (char *)fold;
         hit = bsearch(&key, imp->forgets, (size_t)imp->n_forgets, sizeof(*imp->forgets),
                       cmp_forget);
      }
      if (!hit && row->old_cut) {
         hit = cut_forget(imp, row);
         fold = hit ? hit->fold : NULL;
      }
      if (!hit) {
         continue;
      }
      int lo = (int)(hit - imp->forgets);
      int hi = lo + 1;
      while (lo > 0 && strcmp(imp->forgets[lo - 1].fold, fold) == 0) {
         lo--;
      }
      while (hi < imp->n_forgets && strcmp(imp->forgets[hi].fold, fold) == 0) {
         hi++;
      }
      row->forget_ids = &imp->forget_ids[lo];
      row->n_forget_ids = hi - lo;
   }
   return true;
}

/* =============================================================================
 * Applying, chunk by chunk
 * ============================================================================= */

/* Keyword-index stems for the chunk's facts still to decide, made before the
 * lock is taken (the stemmer's mutex stays a leaf). */
static void stem_chunk(import_t *imp, int from, int to) {
   for (int i = from; i < to; i++) {
      memory_db_import_row_t *row = &imp->rows[i];
      if (row->kind != MEMORY_IMPORT_ROW_FACT || row->outcome != MEMORY_IMPORT_PENDING) {
         continue;
      }
      imp->extra[i].stems = malloc(MEMORY_FACT_STEMS_MAX);
      if (imp->extra[i].stems) {
         imp->extra[i].stems[0] = '\0';
         (void)memory_stem_string(row->text, imp->extra[i].stems, MEMORY_FACT_STEMS_MAX);
      }
      row->stems = imp->extra[i].stems ? imp->extra[i].stems : "";
   }
}

static void free_stems(import_t *imp, int from, int to) {
   for (int i = from; i < to; i++) {
      free(imp->extra[i].stems);
      imp->extra[i].stems = NULL;
      imp->rows[i].stems = NULL;
   }
}

static void apply(import_t *imp) {
   const memory_import_opts_t *o = imp->opts;
   const int chunk = imp->json || imp->dawn_text ? MEMORY_IMPORT_CHUNK_ROWS
                                                 : MEMORY_IMPORT_TEXT_CHUNK_ROWS;
   imp->applied = 0;
   for (int from = 0; from < imp->n; from += chunk) {
      const int to = imp->n - from > chunk ? from + chunk : imp->n;
      if (from > 0) {
         if (memory_extraction_stopping()) {
            imp->stopped = true; /* the daemon is stopping */
            return;
         }
         usleep(MEMORY_IMPORT_CHUNK_PAUSE_MS * 1000);
      }
      if (o->commit) {
         stem_chunk(imp, from, to);
      }
      const int rc = memory_db_import_rows(o->user_id, o->commit, o->include_forgotten,
                                           &imp->rows[from], to - from);
      free_stems(imp, from, to);
      if (rc != MEMORY_DB_SUCCESS) {
         imp->stopped = true;
         return;
      }
      imp->applied = to;
   }
}

/* =============================================================================
 * The report
 * ============================================================================= */

typedef struct {
   int added, known, kept_current, forgotten, expired, shortened, marked_outside, invalid, failed;
} import_counts_t;

static json_object *counts_json(const import_counts_t *c) {
   json_object *o = json_object_new_object();
   json_object_object_add(o, "added", json_object_new_int(c->added));
   json_object_object_add(o, "known", json_object_new_int(c->known));
   json_object_object_add(o, "kept_current", json_object_new_int(c->kept_current));
   json_object_object_add(o, "forgotten", json_object_new_int(c->forgotten));
   json_object_object_add(o, "expired", json_object_new_int(c->expired));
   json_object_object_add(o, "shortened", json_object_new_int(c->shortened));
   json_object_object_add(o, "marked_outside", json_object_new_int(c->marked_outside));
   json_object_object_add(o, "invalid", json_object_new_int(c->invalid));
   json_object_object_add(o, "failed", json_object_new_int(c->failed));
   return o;
}

static void count_row(import_counts_t *c, const memory_db_import_row_t *row, const row_extra_t *x) {
   switch (row->outcome) {
      case MEMORY_IMPORT_ADDED:
         c->added++;
         c->shortened += x->shortened;
         c->marked_outside += x->marked;
         break;
      case MEMORY_IMPORT_KNOWN:
         c->known++;
         break;
      case MEMORY_IMPORT_KEPT_CURRENT:
         c->kept_current++;
         break;
      case MEMORY_IMPORT_FORGOTTEN:
         c->forgotten++;
         break;
      case MEMORY_IMPORT_EXPIRED:
         c->expired++;
         break;
      case MEMORY_IMPORT_INVALID:
         c->invalid++;
         break;
      case MEMORY_IMPORT_FAILED:
         c->failed++;
         break;
      case MEMORY_IMPORT_PENDING:
         break;
   }
}

/* Append @p item to @p list while it has room (else drop it); *total counts
 * every one. */
static void list_add(json_object *list, int *total, json_object *item) {
   (*total)++;
   if (json_object_array_length(list) < MEMORY_IMPORT_LIST_MAX) {
      json_object_array_add(list, item);
   } else {
      json_object_put(item);
   }
}

static json_object *row_item(const memory_db_import_row_t *row, const char *key, const char *val) {
   json_object *o = json_object_new_object();
   const bool fact = row->kind == MEMORY_IMPORT_ROW_FACT;
   json_object_object_add(o, "kind", json_object_new_string(fact ? "fact" : "preference"));
   if (!fact) {
      json_object_object_add(o, "category", json_object_new_string(row->category));
   }
   json_object_object_add(o, "text", json_object_new_string(row->text));
   if (key) {
      json_object_object_add(o, key, json_object_new_string(val ? val : ""));
   }
   return o;
}

typedef struct {
   json_object *kept_current;
   json_object *forgotten;
   json_object *marked_outside;
   json_object *near_duplicates;
   json_object *sample;
   json_object *new_preferences;
   int n_kept_current, n_forgotten, n_marked_outside, n_near_duplicates, n_new_preferences;
} import_lists_t;

static void list_row(import_lists_t *l, const memory_db_import_row_t *row, const row_extra_t *x) {
   if (row->repeat) {
      return; /* listed with its first */
   }
   const bool added = row->outcome == MEMORY_IMPORT_ADDED;
   if (row->outcome == MEMORY_IMPORT_KEPT_CURRENT) {
      list_add(l->kept_current, &l->n_kept_current, row_item(row, "current", row->current));
   } else if (row->outcome == MEMORY_IMPORT_KNOWN && row->near) {
      list_add(l->near_duplicates, &l->n_near_duplicates, row_item(row, "matched", row->current));
   }
   if (row->n_forget_ids > 0 && (added || row->outcome == MEMORY_IMPORT_FORGOTTEN)) {
      list_add(l->forgotten, &l->n_forgotten, row_item(row, NULL, NULL));
   }
   if (added && row->kind == MEMORY_IMPORT_ROW_PREFERENCE) {
      list_add(l->new_preferences, &l->n_new_preferences, row_item(row, NULL, NULL));
   }
   if (added && x->marked) {
      list_add(l->marked_outside, &l->n_marked_outside, row_item(row, NULL, NULL));
   }
   if (added && row->kind == MEMORY_IMPORT_ROW_FACT &&
       json_object_array_length(l->sample) < MEMORY_IMPORT_SAMPLE_MAX) {
      json_object *o = json_object_new_object();
      json_object_object_add(o, "text", json_object_new_string(row->text));
      json_object_object_add(o, "outside",
                             json_object_new_boolean(outside_is_tainted(row->outside)));
      json_object_array_add(l->sample, o);
   }
}

static json_object *build_report(import_t *imp,
                                 import_counts_t *facts_out,
                                 import_counts_t *prefs_out) {
   json_object *r = json_object_new_object();
   if (!r) {
      return NULL;
   }
   json_object_object_add(r, "format",
                          json_object_new_string(imp->json        ? "json"
                                                 : imp->dawn_text ? "dawn_text"
                                                                  : "text"));
   json_object_object_add(r, "include_forgotten",
                          json_object_new_boolean(imp->opts->include_forgotten));
   if (imp->error) {
      json_object_object_add(r, "success", json_object_new_boolean(0));
      json_object_object_add(r, "error", json_object_new_string(imp->error));
      return r;
   }
   import_counts_t *facts = facts_out;
   import_counts_t *prefs = prefs_out;
   import_lists_t l = {
      .kept_current = json_object_new_array(),
      .forgotten = json_object_new_array(),
      .marked_outside = json_object_new_array(),
      .near_duplicates = json_object_new_array(),
      .sample = json_object_new_array(),
      .new_preferences = json_object_new_array(),
   };
   for (int i = 0; i < imp->applied; i++) {
      const memory_db_import_row_t *row = &imp->rows[i];
      count_row(row->kind == MEMORY_IMPORT_ROW_FACT ? facts : prefs, row, &imp->extra[i]);
      list_row(&l, row, &imp->extra[i]);
   }
   json_object_object_add(r, "success", json_object_new_boolean(!imp->stopped));
   if (imp->stopped) {
      char msg[96];
      snprintf(msg, sizeof(msg), ERR_STOPPED_FMT, imp->applied, imp->n);
      json_object_object_add(r, "error", json_object_new_string(msg));
      json_object_object_add(r, "stopped", json_object_new_boolean(1));
      json_object_object_add(r, "applied", json_object_new_int(imp->applied));
      json_object_object_add(r, "total", json_object_new_int(imp->n));
   }
   if (imp->json) {
      json_object_object_add(r, "version", json_object_new_int(imp->version));
      if (imp->exported_at > 0) {
         json_object_object_add(r, "exported_at", json_object_new_int64(imp->exported_at));
      }
      if (imp->entities > 0 || imp->relations > 0) {
         json_object *ni = json_object_new_object();
         json_object_object_add(ni, "entities", json_object_new_int(imp->entities));
         json_object_object_add(ni, "relations", json_object_new_int(imp->relations));
         json_object_object_add(r, "not_imported", ni);
      }
   }
   json_object_object_add(r, "facts", counts_json(facts));
   json_object_object_add(r, "preferences", counts_json(prefs));
   json_object *attention = json_object_new_object();
   json_object_object_add(attention, "kept_current", l.kept_current);
   json_object_object_add(attention, "forgotten", l.forgotten);
   json_object_object_add(attention, "marked_outside", l.marked_outside);
   json_object_object_add(attention, "near_duplicates", l.near_duplicates);
   json_object_object_add(attention, "new_preferences", l.new_preferences);
   json_object *totals = json_object_new_object();
   json_object_object_add(totals, "kept_current", json_object_new_int(l.n_kept_current));
   json_object_object_add(totals, "forgotten", json_object_new_int(l.n_forgotten));
   json_object_object_add(totals, "marked_outside", json_object_new_int(l.n_marked_outside));
   json_object_object_add(totals, "near_duplicates", json_object_new_int(l.n_near_duplicates));
   json_object_object_add(totals, "new_preferences", json_object_new_int(l.n_new_preferences));
   json_object_object_add(attention, "totals", totals);
   json_object_object_add(r, "attention", attention);
   json_object_object_add(r, "sample", l.sample);
   return r;
}

/* One line per run, counts only (never the file's text). */
static void log_run(const import_t *imp, const import_counts_t *f, const import_counts_t *p) {
   const char *what = imp->opts->commit ? "commit" : "preview";
   const char *format = imp->json ? "json" : imp->dawn_text ? "dawn_text" : "text";
   if (imp->error) {
      OLOG_INFO("memory_import: user %d %s %s refused: %s (%d rows read)", imp->opts->user_id, what,
                format, imp->reason ? imp->reason : "error", imp->n);
      return;
   }
   OLOG_INFO("memory_import: user %d %s %s rows %d/%d%s facts add %d known %d kept %d forg %d "
             "exp %d outside %d inv %d fail %d prefs add %d known %d kept %d outside %d inv %d "
             "fail %d",
             imp->opts->user_id, what, format, imp->applied, imp->n, imp->stopped ? " stopped" : "",
             f->added, f->known, f->kept_current, f->forgotten, f->expired, f->marked_outside,
             f->invalid, f->failed, p->added, p->known, p->kept_current, p->marked_outside,
             p->invalid, p->failed);
}

static void import_free(import_t *imp) {
   for (int i = 0; i < imp->n; i++) {
      free(imp->extra[i].text);
      free(imp->extra[i].category);
      free(imp->extra[i].fold);
      free(imp->extra[i].fold_full);
      free(imp->extra[i].stems);
      free(imp->rows[i].current);
   }
   for (int k = 0; k < imp->n_forgets; k++) {
      free(imp->forgets[k].fold);
      free(imp->forgets[k].text);
   }
   free(imp->forgets);
   free(imp->forget_ids);
   free(imp->rows);
   free(imp->extra);
}

/* Plan and apply; *held when the user's extraction is held (commit). */
static void run(import_t *imp, bool *held) {
   if (!mark_repeats(imp) || !mark_near_repeats(imp)) {
      fail(imp, "out of memory", "Out of memory");
      return;
   }
   if (imp->opts->commit) {
      /* No extraction of the user's writes memory while this matches and writes. */
      if (!memory_extraction_hold_user(imp->opts->user_id, MEMORY_FORGET_WAIT_SEC)) {
         fail(imp, "hold timeout", ERR_BUSY);
         return;
      }
      *held = true;
   }
   if (!load_forgets(imp)) {
      fail(imp, "read failed", "Couldn't read your memory; nothing was imported.");
      return;
   }
   apply(imp);
}

json_object *memory_import_run(const memory_import_opts_t *opts,
                               const char *body,
                               size_t len,
                               int *added_out) {
   import_t imp = { .opts = opts };
   if (!body) {
      len = 0; /* no body is an empty one, whatever length came with it */
      body = "";
   }
   const size_t bom = strlen(IMPORT_UTF8_BOM);
   if (len >= bom && memcmp(body, IMPORT_UTF8_BOM, bom) == 0) {
      body += bom;
      len -= bom;
   }
   size_t lead = 0;
   while (lead < len &&
          (body[lead] == ' ' || body[lead] == '\t' || body[lead] == '\r' || body[lead] == '\n')) {
      lead++;
   }
   imp.json = opts->format == MEMORY_IMPORT_FORMAT_JSON ||
              (opts->format == MEMORY_IMPORT_FORMAT_AUTO && lead < len && body[lead] == '{');
   imp.dawn_text = !imp.json && is_dawn_text(body, len);
   if (opts->user_id <= 0) {
      fail(&imp, "no user", "Not signed in");
   } else if (lead == len) {
      fail(&imp, "empty", ERR_EMPTY);
   } else if (len > MEMORY_IMPORT_MAX_BYTES) {
      fail(&imp, "too large", "File too large");
   } else if (imp.json) {
      parse_json(&imp, body, len);
   } else {
      parse_text(&imp, body, len);
   }

   bool held = false;
   if (!imp.error) {
      run(&imp, &held);
   }
   if (held) {
      memory_extraction_release_user(opts->user_id);
   }
   import_counts_t facts = { 0 };
   import_counts_t prefs = { 0 };
   json_object *report = build_report(&imp, &facts, &prefs);
   if (added_out) {
      *added_out = facts.added + prefs.added;
   }
   log_run(&imp, &facts, &prefs);

   if (opts->commit && !imp.error) {
      int facts_added = 0;
      for (int i = 0; i < imp.applied; i++) {
         facts_added += imp.rows[i].kind == MEMORY_IMPORT_ROW_FACT &&
                        imp.rows[i].outcome == MEMORY_IMPORT_ADDED;
      }
      if (facts_added > 0 && !memory_extraction_stopping()) {
         /* Stored without embeddings: the backfill embeds them (embedding
          * thousands inline would hold the worker for minutes).  Not while the
          * daemon stops: the caches may be gone, and the startup sweep embeds
          * what is missing. */
         memory_embeddings_invalidate_cache_for_user(opts->user_id);
         memory_embeddings_request_backfill(opts->user_id);
      }
   }
   import_free(&imp);
   return report;
}
