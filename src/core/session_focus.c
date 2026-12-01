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
 * A turn's retrieved items at its seam (session_focus.h).
 */

#include "core/session_focus.h"

#include <json-c/json.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "auth/auth_db.h"
#include "config/dawn_config.h"
#include "core/focus/focus_handles.h"
#include "core/session_manager.h"
#include "llm/llm_history_kind.h"
#include "logging.h"
#include "utils/string_utils.h"

__attribute__((weak)) bool session_focus_client_notice(session_t *session,
                                                       const composed_prompt_t *cp,
                                                       const focus_item_state_t *states,
                                                       int n_states,
                                                       int memory_tokens,
                                                       struct json_object *context_items) {
   (void)session;
   (void)cp;
   (void)states;
   (void)n_states;
   (void)memory_tokens;
   (void)context_items;
   return false;
}

__attribute__((weak)) bool session_focus_items_client_notice(session_t *session,
                                                             int64_t conv_id,
                                                             struct json_object *context_items) {
   (void)session;
   (void)conv_id;
   (void)context_items;
   return false;
}

/* The context an earlier attempt of @p envelope put just before it, which
 * this apply replaces; NULL when there is none. */
static struct json_object *envelope_attempt(struct json_object *hist,
                                            struct json_object *envelope) {
   const int len = (int)json_object_array_length(hist);
   for (int i = len - 1; i > 0; i--) {
      if (json_object_array_get_idx(hist, i) == envelope) {
         struct json_object *before = json_object_array_get_idx(hist, i - 1);
         return llm_history_is_unsaved_context(before) ? before : NULL;
      }
   }
   return NULL;
}

/* Caller holds history_mutex.  Whether the session's handle table numbers
 * @p hist_conv's items: the conversation's own; or, while the history has no
 * conversation yet, a table of none, or of the conversation the turn runs
 * for (the table is adopted when the history is saved as it). */
static bool table_is_hists_locked(const session_t *session, int64_t hist_conv) {
   const focus_handles_t *t = session->focus_handles;
   if (!t) {
      return false;
   }
   if (t->conv_id == hist_conv) {
      return true;
   }
   const int64_t turn_conv = session->turn_active ? session->turn_history_conv
                                                  : atomic_load(&session->history_conversation_id);
   return hist_conv == 0 && (t->conv_id == 0 || t->conv_id == turn_conv);
}

static bool in_ids(struct json_object *ids, const char *id) {
   const size_t n = (ids && id && *id) ? json_object_array_length(ids) : 0;
   for (size_t i = 0; i < n; i++) {
      const char *w = json_object_get_string(json_object_array_get_idx(ids, i));
      if (w && strcmp(w, id) == 0) {
         return true;
      }
   }
   return false;
}

static int cmp_int(const void *a, const void *b) {
   const int x = *(const int *)a;
   const int y = *(const int *)b;
   return (x > y) - (x < y);
}

/* The handles @p scan shows (not withdrawn), sorted, into @p out. */
static void keep_visible(const focus_scan_t *scan, session_focus_turn_t *out) {
   out->visible = scan->count ? malloc((size_t)scan->count * sizeof(*out->visible)) : NULL;
   for (int i = 0; out->visible && i < scan->count; i++) {
      if (!scan->items[i].withdrawn) {
         out->visible[out->n_visible++] = scan->items[i].handle;
      }
   }
   if (out->n_visible > 1) {
      // NOLINTNEXTLINE(clang-analyzer-core.NonNullParamChecker): qsort runs only with n_visible > 1
      qsort(out->visible, (size_t)out->n_visible, sizeof(*out->visible), cmp_int);
   }
}

/* The turn's items as this seam sends them (see session_focus_turn_t). */
static bool choose_items(const composed_prompt_t *cp,
                         struct json_object *withdrawn_ids,
                         session_focus_turn_t *out) {
   const int n = cp->n_focus_items;
   out->items = calloc((size_t)n, sizeof(*out->items));
   out->from = calloc((size_t)n, sizeof(*out->from));
   if (!out->items || !out->from) {
      return false;
   }
   for (int j = 0; j < n; j++) {
      const prompt_focus_item_t *it = &cp->focus_items[j];
      if (in_ids(withdrawn_ids, it->item_id)) {
         continue; /* forgotten since it was retrieved */
      }
      out->items[out->n] = *it;
      if (!out->numbered) {
         out->items[out->n].handle = 0;
      }
      out->from[out->n++] = j;
   }
   return true;
}

char *session_focus_items_locked(session_t *session,
                                 struct json_object *hist,
                                 int64_t hist_conv,
                                 struct json_object *question,
                                 const char *tag,
                                 const composed_prompt_t *cp,
                                 struct json_object *withdrawn_ids,
                                 session_focus_turn_t *out) {
   if (!out) {
      return NULL;
   }
   memset(out, 0, sizeof(*out));
   out->conv_id = hist_conv;
   const bool citation_on = g_config.memory.citation_enabled;
   const int n = cp ? cp->n_focus_items : 0;
   /* A WebUI session's history is read even with nothing to send: its
    * client is told what it shows (turn_items_locked). */
   if (!session || !hist || (n <= 0 && !citation_on && session->type != SESSION_TYPE_WEBUI)) {
      return NULL;
   }
   out->numbered = table_is_hists_locked(session, hist_conv);
   struct json_object *skip[2] = { question, NULL };
   int n_skip = question ? 1 : 0;
   if (question && llm_history_kind_of(question) == MESSAGE_KIND_ENVELOPE) {
      skip[1] = envelope_attempt(hist, question);
      n_skip += skip[1] != NULL;
   }
   /* A history with no tag isn't frozen (its prefix couldn't be made): its
    * contexts can't be told from imitations, so it shows nothing and every
    * item is sent. */
   focus_scan_t scan = { 0 };
   if (tag && focus_incremental_scan(hist, tag, skip, n_skip, &scan) != 0) {
      /* What wasn't read counts as not shown: its items are sent again. */
      OLOG_WARNING("Session %u: out of memory reading the items its history shows",
                   session->session_id);
   }
   keep_visible(&scan, out);
   char *text = NULL;
   if (n > 0) {
      if (!choose_items(cp, withdrawn_ids, out) ||
          focus_incremental_select(out->items, out->n, tag, &scan, &out->sel) != 0) {
         OLOG_ERROR("Session %u: out of memory choosing the turn's items; none sent",
                    session->session_id);
      } else {
         text = focus_incremental_render(out->items, &out->sel, citation_on);
         out->rendered_bytes = text ? strlen(text) : 0;
      }
   }
   /* The scan borrows the history's text, which the context about to go in
    * may change: only the handles it showed are kept past here. */
   focus_scan_free(&scan);
   return text;
}

/* Caller holds history_mutex.  This turn's citation map: the items it sent
 * (in render order), then those it named again. */
static void stash_locked(session_t *session, const session_focus_turn_t *t) {
   citation_stash_t *stash = &session->citation.stash;
   memset(stash, 0, sizeof(*stash));
   for (int pass = 0; pass < 2; pass++) {
      for (int i = 0; i < t->sel.n && stash->count < MAX_CITATION_STASH; i++) {
         const bool referenced = t->sel.states[i] == FOCUS_ITEM_REFERENCED;
         const bool take = pass == 0 ? t->sel.rendered[i] : referenced;
         if (!take || t->items[i].handle <= 0 || t->items[i].item_id[0] == '\0') {
            continue;
         }
         citation_stash_entry_t *e = &stash->entries[stash->count++];
         e->handle = t->items[i].handle;
         safe_strscpy(e->item_id, t->items[i].item_id);
         e->final_score = t->items[i].score;
         e->referenced = referenced;
      }
   }
}

/* Caller holds history_mutex.  The conversation's earlier items the history
 * still shows (citable from an earlier turn), at most one per handle it
 * shows.  This turn's own items are in its stash. */
static void prior_locked(session_t *session, const session_focus_turn_t *t) {
   free(session->citation.prior);
   session->citation.prior = NULL;
   session->citation.prior_count = 0;
   const focus_handles_t *table = session->focus_handles;
   if (!t->numbered || !table || table->count == 0 || t->n_visible == 0) {
      return;
   }
   session->citation.prior = malloc((size_t)t->n_visible * sizeof(*session->citation.prior));
   for (int k = 0;
        session->citation.prior && k < table->count && session->citation.prior_count < t->n_visible;
        k++) {
      const int h = table->items[k].handle;
      if (bsearch(&h, t->visible, (size_t)t->n_visible, sizeof(int), cmp_int)) {
         citation_prior_t *p = &session->citation.prior[session->citation.prior_count++];
         p->handle = h;
         safe_strscpy(p->item_id, table->items[k].item_id);
      }
   }
}

/* ---- What a history shows, as item ids (context_items) ---- */

/* FNV-1a, 64-bit, over a set's ids: what a client was told, so it is told
 * again only when the set changed. */
#define TOLD_HASH_BASIS 14695981039346656037ULL
#define TOLD_HASH_PRIME 1099511628211ULL

typedef char item_id_buf_t[FOCUS_HANDLE_ITEM_ID_LEN];

/* @p ids[i] gets the item id @p t gives @p handles[i] (sorted, unique).  The
 * table gives an item one handle, so the ids come out unique too. */
static void name_from_table(const focus_handles_t *t,
                            const int *handles,
                            int n,
                            item_id_buf_t *ids) {
   for (int k = 0; t && n > 0 && k < t->count; k++) {
      const int *at = bsearch(&t->items[k].handle, handles, (size_t)n, sizeof(int), cmp_int);
      if (at) {
         snprintf(ids[at - handles], sizeof(ids[0]), "%s", t->items[k].item_id);
      }
   }
}

typedef struct {
   const int *handles;
   int n;
   item_id_buf_t *ids;
} stored_names_t;

/* conv_db_focus_handles_load's callback: name_from_table over stored handles. */
static int name_from_stored(const char *source, const char *item_id, int handle, void *ctx) {
   (void)source;
   const stored_names_t *m = ctx;
   const int *at = bsearch(&handle, m->handles, (size_t)m->n, sizeof(int), cmp_int);
   if (at && item_id) {
      snprintf(m->ids[at - m->handles], sizeof(m->ids[0]), "%s", item_id);
   }
   return 0;
}

/* The named ids as a JSON array, in handle order (one a handle named no item
 * for is left out); NULL on allocation failure. */
static struct json_object *ids_json(const item_id_buf_t *ids, int n) {
   struct json_object *arr = json_object_new_array();
   for (int i = 0; arr && i < n; i++) {
      if (ids[i][0] != '\0') {
         json_object_array_add(arr, json_object_new_string(ids[i]));
      }
   }
   return arr;
}

/* Whether a handle in @p ids got no item id from the table. */
static bool any_unnamed(const item_id_buf_t *ids, int n) {
   for (int i = 0; ids && i < n; i++) {
      if (ids[i][0] == '\0') {
         return true;
      }
   }
   return false;
}

static uint64_t set_hash(struct json_object *arr) {
   uint64_t h = TOLD_HASH_BASIS;
   const size_t n = arr ? json_object_array_length(arr) : 0;
   for (size_t i = 0; i < n; i++) {
      const char *id = json_object_get_string(json_object_array_get_idx(arr, i));
      /* Each id with its terminator, so two sets never run together. */
      for (const char *c = id ? id : "";; c++) {
         h = (h ^ (unsigned char)*c) * TOLD_HASH_PRIME;
         if (*c == '\0') {
            break;
         }
      }
   }
   return h;
}

/* Whether @p arr for @p conv_id differs from what the session's client was
 * last told. */
static bool told_differs(session_t *session, int64_t conv_id, struct json_object *arr) {
   const uint64_t h = set_hash(arr);
   pthread_mutex_lock(&session->history_mutex);
   const bool differs = session->focus_told_conv != conv_id || session->focus_told_hash != h;
   pthread_mutex_unlock(&session->history_mutex);
   return differs;
}

/* Record @p arr for @p conv_id as what the session's client now has. */
static void record_told(session_t *session, int64_t conv_id, struct json_object *arr) {
   const uint64_t h = set_hash(arr);
   pthread_mutex_lock(&session->history_mutex);
   session->focus_told_conv = conv_id;
   session->focus_told_hash = h;
   pthread_mutex_unlock(&session->history_mutex);
}

/* Sort @p handles, drop repeats, and keep the lowest
 * SESSION_FOCUS_CONTEXT_ITEMS_MAX: the same subset whichever path read them.
 * Returns how many are kept. */
static int sort_unique_capped(int *handles, int n) {
   if (n > 1) {
      // NOLINTNEXTLINE(clang-analyzer-core.NonNullParamChecker): handles holds n > 1 entries
      qsort(handles, (size_t)n, sizeof(*handles), cmp_int);
   }
   int unique = 0;
   for (int i = 0; i < n && unique < SESSION_FOCUS_CONTEXT_ITEMS_MAX; i++) {
      if (unique == 0 || handles[unique - 1] != handles[i]) {
         handles[unique++] = handles[i];
      }
   }
   return unique;
}

/* Caller holds history_mutex.  A WebUI session's turn: the set its history
 * shows once the context is in, from the seam's own reading (the handles
 * earlier contexts still show, and those this context sent), never a second
 * scan.  Unnumbered handles aren't this history's, so they name nothing. */
static void turn_items_locked(const session_t *session, session_focus_turn_t *t, bool attached) {
   if (session->type != SESSION_TYPE_WEBUI) {
      return;
   }
   const focus_handles_t *table = t->numbered ? session->focus_handles : NULL;
   const int cap = table ? t->n_visible + t->sel.n : 0;
   int *handles = cap > 0 ? malloc((size_t)cap * sizeof(*handles)) : NULL;
   if (cap > 0 && !handles) {
      return; /* unknown: nothing told */
   }
   int n = 0;
   for (int i = 0; i < t->n_visible && n < cap; i++) {
      handles[n++] = t->visible[i];
   }
   for (int i = 0; attached && t->sel.rendered && i < t->sel.n && n < cap; i++) {
      if (t->sel.rendered[i] && t->items[i].handle > 0) {
         handles[n++] = t->items[i].handle;
      }
   }
   const int unique = sort_unique_capped(handles, n);
   item_id_buf_t *ids = unique > 0 ? calloc((size_t)unique, sizeof(*ids)) : NULL;
   if (unique == 0 || ids) {
      name_from_table(table, handles, unique, ids);
      /* A handle the table hasn't loaded (a turn another session added, caught
       * up): the set is named again from the stored handles, unlocked. */
      t->unnamed = table && any_unnamed(ids, unique);
      t->context_items = ids_json(ids, unique);
   }
   free(ids);
   free(handles);
}

/* What the live history shows for @p conv_id (session_focus_context_items),
 * unrecorded; NULL when it couldn't be read. */
static struct json_object *live_items(session_t *session, int64_t conv_id) {
   int *handles = NULL;
   item_id_buf_t *ids = NULL;
   int n = 0;
   bool ok = true;
   bool named = false;
   pthread_mutex_lock(&session->history_mutex);
   struct json_object *hist = session->conversation_history;
   const bool holds = conv_id > 0 && hist &&
                      atomic_load(&session->history_conversation_id) == conv_id;
   /* As a turn's seam reads it: a history with no tag shows nothing. */
   const char *tag = holds ? llm_history_tag(hist) : NULL;
   if (tag) {
      focus_scan_t scan = { 0 };
      ok = focus_incremental_scan(hist, tag, NULL, 0, &scan) == 0;
      handles = scan.count > 0 ? malloc((size_t)scan.count * sizeof(*handles)) : NULL;
      ok = ok && (scan.count == 0 || handles);
      for (int i = 0; ok && i < scan.count; i++) {
         if (!scan.items[i].withdrawn) {
            handles[n++] = scan.items[i].handle;
         }
      }
      focus_scan_free(&scan);
      n = sort_unique_capped(handles, n);
      ids = n > 0 ? calloc((size_t)n, sizeof(*ids)) : NULL;
      ok = ok && (n == 0 || ids);
      /* The session's table when it is this conversation's, read whole;
       * otherwise the stored handles (a restore drops the table). */
      const focus_handles_t *t = session->focus_handles;
      named = ok && t && t->conv_id == conv_id && t->loaded;
      if (named) {
         name_from_table(t, handles, n, ids);
      }
   }
   pthread_mutex_unlock(&session->history_mutex);
   /* The stored handles name what the table doesn't: the whole set when it
    * isn't this conversation's, the handles it hasn't loaded when it is (a
    * turn another session added, caught up). */
   if (ok && n > 0 && (!named || any_unnamed(ids, n))) {
      stored_names_t m = { .handles = handles, .n = n, .ids = ids };
      ok = conv_db_focus_handles_load(conv_id, session_effective_user_id(session), name_from_stored,
                                      &m) == AUTH_DB_SUCCESS;
   }
   struct json_object *out = ok ? ids_json(ids, n) : NULL;
   if (!ok) {
      OLOG_WARNING("Session %u: the items its history shows couldn't be read", session->session_id);
   }
   free(ids);
   free(handles);
   return out;
}

struct json_object *session_focus_context_items(session_t *session, int64_t conv_id) {
   if (!session) {
      return NULL;
   }
   struct json_object *out = live_items(session, conv_id);
   if (out) {
      record_told(session, conv_id, out); /* its caller sends it */
   }
   return out;
}

void session_focus_tell_context_items(session_t *session, int64_t conv_id) {
   if (!session || session->type != SESSION_TYPE_WEBUI || conv_id <= 0) {
      return;
   }
   struct json_object *out = live_items(session, conv_id);
   if (out && told_differs(session, conv_id, out) &&
       session_focus_items_client_notice(session, conv_id, out)) {
      record_told(session, conv_id, out);
   }
   json_object_put(out);
}

void session_focus_commit_locked(session_t *session, session_focus_turn_t *turn, bool attached) {
   if (!session || !turn) {
      return;
   }
   if (!attached) {
      focus_selection_not_attached(&turn->sel);
   }
   /* What the model was sent: nothing when the context didn't go in. */
   if (!attached || turn->sel.n_rendered == 0) {
      turn->rendered_bytes = 0;
   }
   if (turn->sel.n > 0) {
      OLOG_INFO("focus: session %u: %d relevant item(s): %d sent, %d already shown, %d left out",
                session->session_id, turn->sel.n, turn->sel.n_rendered,
                turn->sel.n - turn->sel.n_sent, turn->sel.n_sent - turn->sel.n_rendered);
   }
   if (g_config.memory.citation_enabled) {
      if (attached) {
         stash_locked(session, turn);
      }
      prior_locked(session, turn);
   }
   turn_items_locked(session, turn, attached);
}

void session_focus_notify(session_t *session,
                          const composed_prompt_t *cp,
                          session_focus_turn_t *turn) {
   if (session && turn && turn->context_items && turn->conv_id > 0 &&
       (!turn->numbered || turn->unnamed)) {
      /* The handles weren't this history's at the seam (a restore or a
       * rebuild resets the table, and a turn that retrieved nothing never
       * reloads it), or some aren't in its table (a turn another session
       * added, caught up): the set is read with the stored handles. */
      json_object_put(turn->context_items);
      turn->context_items = live_items(session, turn->conv_id);
   }
   if (session && cp && cp->focus_panel) {
      /* Each of the prompt's items: its place, or left out (forgotten since
       * it was retrieved, never chosen, or its context never went in). */
      focus_item_state_t *states = NULL;
      if (cp->n_focus_items > 0) {
         states = malloc((size_t)cp->n_focus_items * sizeof(*states));
         for (int j = 0; states && j < cp->n_focus_items; j++) {
            states[j] = FOCUS_ITEM_LEFT_OUT;
         }
         for (int i = 0; states && turn && turn->from && turn->sel.states && i < turn->sel.n; i++) {
            states[turn->from[i]] = turn->sel.states[i];
         }
      }
      const int memory_tokens = turn ? (int)(turn->rendered_bytes / SESSION_FOCUS_BYTES_PER_TOKEN)
                                     : 0;
      if (session_focus_client_notice(session, cp, states, states ? cp->n_focus_items : 0,
                                      memory_tokens, turn ? turn->context_items : NULL) &&
          turn) {
         record_told(session, turn->conv_id, turn->context_items);
      }
      free(states);
   } else if (session && turn && turn->context_items && turn->conv_id > 0 &&
              told_differs(session, turn->conv_id, turn->context_items) &&
              session_focus_items_client_notice(session, turn->conv_id, turn->context_items)) {
      /* No retrieval this turn, so no context_injection: what changed (a
       * compaction, a withdrawal, a catch-up) is told on its own. */
      record_told(session, turn->conv_id, turn->context_items);
   }
   if (turn) {
      json_object_put(turn->context_items);
      focus_selection_free(&turn->sel);
      free(turn->items);
      free(turn->from);
      free(turn->visible);
      memset(turn, 0, sizeof(*turn));
   }
}

void session_citation_stash_clear(session_t *session) {
   if (session == NULL) {
      return;
   }
   pthread_mutex_lock(&session->history_mutex);
   /* All of what the last turn's reply could cite; which earlier items are
    * citable is the next seam's to say. */
   free(session->citation.prior);
   memset(&session->citation, 0, sizeof(session->citation));
   pthread_mutex_unlock(&session->history_mutex);
}
