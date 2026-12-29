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
 * Schema migration v121: summary_nodes.superseded_by, the node that replaced
 * one in its conversation's stack (NULL: active).  A request carries the
 * active stack, oldest first, read from the nodes; the conversation's
 * compaction_summary is no longer read for it.
 *
 * Each compacted conversation (a watermark past 0) gets a stack of one: its
 * newest node ending at the watermark, holding what the conversation's
 * requests carried (its compaction_summary) behind the label of everything
 * its summaries cover.  Every other node of it is replaced by that one; their
 * ranges and texts stay, for drill-down.  When no node ends at the watermark
 * the summary it carried becomes a node of its own, so no conversation loses
 * the summary its requests carry.  The label changes what those requests
 * open with, so it is a declared boundary: the conversation's reasoning floor
 * rises to its newest row (as v100's did).
 */

#define AUTH_DB_INTERNAL_ALLOWED

#include <sqlite3.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "auth/auth_db.h"
#include "auth/auth_db_internal.h"
#include "core/tz.h"
#include "logging.h"

/* A compacted conversation, read before anything is written. */
typedef struct {
   int64_t id;
   int64_t watermark;
   int64_t active; /* its newest node ending at the watermark, or 0 */
   char *summary;  /* what its requests carried */
   char *zone;     /* its owner's time zone name, or NULL */
} v121_conv_t;

static int v121_exec(sqlite3 *db, const char *sql) {
   char *errmsg = NULL;
   if (sqlite3_exec(db, sql, NULL, NULL, &errmsg) != SQLITE_OK) {
      OLOG_ERROR("auth_db: v121 failed: %s", errmsg ? errmsg : "unknown");
      sqlite3_free(errmsg);
      return AUTH_DB_FAILURE;
   }
   return AUTH_DB_SUCCESS;
}

static char *dup_column(sqlite3_stmt *st, int col, bool *ok) {
   const char *text = (const char *)sqlite3_column_text(st, col);
   char *copy = text ? strdup(text) : NULL;
   *ok = *ok && (!text || copy);
   return copy;
}

/* The compacted conversations, with what their requests carried: the stored
 * summary, or when there is none the node's own text. */
static int v121_read(sqlite3 *db, v121_conv_t **out, size_t *n_out) {
   sqlite3_stmt *st = NULL;
   if (sqlite3_prepare_v2(
           db,
           "SELECT c.id, c.context_watermark_msg_id, a.id, "
           "CASE WHEN c.compaction_summary IS NOT NULL AND c.compaction_summary != '' "
           "THEN c.compaction_summary ELSE a.summary_text END, "
           "(SELECT s.timezone FROM user_settings s WHERE s.user_id = c.user_id) "
           "FROM conversations c LEFT JOIN summary_nodes a ON a.id = (SELECT MAX(n.id) FROM "
           "summary_nodes n WHERE n.conversation_id = c.id AND n.msg_id_end = "
           "c.context_watermark_msg_id) WHERE c.context_watermark_msg_id > 0",
           -1, &st, NULL) != SQLITE_OK) {
      OLOG_ERROR("auth_db: v121 read failed: %s", sqlite3_errmsg(db));
      return AUTH_DB_FAILURE;
   }
   v121_conv_t *rows = NULL;
   size_t n = 0;
   size_t cap = 0;
   bool ok = true;
   while (ok && sqlite3_step(st) == SQLITE_ROW) {
      if (n == cap) {
         cap = cap ? cap * 2 : 32;
         v121_conv_t *grown = realloc(rows, cap * sizeof(*rows));
         if (!grown) {
            ok = false;
            break;
         }
         rows = grown;
      }
      v121_conv_t *r = &rows[n++];
      r->id = sqlite3_column_int64(st, 0);
      r->watermark = sqlite3_column_int64(st, 1);
      r->active = sqlite3_column_type(st, 2) == SQLITE_NULL ? 0 : sqlite3_column_int64(st, 2);
      r->summary = dup_column(st, 3, &ok);
      r->zone = dup_column(st, 4, &ok);
   }
   sqlite3_finalize(st);
   *out = rows;
   *n_out = n;
   return ok ? AUTH_DB_SUCCESS : AUTH_DB_FAILURE;
}

/* @p sql with ?1 = @p a and, where it has them, ?2 = @p b and (@p text given)
 * ?3 = @p text and ?4 = its token count. */
static int v121_step(sqlite3 *db, const char *sql, int64_t a, int64_t b, const char *text) {
   sqlite3_stmt *st = NULL;
   if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK) {
      OLOG_ERROR("auth_db: v121 prepare failed: %s", sqlite3_errmsg(db));
      return AUTH_DB_FAILURE;
   }
   const int params = sqlite3_bind_parameter_count(st);
   sqlite3_bind_int64(st, 1, a);
   if (params >= 2) {
      sqlite3_bind_int64(st, 2, b);
   }
   if (text) {
      sqlite3_bind_text(st, 3, text, -1, SQLITE_STATIC);
      sqlite3_bind_int(st, 4, SUMMARY_NODE_TOKENS(text));
   }
   const int rc = sqlite3_step(st);
   sqlite3_finalize(st);
   return rc == SQLITE_DONE ? AUTH_DB_SUCCESS : AUTH_DB_FAILURE;
}

/* Conversation @p c's stack of one, labelled; *@p made counts a node made
 * for a summary no node held. */
static int v121_one(sqlite3 *db, v121_conv_t *c, int *made) {
   int64_t start = 0;
   time_t first = 0;
   time_t last = 0;
   if (auth_db_summary_span(db, c->id, 0, c->watermark, true, &start, &first, &last) !=
       AUTH_DB_SUCCESS) {
      return AUTH_DB_FAILURE;
   }
   const tz_t *zone = c->zone ? tz_lookup(c->zone) : NULL;
   char *text = summary_node_labelled(c->summary, start, c->watermark, first, last,
                                      zone ? zone : tz_daemon());
   if (!text) {
      return AUTH_DB_FAILURE;
   }
   int rc = AUTH_DB_SUCCESS;
   if (c->active == 0) {
      /* Over what its label says it covers. */
      sqlite3_stmt *st = NULL;
      rc = sqlite3_prepare_v2(db,
                              "INSERT INTO summary_nodes (conversation_id, depth, msg_id_start, "
                              "msg_id_end, level, summary_text, token_count, created_at) "
                              "VALUES (?, 0, ?, ?, 0, ?, ?, ?)",
                              -1, &st, NULL) == SQLITE_OK
               ? AUTH_DB_SUCCESS
               : AUTH_DB_FAILURE;
      if (rc == AUTH_DB_SUCCESS) {
         sqlite3_bind_int64(st, 1, c->id);
         sqlite3_bind_int64(st, 2, start);
         sqlite3_bind_int64(st, 3, c->watermark);
         sqlite3_bind_text(st, 4, text, -1, SQLITE_STATIC);
         sqlite3_bind_int(st, 5, SUMMARY_NODE_TOKENS(text));
         sqlite3_bind_int64(st, 6, (int64_t)time(NULL));
         rc = sqlite3_step(st) == SQLITE_DONE ? AUTH_DB_SUCCESS : AUTH_DB_FAILURE;
         sqlite3_finalize(st);
      }
      c->active = sqlite3_last_insert_rowid(db);
      *made += rc == AUTH_DB_SUCCESS;
   } else {
      /* It covers what its label says: from the first message any summary of
       * the conversation covers (its text is the rolling summary of them). */
      rc = v121_step(db,
                     "UPDATE summary_nodes SET summary_text = ?3, token_count = ?4, "
                     "msg_id_start = ?2 WHERE id = ?1",
                     c->active, start, text);
   }
   free(text);
   /* Every other node is the active one's (it covers them all); a leaf has
    * depth 0, and the active one 1 when it replaced any. */
   if (rc == AUTH_DB_SUCCESS) {
      rc = v121_step(db,
                     "UPDATE summary_nodes SET superseded_by = ?1, depth = 0 WHERE "
                     "conversation_id = ?2 AND id != ?1",
                     c->active, c->id, NULL);
   }
   if (rc == AUTH_DB_SUCCESS) {
      rc = v121_step(db,
                     "UPDATE summary_nodes SET depth = EXISTS (SELECT 1 FROM summary_nodes o "
                     "WHERE o.superseded_by = ?1) WHERE id = ?1",
                     c->active, 0, NULL);
   }
   if (rc == AUTH_DB_SUCCESS) {
      rc = v121_step(
          db,
          "UPDATE conversations SET reasoning_floor_msg_id = MAX(reasoning_floor_msg_id, "
          "(SELECT COALESCE(MAX(id), 0) FROM messages WHERE conversation_id = ?1)) "
          "WHERE id = ?1",
          c->id, 0, NULL);
   }
   return rc;
}

int auth_db_migrations_v121(sqlite3 *db) {
   if (!auth_db_column_exists(db, "summary_nodes", "id") ||
       auth_db_column_exists(db, "summary_nodes", "superseded_by")) {
      return AUTH_DB_SUCCESS; /* no summaries, or added with its stacks in one transaction */
   }
   if (v121_exec(db, "BEGIN IMMEDIATE") != AUTH_DB_SUCCESS) {
      return AUTH_DB_FAILURE;
   }
   int rc = v121_exec(db, "ALTER TABLE summary_nodes ADD COLUMN superseded_by INTEGER DEFAULT "
                          "NULL REFERENCES summary_nodes(id) ON DELETE SET NULL");
   v121_conv_t *convs = NULL;
   size_t n = 0;
   if (rc == AUTH_DB_SUCCESS) {
      rc = v121_read(db, &convs, &n);
   }
   int stacks = 0;
   int made = 0;
   for (size_t i = 0; rc == AUTH_DB_SUCCESS && i < n; i++) {
      if (!convs[i].summary || !convs[i].summary[0]) {
         continue; /* its requests carry no summary: nothing to stack */
      }
      rc = v121_one(db, &convs[i], &made);
      stacks += rc == AUTH_DB_SUCCESS;
   }
   for (size_t i = 0; i < n; i++) {
      free(convs[i].summary);
      free(convs[i].zone);
   }
   free(convs);
   if (rc == AUTH_DB_SUCCESS) {
      rc = v121_exec(db, "COMMIT");
   }
   if (rc != AUTH_DB_SUCCESS) {
      sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
      OLOG_ERROR("auth_db: v121 (summary stacks) failed");
      return AUTH_DB_FAILURE;
   }
   if (stacks > 0) {
      OLOG_INFO("auth_db: v121 gave %d compacted conversation(s) a labelled summary stack (%d "
                "node(s) made for a summary none held); they replay their earlier turns without "
                "reasoning (boundary)",
                stacks, made);
   }
   return AUTH_DB_SUCCESS;
}
