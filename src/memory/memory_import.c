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
 * (memory_import_parse.c), planned (memory_import_plan.c: references, repeats
 * within the file; here: forget records), matched and written chunk by chunk
 * (memory_db_import.c, memory_db_import_graph.c), and reported row by row
 * (memory_import_report.c).  A version 2 file is applied kind by kind:
 * entities, their alias links, facts (keepers first), their merge links,
 * preferences, summaries, relations, contacts.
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
#include "memory/memory_db_entities.h"
#include "memory/memory_db_import.h"
#include "memory/memory_embed_backfill.h"
#include "memory/memory_embeddings.h"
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

/* The file format whose lists are every kind of row. */
#define IMPORT_FULL_VERSION 2

/* A forget record, by folded text. */
typedef struct memory_import_forget {
   char *fold;
   char *text; /* as stored: an old export's cut row is matched by its first bytes */
   int64_t id;
} forget_entry_t;

/* =============================================================================
 * Planning: near-duplicates within a paste, forget records
 * ============================================================================= */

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

/* Rows [@p from, @p to) in chunks of @p chunk, each in one hold of the
 * database lock; *chunks counts the chunks so far (each after the first
 * waits a moment, and none starts while the daemon stops).  false when the
 * import stopped. */
static bool apply_range(memory_import_state_t *imp, int from, int to, int chunk, int *chunks) {
   const memory_import_opts_t *o = imp->opts;
   for (int at = from; at < to; at += chunk) {
      const int end = to - at > chunk ? at + chunk : to;
      if ((*chunks)++ > 0) {
         if (memory_extraction_stopping()) {
            imp->stopped = true; /* the daemon is stopping */
            return false;
         }
         usleep(MEMORY_IMPORT_CHUNK_PAUSE_MS * 1000);
      }
      if (o->commit) {
         stem_chunk(imp, at, end);
      }
      const memory_db_import_opts_t db_opts = {
         .commit = o->commit,
         .restore_forgotten = o->include_forgotten,
         .first_index = at,
      };
      const int rc = memory_db_import_rows(o->user_id, &db_opts, &imp->rows[at], end - at);
      free_stems(imp, at, end);
      if (rc != MEMORY_DB_SUCCESS) {
         imp->stopped = true;
         return false;
      }
      imp->applied = end;
   }
   return true;
}

/* The rows of @p kind: [*from, *to) (a version 2 file keeps each kind's rows
 * together, in apply order). */
static void kind_range(const memory_import_state_t *imp,
                       memory_import_row_kind_t kind,
                       int *from,
                       int *to) {
   *from = imp->applied;
   *to = *from;
   while (*to < imp->n && imp->rows[*to].kind == kind) {
      (*to)++;
   }
}

/* Entities this import added that the file names as aliases: linked (a
 * preview counts them linked), and every entity's alias class set.  false
 * when out of memory. */
static bool link_aliases(memory_import_state_t *imp, int from, int to) {
   const int span = to - from ? to - from : 1;
   int64_t(*pairs)[2] = malloc((size_t)span * sizeof(*pairs));
   int *rows = malloc((size_t)span * sizeof(*rows));
   bool *linked = malloc((size_t)span * sizeof(*linked));
   if (!pairs || !rows || !linked) {
      free(pairs);
      free(rows);
      free(linked);
      return false;
   }
   const int n = memory_import_alias_pairs(imp, from, to, pairs, rows);
   if (imp->opts->commit) {
      if (memory_db_import_alias_links(imp->opts->user_id, (const int64_t(*)[2])pairs, n, linked) !=
          MEMORY_DB_SUCCESS) {
         OLOG_WARNING("memory_import: user %d alias links not made", imp->opts->user_id);
      }
   } else {
      for (int k = 0; k < n; k++) {
         linked[k] = true;
      }
   }
   memory_import_set_roots(imp, from, to, rows, linked, n);
   free(pairs);
   free(rows);
   free(linked);
   return true;
}

/* Facts this import added point at the facts they were merged from.  false
 * when out of memory. */
static bool link_facts(memory_import_state_t *imp, int from, int to) {
   if (!imp->opts->commit || to <= from) {
      return true;
   }
   int64_t(*pairs)[2] = malloc((size_t)(to - from) * sizeof(*pairs));
   if (!pairs) {
      return false;
   }
   int n = 0;
   for (int i = from; i < to; i++) {
      const memory_db_import_row_t *row = &imp->rows[i];
      const memory_db_import_row_t *merged = row->fact.merged_from;
      if (row->outcome == MEMORY_IMPORT_ADDED && !row->repeat && row->local_id > 0 && merged &&
          merged->local_id > 0 &&
          (merged->outcome == MEMORY_IMPORT_ADDED || merged->outcome == MEMORY_IMPORT_KNOWN ||
           merged->outcome == MEMORY_IMPORT_KEPT_CURRENT)) {
         pairs[n][0] = row->local_id;
         pairs[n++][1] = merged->local_id;
      }
   }
   if (memory_db_import_fact_links(imp->opts->user_id, (const int64_t(*)[2])pairs, n) !=
       MEMORY_DB_SUCCESS) {
      OLOG_WARNING("memory_import: user %d merge links not made", imp->opts->user_id);
   }
   free(pairs);
   return true;
}

/* A version 2 file: kind by kind, with the links between. */
static void apply_full(memory_import_state_t *imp, int *chunks) {
   static const memory_import_row_kind_t k_order[] = {
      MEMORY_IMPORT_ROW_ENTITY,  MEMORY_IMPORT_ROW_FACT,     MEMORY_IMPORT_ROW_PREFERENCE,
      MEMORY_IMPORT_ROW_SUMMARY, MEMORY_IMPORT_ROW_RELATION, MEMORY_IMPORT_ROW_CONTACT,
   };
   for (size_t k = 0; k < sizeof(k_order) / sizeof(k_order[0]); k++) {
      int from = 0;
      int to = 0;
      kind_range(imp, k_order[k], &from, &to);
      bool ok = (k_order[k] != MEMORY_IMPORT_ROW_RELATION ||
                 memory_import_plan_relations(imp, from, to)) &&
                (k_order[k] != MEMORY_IMPORT_ROW_CONTACT ||
                 memory_import_plan_contacts(imp, from, to));
      ok = ok && apply_range(imp, from, to, MEMORY_IMPORT_CHUNK_ROWS, chunks);
      if (k_order[k] == MEMORY_IMPORT_ROW_FACT && (ok || imp->stopped)) {
         /* After a stop too: the facts added so far keep their links (an
          * import again finds them known, and adds no link). */
         ok = link_facts(imp, from, imp->applied) && ok;
      } else if (ok && k_order[k] == MEMORY_IMPORT_ROW_ENTITY) {
         ok = link_aliases(imp, from, to);
      }
      if (!ok) {
         if (!imp->stopped) {
            memory_import_fail(imp, "out of memory", "Out of memory");
         }
         return;
      }
   }
   if (imp->applied != imp->n) {
      /* A row out of the kinds' order: never report a file half read as done. */
      OLOG_ERROR("memory_import: user %d version 2 rows out of order (%d of %d applied)",
                 imp->opts->user_id, imp->applied, imp->n);
      memory_import_fail(imp, "rows out of order", "Couldn't read the whole file; import stopped.");
   }
}

static void apply(memory_import_state_t *imp) {
   imp->applied = 0;
   int chunks = 0;
   if (imp->version == IMPORT_FULL_VERSION) {
      apply_full(imp, &chunks);
      return;
   }
   const int chunk = imp->json || imp->dawn_text ? MEMORY_IMPORT_CHUNK_ROWS
                                                 : MEMORY_IMPORT_TEXT_CHUNK_ROWS;
   (void)apply_range(imp, 0, imp->n, chunk, &chunks);
}

/* A commit: entities it added that nothing names are removed again, as a
 * batch's are (unused).  The user's extraction is held. */
static void remove_unused(memory_import_state_t *imp) {
   int64_t *ids = malloc((size_t)(imp->applied ? imp->applied : 1) * sizeof(*ids));
   int *rows = malloc((size_t)(imp->applied ? imp->applied : 1) * sizeof(*rows));
   bool *exists = malloc((size_t)(imp->applied ? imp->applied : 1) * sizeof(*exists));
   int n = 0;
   for (int i = 0; ids && rows && exists && i < imp->applied; i++) {
      const memory_db_import_row_t *row = &imp->rows[i];
      if (row->kind == MEMORY_IMPORT_ROW_ENTITY && row->outcome == MEMORY_IMPORT_ADDED &&
          !row->repeat && row->local_id > 0) {
         ids[n] = row->local_id;
         rows[n++] = i;
      }
   }
   int deleted = 0;
   if (n > 0 &&
       memory_db_entity_delete_orphans(imp->opts->user_id, ids, n, &deleted) == MEMORY_DB_SUCCESS &&
       deleted > 0 &&
       memory_db_import_entities_exist(imp->opts->user_id, ids, n, exists) == MEMORY_DB_SUCCESS) {
      for (int k = 0; k < n; k++) {
         if (!exists[k]) {
            imp->rows[rows[k]].outcome = MEMORY_IMPORT_UNUSED;
         }
      }
   }
   free(ids);
   free(rows);
   free(exists);
}

static void import_free(memory_import_state_t *imp) {
   for (int i = 0; i < imp->n; i++) {
      free(imp->extra[i].text);
      free(imp->extra[i].category);
      free(imp->extra[i].fold);
      free(imp->extra[i].fold_full);
      free(imp->extra[i].stems);
      free(imp->extra[i].str2);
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
   const bool full = imp->version == IMPORT_FULL_VERSION;
   if ((full && !memory_import_plan_refs(imp)) || !memory_import_mark_repeats(imp) ||
       !mark_near_repeats(imp)) {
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
   if (!full || imp->error) {
      return;
   }
   if (imp->opts->commit) {
      remove_unused(imp);
   } else if (!memory_import_predict_unused(imp)) {
      memory_import_fail(imp, "out of memory", "Out of memory");
   }
}

/* Rows the filter flagged that are still to be decided (any the import may add). */
static int flagged_rows(const memory_import_state_t *imp) {
   int n = 0;
   for (int i = 0; i < imp->n; i++) {
      n += imp->extra[i].flagged && imp->rows[i].outcome == MEMORY_IMPORT_PENDING;
   }
   return n;
}

/* A JSON file, trusted as asked only when every row it would vouch for can be
 * listed for the user to see: otherwise it is read again untrusted, before
 * anything is decided, so a preview and its commit agree.  The count is taken
 * before matching, so it doesn't depend on the forgotten switch. */
static void parse_file(memory_import_state_t *imp, const char *body, size_t len) {
   memory_import_parse_json(imp, body, len);
   imp->flagged = flagged_rows(imp);
   if (imp->error || !imp->trust || imp->flagged <= MEMORY_IMPORT_LIST_MAX) {
      return;
   }
   import_free(imp);
   *imp = (memory_import_state_t){
      .opts = imp->opts,
      .json = true,
      .trust_withheld = true,
   };
   memory_import_parse_json(imp, body, len);
   imp->flagged = flagged_rows(imp);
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
   imp.trust = imp.json && opts->as_in_file;
   imp.dawn_text = !imp.json && memory_import_is_dawn_text(body, len);
   if (opts->user_id <= 0) {
      memory_import_fail(&imp, "no user", "Not signed in");
   } else if (lead == len) {
      memory_import_fail(&imp, "empty", ERR_EMPTY);
   } else if (len > MEMORY_IMPORT_MAX_BYTES) {
      memory_import_fail(&imp, "too large", "File too large");
   } else if (imp.json) {
      parse_file(&imp, body, len);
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
   memory_import_counts_t counts[MEMORY_IMPORT_ROW_KINDS];
   memset(counts, 0, sizeof(counts));
   json_object *report = memory_import_build_report(&imp, counts);
   int added = 0;
   for (int k = 0; k < MEMORY_IMPORT_ROW_KINDS; k++) {
      added += counts[k].added;
   }
   /* An entity of the store made the user's own changes it with nothing added. */
   for (int i = 0; i < imp.applied; i++) {
      added += imp.rows[i].kind == MEMORY_IMPORT_ROW_ENTITY && imp.rows[i].entity.self_promoted;
   }
   if (added_out) {
      *added_out = added;
   }
   memory_import_log_run(&imp, counts);

   const int embedded = counts[MEMORY_IMPORT_ROW_FACT].added +
                        counts[MEMORY_IMPORT_ROW_ENTITY].added +
                        counts[MEMORY_IMPORT_ROW_SUMMARY].added;
   if (opts->commit && !imp.error && added > 0 && !memory_extraction_stopping()) {
      /* Stored without embeddings: the backfill embeds them (embedding
       * thousands inline would hold the worker for minutes).  Not while the
       * daemon stops: the caches may be gone, and the startup sweep embeds
       * what is missing. */
      memory_embeddings_invalidate_cache_for_user(opts->user_id);
      memory_embeddings_invalidate_entity_cache_for_user(opts->user_id);
      if (embedded > 0) {
         memory_embeddings_request_backfill(opts->user_id);
      }
   }
   import_free(&imp);
   return report;
}
