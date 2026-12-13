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
 * Memory import: a DAWN memory file or pasted text, parsed into rows
 * (memory_import_parse.c), planned (forget records, repeats within the file),
 * matched and written chunk by chunk (memory_db_import.c), and reported row
 * by row (memory_import_report.c).
 */

#define MEMORY_IMPORT_INTERNAL_ALLOWED
#include "memory/memory_import.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

#include "dawn_error.h"
#include "logging.h"
#include "memory/memory_db.h"
#include "memory/memory_db_import.h"
#include "memory/memory_embed_backfill.h"
#include "memory/memory_embeddings_internal.h"
#include "memory/memory_extraction.h"
#include "memory/memory_forget.h"
#include "memory/memory_import_internal.h"
#include "memory/memory_similarity.h"
#include "memory/memory_stem.h"

/* A UTF-8 byte order mark, which some editors put before a file's text. */
#define IMPORT_UTF8_BOM "\xEF\xBB\xBF"
#define ERR_EMPTY "Empty file"
#define ERR_BUSY "Memory is still being saved; try again in a minute."

/* A forget record, by folded text. */
typedef struct memory_import_forget {
   char *fold;
   char *text; /* as stored: an old export's cut row is matched by its first bytes */
   int64_t id;
} forget_entry_t;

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
static bool mark_repeats(memory_import_state_t *imp) {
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
            .key = row->kind == MEMORY_IMPORT_ROW_FACT ? row->fact.fold : row->pref.category,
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
static bool mark_near_repeats(memory_import_state_t *imp) {
   int *primary = malloc((size_t)(imp->n ? imp->n : 1) * sizeof(int));
   if (!primary) {
      return false;
   }
   int m = 0;
   for (int i = 0; i < imp->n; i++) {
      memory_db_import_row_t *row = &imp->rows[i];
      if (row->kind != MEMORY_IMPORT_ROW_FACT || !row->fact.near_check ||
          row->outcome != MEMORY_IMPORT_PENDING || row->first) {
         continue;
      }
      for (int k = 0; k < m; k++) {
         const memory_db_import_row_t *earlier = &imp->rows[primary[k]];
         if (earlier->fact.hash == row->fact.hash ||
             (contains_ci(earlier->fact.text, row->fact.text) &&
              memory_is_duplicate(row->fact.text, earlier->fact.text,
                                  MEMORY_SIMILARITY_THRESHOLD))) {
            row->first = earlier;
            row->fact.first_near = true;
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
static const forget_entry_t *cut_forget(const memory_import_state_t *imp,
                                        const memory_db_import_row_t *row) {
   const size_t len = memory_import_cut_prefix_len(row->fact.text);
   for (int k = 0; k < imp->n_forgets; k++) {
      const char *text = imp->forgets[k].text;
      if (strlen(text) > MEMORY_FACT_TEXT_MAX - 1 && memcmp(text, row->fact.text, len) == 0) {
         return &imp->forgets[k];
      }
   }
   return NULL;
}

static bool load_forgets(memory_import_state_t *imp) {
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
      const char *fold = row->fact.fold;
      forget_entry_t key = { .fold = (char *)fold };
      const forget_entry_t *hit = bsearch(&key, imp->forgets, (size_t)imp->n_forgets,
                                          sizeof(*imp->forgets), cmp_forget);
      if (!hit && row->fact.fold_full) {
         fold = row->fact.fold_full;
         key.fold = (char *)fold;
         hit = bsearch(&key, imp->forgets, (size_t)imp->n_forgets, sizeof(*imp->forgets),
                       cmp_forget);
      }
      if (!hit && row->fact.old_cut) {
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
      row->fact.forget_ids = &imp->forget_ids[lo];
      row->fact.n_forget_ids = hi - lo;
   }
   return true;
}

/* =============================================================================
 * Applying, chunk by chunk
 * ============================================================================= */

/* Keyword-index stems for the chunk's facts still to decide, made before the
 * lock is taken (the stemmer's mutex stays a leaf). */
static void stem_chunk(memory_import_state_t *imp, int from, int to) {
   for (int i = from; i < to; i++) {
      memory_db_import_row_t *row = &imp->rows[i];
      if (row->kind != MEMORY_IMPORT_ROW_FACT || row->outcome != MEMORY_IMPORT_PENDING) {
         continue;
      }
      imp->extra[i].stems = malloc(MEMORY_FACT_STEMS_MAX);
      if (imp->extra[i].stems) {
         imp->extra[i].stems[0] = '\0';
         (void)memory_stem_string(row->fact.text, imp->extra[i].stems, MEMORY_FACT_STEMS_MAX);
      }
      row->fact.stems = imp->extra[i].stems ? imp->extra[i].stems : "";
   }
}

static void free_stems(memory_import_state_t *imp, int from, int to) {
   for (int i = from; i < to; i++) {
      free(imp->extra[i].stems);
      imp->extra[i].stems = NULL;
      if (imp->rows[i].kind == MEMORY_IMPORT_ROW_FACT) {
         imp->rows[i].fact.stems = NULL;
      }
   }
}

static void apply(memory_import_state_t *imp) {
   const memory_import_opts_t *o = imp->opts;
   const memory_db_import_opts_t db_opts = {
      .commit = o->commit,
      .restore_forgotten = o->include_forgotten,
   };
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
      const int rc = memory_db_import_rows(o->user_id, &db_opts, &imp->rows[from], to - from);
      free_stems(imp, from, to);
      if (rc != MEMORY_DB_SUCCESS) {
         imp->stopped = true;
         return;
      }
      imp->applied = to;
   }
}

static void import_free(memory_import_state_t *imp) {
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
static void run(memory_import_state_t *imp, bool *held) {
   if (!mark_repeats(imp) || !mark_near_repeats(imp)) {
      memory_import_fail(imp, "out of memory", "Out of memory");
      return;
   }
   if (imp->opts->commit) {
      /* No extraction of the user's writes memory while this matches and writes. */
      if (!memory_extraction_hold_user(imp->opts->user_id, MEMORY_FORGET_WAIT_SEC)) {
         memory_import_fail(imp, "hold timeout", ERR_BUSY);
         return;
      }
      *held = true;
   }
   if (!load_forgets(imp)) {
      memory_import_fail(imp, "read failed", "Couldn't read your memory; nothing was imported.");
      return;
   }
   apply(imp);
}

json_object *memory_import_run(const memory_import_opts_t *opts,
                               const char *body,
                               size_t len,
                               int *added_out) {
   memory_import_state_t imp = { .opts = opts };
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
   imp.dawn_text = !imp.json && memory_import_is_dawn_text(body, len);
   if (opts->user_id <= 0) {
      memory_import_fail(&imp, "no user", "Not signed in");
   } else if (lead == len) {
      memory_import_fail(&imp, "empty", ERR_EMPTY);
   } else if (len > MEMORY_IMPORT_MAX_BYTES) {
      memory_import_fail(&imp, "too large", "File too large");
   } else if (imp.json) {
      memory_import_parse_json(&imp, body, len);
   } else {
      memory_import_parse_text(&imp, body, len);
   }

   bool held = false;
   if (!imp.error) {
      run(&imp, &held);
   }
   if (held) {
      memory_extraction_release_user(opts->user_id);
   }
   memory_import_counts_t facts = { 0 };
   memory_import_counts_t prefs = { 0 };
   json_object *report = memory_import_build_report(&imp, &facts, &prefs);
   if (added_out) {
      *added_out = facts.added + prefs.added;
   }
   memory_import_log_run(&imp, &facts, &prefs);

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
