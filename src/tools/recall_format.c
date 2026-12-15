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
 * Recall tool result formatter — see recall_format.h.
 */

#include "tools/recall_format.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core/strbuf.h"
#include "core/text_filter.h" /* SURFACED_ID_FMT, CITED_TAG_ID_EXAMPLE */
#include "dawn_error.h"
#include "memory/memory_citation.h" /* record_tool_fact_current + memory_citation_enabled (Option B) */
#include "memory/memory_summary_pointer.h"
#include "utils/string_utils.h"

/* RECALL_LINE_TEXT_MAX (recall_format.h): the per-line one-liner cap, so one
 * candidate can't dominate the result; the read-pointer tells the LLM where the
 * full text lives.  RECALL_FNAME_MAX: a parsed document/note label
 * (DOC_FILENAME_MAX is 256; 300 leaves margin without coupling to that header). */

/* Source families, in render order. */
typedef enum {
   FAM_MEMORY = 0, /* memory_fact / memory_entity / memory_relation */
   FAM_SUMMARY,    /* memory_summary */
   FAM_DOC,        /* document_chunk (notes + documents) */
   FAM_CALENDAR,   /* calendar_event */
   FAM_OTHER,      /* anything else / future sources */
   FAM_COUNT
} recall_family_t;

static const char *const k_family_title[FAM_COUNT] = {
   "MEMORY — facts & relationships",
   "MEMORY — past conversation summaries",
   "NOTES & DOCUMENTS",
   "CALENDAR",
   "OTHER",
};

static recall_family_t family_of(const char *source_id) {
   if (source_id == NULL)
      return FAM_OTHER;
   if (strcmp(source_id, "memory_fact") == 0 || strcmp(source_id, "memory_entity") == 0 ||
       strcmp(source_id, "memory_relation") == 0)
      return FAM_MEMORY;
   if (strcmp(source_id, "memory_summary") == 0)
      return FAM_SUMMARY;
   if (strcmp(source_id, "document_chunk") == 0)
      return FAM_DOC;
   if (strcmp(source_id, "calendar_event") == 0)
      return FAM_CALENDAR;
   return FAM_OTHER;
}

/* item_id is "<prefix>:<numeric id>" (focus_candidate_format_item_id).  Return a
 * pointer to the id substring, or NULL if no ':' present. */
static const char *id_after_colon(const char *item_id) {
   if (item_id == NULL)
      return NULL;
   const char *c = strchr(item_id, ':');
   return (c && c[1] != '\0') ? c + 1 : NULL;
}

/* Document/note candidate text is rendered "[<filename>] <chunk text>".  Copy
 * the bracketed label into buf; return true if found. */
static bool filename_from_text(const char *text, char *buf, size_t buflen) {
   if (text == NULL || text[0] != '[')
      return false;
   const char *close = strchr(text, ']');
   if (close == NULL || close == text + 1)
      return false;
   size_t n = (size_t)(close - (text + 1));
   if (n >= buflen)
      n = buflen - 1;
   memcpy(buf, text + 1, n);
   buf[n] = '\0';
   return true;
}

/* Longest line one candidate prints: text, ellipsis, NUL. */
#define ONELINE_BUF (RECALL_LINE_TEXT_MAX + 4)
/* Longest read-pointer: the document form, with its label. */
#define POINTER_BUF (32 + RECALL_FNAME_MAX)
_Static_assert(POINTER_BUF >= MEMORY_SUMMARY_POINTER_MAX, "a summary's pointer fits");
/* The bullet before each line ("  • " is 6 bytes in UTF-8) and its newline. */
#define BULLET_BYTES 6
#define NEWLINE_BYTES 1
/* The parentheses and space around a kind word: "(" ") ". */
#define KIND_FRAME_BYTES 3

/* @p text as a single line in @p line (ONELINE_BUF bytes): CR/LF/tab become
 * spaces, runs of whitespace collapse, capped at RECALL_LINE_TEXT_MAX bytes
 * with an ellipsis when truncated.  Returns its length. */
static size_t oneline(const char *text, char *line) {
   if (text == NULL) {
      return (size_t)snprintf(line, ONELINE_BUF, "(no text)");
   }
   size_t w = 0;
   bool prev_space = false;
   const char *p = text;
   for (; *p && w < RECALL_LINE_TEXT_MAX; p++) {
      char c = *p;
      if (c == '\n' || c == '\r' || c == '\t')
         c = ' ';
      if (c == ' ') {
         if (prev_space)
            continue; /* collapse runs of whitespace */
         prev_space = true;
      } else {
         prev_space = false;
      }
      line[w++] = c;
   }
   /* `*p` non-NUL ⇒ the loop stopped at the cap, not the terminator: truncated.
    * (Tracking the loop exit avoids a full strlen rescan and is also correct
    * under whitespace collapse, which a raw strlen>cap test is not.) */
   if (*p) {
      memcpy(line + w, "...", 3);
      w += 3;
   }
   line[w] = '\0';
   return w;
}

static bool is_injected(const char *item_id, const char *const *injected_ids, int n) {
   if (item_id == NULL || injected_ids == NULL)
      return false;
   for (int i = 0; i < n; i++) {
      if (injected_ids[i] && strcmp(injected_ids[i], item_id) == 0)
         return true;
   }
   return false;
}

/* The fact id a memory_fact candidate carries, or 0.  Only facts carry a
 * directly-fetchable id; entities/relations are self-describing context. */
static long long fact_id_of(const focus_candidate_t *c) {
   if (!c->source_id || strcmp(c->source_id, "memory_fact") != 0)
      return 0;
   const char *id = id_after_colon(c->item_id);
   return id ? atoll(id) : 0;
}

/* The read-pointer after candidate @p c's line, in @p buf (POINTER_BUF
 * bytes); empty when its family has none.  @p turn_conv is the turn's
 * conversation (memory_summary_pointer).  Returns its length. */
static size_t read_pointer(const focus_candidate_t *c,
                           recall_family_t fam,
                           int64_t turn_conv,
                           char *buf) {
   buf[0] = '\0';
   int n = 0;
   switch (fam) {
      case FAM_MEMORY: {
         /* One marker for both memory renderers (SURFACED_ID_FMT). */
         const long long fid = fact_id_of(c);
         if (fid)
            n = snprintf(buf, POINTER_BUF, "   " SURFACED_ID_FMT, fid);
         break;
      }
      case FAM_SUMMARY:
         /* Not an [ID:x] marker (`memory get` reads facts only): the read of
          * the conversation it summarizes, when the summary adapter found one
          * the user may read. */
         return memory_summary_pointer(buf, POINTER_BUF, &c->provenance, turn_conv);
      case FAM_DOC: {
         char fname[RECALL_FNAME_MAX];
         if (filename_from_text(c->text, fname, sizeof(fname)))
            n = snprintf(buf, POINTER_BUF, "   -> document_read \"%s\"", fname);
         break;
      }
      case FAM_CALENDAR:
         n = snprintf(buf, POINTER_BUF, "   -> calendar (query by date/title)");
         break;
      default:
         break;
   }
   return (n > 0) ? strlen(buf) : 0;
}

/* Bytes of the "(told) " before a candidate's text: a fact's word for how it
 * was learned, when it has one. */
static size_t kind_bytes(const focus_candidate_t *c) {
   return (c->kind && *c->kind) ? strlen(c->kind) + KIND_FRAME_BYTES : 0;
}

int recall_format_item_bytes(const focus_candidate_t *c) {
   char line[ONELINE_BUF];
   char pointer[POINTER_BUF];
   const recall_family_t fam = family_of(c->source_id);
   /* The budget is packed before the turn's conversation is known here, so a
    * summary's pointer is counted at its longest: as if it named that one. */
   return (int)(BULLET_BYTES + kind_bytes(c) + oneline(c->text, line) +
                read_pointer(c, fam, c->provenance.conv_id, pointer) + NEWLINE_BYTES);
}

/* Emit one candidate's line (without leading marker), including its
 * source-appropriate read-pointer, and record a surfaced fact as citeable
 * this turn.  Returns whether it printed a pointer. */
static bool append_candidate_line(strbuf_t *sb,
                                  const focus_candidate_t *c,
                                  recall_family_t fam,
                                  int64_t turn_conv) {
   char line[ONELINE_BUF];
   char pointer[POINTER_BUF];
   oneline(c->text, line);
   if (kind_bytes(c) > 0)
      (void)strbuf_appendf(sb, "(%s) ", c->kind);
   (void)strbuf_append(sb, line);
   const bool has_pointer = read_pointer(c, fam, turn_conv, pointer) > 0;
   if (has_pointer)
      (void)strbuf_append(sb, pointer);
   const long long fid = (fam == FAM_MEMORY) ? fact_id_of(c) : 0;
   if (fid)
      memory_citation_record_tool_fact_current(fid);
   return has_pointer;
}

char *recall_format_result(const char *query,
                           const focus_compose_result_t *result,
                           const char *const *injected_ids,
                           int injected_count,
                           int64_t turn_conv) {
   const int n = (result != NULL) ? result->candidate_count : 0;

   /* Zero-result: be explicit so the LLM doesn't hallucinate coverage. */
   if (n <= 0) {
      strbuf_t z;
      strbuf_init(&z, 160);
      (void)strbuf_appendf(&z,
                           "I have nothing on file about \"%s\" in memory, notes, documents, "
                           "or the calendar.",
                           query ? query : "");
      char *out = strbuf_steal(&z);
      strbuf_free(&z);
      return out ? out : strdup("(recall: nothing found)");
   }

   strbuf_t sb;
   strbuf_init(&sb, 2048);
   (void)strbuf_appendf(&sb, "What I know about \"%s\":\n", query ? query : "");

   int per_family[FAM_COUNT] = { 0 };
   int injected_shown = 0;
   int summary_pointers = 0;

   for (int fam = 0; fam < FAM_COUNT; fam++) {
      /* First pass: count this family so we can print a header with a count. */
      int count = 0;
      for (int i = 0; i < n; i++) {
         if (family_of(result->candidates[i].source_id) == (recall_family_t)fam)
            count++;
      }
      per_family[fam] = count;
      if (count == 0)
         continue;

      (void)strbuf_appendf(&sb, "\n%s (%d)\n", k_family_title[fam], count);
      for (int i = 0; i < n; i++) {
         const focus_candidate_t *c = &result->candidates[i];
         if (family_of(c->source_id) != (recall_family_t)fam)
            continue;
         bool dup = is_injected(c->item_id, injected_ids, injected_count);
         (void)strbuf_append(&sb, dup ? "  · " : "  • ");
         if (append_candidate_line(&sb, c, (recall_family_t)fam, turn_conv) && fam == FAM_SUMMARY) {
            summary_pointers++;
         }
         if (dup) {
            (void)strbuf_append(&sb, "   (already in current context)");
            injected_shown++;
         }
         (void)strbuf_append(&sb, "\n");
      }
   }

   /* Footer: preserve-specifics instruction (Phase 1.5 — counters the
    * observed failure where the broad gather makes the model write a vague
    * high-level summary that drops the specific facts it just retrieved),
    * then how to get exact/full text, and which sources were empty. */
   (void)strbuf_append(&sb,
                       "\nWhen you answer from this, KEEP the specific facts, dates, counts, "
                       "names, and statuses above — list them, don't flatten them into a vague "
                       "summary. If the user asked \"how are we looking / where do things stand\", "
                       "lead with the concrete items (e.g. \"4 of 8 tasks done\", exact dates), "
                       "not just a percentage or a headline.\n");
   (void)strbuf_appendf(&sb,
                        "For exact/full text, follow a pointer: document_read \"<label>\" for a "
                        "note/document, or memory get <id> for a fact%s.\n",
                        summary_pointers > 0 ? ", or context_expand for a past conversation" : "");

   /* Citation hint AT the tool result (adjacency — the Phase-1 salience lesson:
    * the cite reminder must sit next to the [ID:x] items, not only in the far
    * system footer).  Only [ID:x]-bearing memory facts are citeable, so gate on
    * a memory-family candidate having been rendered (matches memory_callback.c's
    * fact_count guard); a doc/calendar-only recall emits no hint. */
   if (memory_citation_enabled() && per_family[FAM_MEMORY] > 0) {
      (void)strbuf_append(&sb, "If any " SURFACED_ID_HINT
                               " fact above informed your reply, end your reply with a "
                               "citation tag listing the ids you used, e.g. " CITED_TAG_ID_EXAMPLE
                               " (comma-separated, no spaces).\n");
   }

   strbuf_t empties;
   strbuf_init(&empties, 64);
   int empty_n = 0;
   for (int fam = 0; fam < FAM_OTHER; fam++) {
      if (per_family[fam] == 0) {
         (void)strbuf_appendf(&empties, "%s%s", empty_n ? ", " : "", k_family_title[fam]);
         empty_n++;
      }
   }
   if (empty_n > 0)
      (void)strbuf_appendf(&sb, "Nothing found in: %s.\n", strbuf_str(&empties));
   strbuf_free(&empties);

   /* Dedup fallback note (design §4.2a): when the caller can't supply the
    * turn's injected-id set, flag the likely overlap rather than silently
    * re-stating context the LLM already has. */
   if (injected_ids == NULL)
      (void)strbuf_append(&sb,
                          "(Some top items may already be in this turn's injected context.)\n");
   else if (injected_shown > 0)
      (void)strbuf_appendf(&sb, "(%d item(s) marked · were already in your current context.)\n",
                           injected_shown);

   if (strbuf_oom(&sb)) {
      strbuf_free(&sb);
      return strdup("recall: result too large to format.");
   }
   char *out = strbuf_steal(&sb);
   strbuf_free(&sb);
   /* Guarantee the tool result is valid UTF-8.  The per-line byte-count caps
    * (oneline / filename_from_text) can stop mid-codepoint, leaving a
    * lone lead byte — one such byte 400s the Claude request ("surrogates not
    * allowed") AND wedges the WebUI socket ("Invalid UTF-8 in text frame") into
    * a reconnect loop.  sanitize repairs any partial/invalid sequence in place. */
   if (out != NULL) {
      sanitize_utf8_for_json(out);
   }
   return out ? out : strdup("recall: allocation failed.");
}
