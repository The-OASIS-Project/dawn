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
 * A conversation's summary nodes (auth_db_summary_nodes.h).
 */

#define AUTH_DB_INTERNAL_ALLOWED

#include "auth/auth_db_summary_nodes.h"

#include <sqlite3.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "auth/auth_db.h"
#include "auth/auth_db_internal.h"
#include "core/tz.h"

/* A label's time ("2026-12-26 10:31"), as context_expand shows rows' times. */
#define LABEL_TIME_MAX 24

/* A label's ids part: its separator, its words and two ids. */
#define LABEL_IDS_MAX 64

/* A label's times part: its separator, two times and the dash between. */
#define LABEL_TIMES_MAX (2 * LABEL_TIME_MAX + 8)

/* The label line, at most: its words, two ids and two times. */
#define LABEL_MAX 128

/* Between a label's parts: a middle dot (U+00B7), spaced. */
#define LABEL_SEP " \xC2\xB7 "

#define NODE_COLUMNS                                                                            \
   "id, conversation_id, superseded_by, depth, msg_id_start, msg_id_end, level, summary_text, " \
   "token_count, created_at"

void summary_node_free(summary_node_t *node) {
   if (node) {
      free(node->summary_text);
      node->summary_text = NULL;
   }
}

void summary_nodes_free(summary_node_t *nodes, int n) {
   for (int i = 0; nodes && i < n; i++) {
      summary_node_free(&nodes[i]);
   }
   free(nodes);
}

static int64_t column_id_or_zero(sqlite3_stmt *stmt, int col) {
   return sqlite3_column_type(stmt, col) == SQLITE_NULL ? 0 : sqlite3_column_int64(stmt, col);
}

/* A row of NODE_COLUMNS; false when its text can't be copied. */
static bool summary_node_from_row(sqlite3_stmt *stmt, summary_node_t *node) {
   node->id = sqlite3_column_int64(stmt, 0);
   node->conversation_id = sqlite3_column_int64(stmt, 1);
   node->superseded_by = column_id_or_zero(stmt, 2);
   node->depth = sqlite3_column_int(stmt, 3);
   node->msg_id_start = sqlite3_column_int64(stmt, 4);
   node->msg_id_end = sqlite3_column_int64(stmt, 5);
   node->level = sqlite3_column_int(stmt, 6);
   const char *text = (const char *)sqlite3_column_text(stmt, 7);
   node->summary_text = text ? strdup(text) : NULL;
   node->token_count = sqlite3_column_int(stmt, 8);
   node->created_at = (time_t)sqlite3_column_int64(stmt, 9);
   return !text || node->summary_text;
}

/* The one node @p sql (binding @p key) finds. */
static int node_by(const char *sql, int64_t key, summary_node_t *node_out) {
   if (key <= 0 || !node_out) {
      return AUTH_DB_INVALID;
   }
   memset(node_out, 0, sizeof(*node_out));
   AUTH_DB_LOCK_OR_FAIL();
   sqlite3_stmt *s = NULL;
   if (sqlite3_prepare_v2(s_db.db, sql, -1, &s, NULL) != SQLITE_OK) {
      AUTH_DB_UNLOCK();
      return AUTH_DB_FAILURE;
   }
   sqlite3_bind_int64(s, 1, key);
   int rc = AUTH_DB_NOT_FOUND;
   if (sqlite3_step(s) == SQLITE_ROW) {
      rc = summary_node_from_row(s, node_out) ? AUTH_DB_SUCCESS : AUTH_DB_FAILURE;
   }
   sqlite3_finalize(s);
   AUTH_DB_UNLOCK();
   return rc;
}

int summary_node_get(int64_t node_id, summary_node_t *node_out) {
   return node_by("SELECT " NODE_COLUMNS " FROM summary_nodes WHERE id = ?", node_id, node_out);
}

int summary_node_active_stack(int64_t conv_id, summary_node_t **nodes_out, int *n_out) {
   if (conv_id <= 0 || !nodes_out || !n_out) {
      return AUTH_DB_INVALID;
   }
   *nodes_out = NULL;
   *n_out = 0;
   AUTH_DB_LOCK_OR_FAIL();
   sqlite3_stmt *s = NULL;
   if (sqlite3_prepare_v2(s_db.db,
                          "SELECT " NODE_COLUMNS " FROM summary_nodes WHERE conversation_id = ? "
                          "AND superseded_by IS NULL ORDER BY msg_id_start, id",
                          -1, &s, NULL) != SQLITE_OK) {
      AUTH_DB_UNLOCK();
      return AUTH_DB_FAILURE;
   }
   sqlite3_bind_int64(s, 1, conv_id);
   summary_node_t *nodes = NULL;
   int n = 0;
   int cap = 0;
   int rc = AUTH_DB_SUCCESS;
   while (rc == AUTH_DB_SUCCESS && sqlite3_step(s) == SQLITE_ROW) {
      if (n == cap) {
         cap = cap ? cap * 2 : 4;
         summary_node_t *grown = realloc(nodes, (size_t)cap * sizeof(*nodes));
         if (!grown) {
            rc = AUTH_DB_FAILURE;
            break;
         }
         nodes = grown;
      }
      memset(&nodes[n], 0, sizeof(nodes[n]));
      rc = summary_node_from_row(s, &nodes[n]) ? AUTH_DB_SUCCESS : AUTH_DB_FAILURE;
      n++;
   }
   sqlite3_finalize(s);
   AUTH_DB_UNLOCK();
   if (rc != AUTH_DB_SUCCESS) {
      summary_nodes_free(nodes, n);
      return rc;
   }
   *nodes_out = nodes;
   *n_out = n;
   return AUTH_DB_SUCCESS;
}

/* The index's columns of the nodes @p where (binding ?1 = @p key, ?2 =
 * @p max) picks, into @p out; how many it picks in all into *@p total_out
 * (may be NULL).  Message ids are global: a range's rows are its
 * conversation's in it, and its times those of the messages people see (no
 * request context). */
static int node_infos(const char *where,
                      int64_t key,
                      summary_node_info_t *out,
                      int max,
                      int *n_out,
                      int *total_out) {
   if (key <= 0 || !out || max <= 0 || !n_out) {
      return AUTH_DB_INVALID;
   }
   *n_out = 0;
   char sql[1024];
   snprintf(sql, sizeof(sql),
            "SELECT n.id, n.superseded_by, n.depth, n.msg_id_start, n.msg_id_end, n.token_count, "
            "(SELECT MIN(m.created_at) FROM messages m WHERE m.conversation_id = "
            "n.conversation_id AND m.kind IS NULL AND m.id BETWEEN n.msg_id_start "
            "AND n.msg_id_end), "
            "(SELECT MAX(m.created_at) FROM messages m WHERE m.conversation_id = "
            "n.conversation_id AND m.kind IS NULL AND m.id BETWEEN n.msg_id_start "
            "AND n.msg_id_end), "
            "COUNT(*) OVER () FROM summary_nodes n WHERE %s LIMIT ?2",
            where);
   AUTH_DB_LOCK_OR_FAIL();
   sqlite3_stmt *s = NULL;
   if (sqlite3_prepare_v2(s_db.db, sql, -1, &s, NULL) != SQLITE_OK) {
      AUTH_DB_UNLOCK();
      return AUTH_DB_FAILURE;
   }
   sqlite3_bind_int64(s, 1, key);
   sqlite3_bind_int(s, 2, max);
   int n = 0;
   int total = 0;
   int step;
   while ((step = sqlite3_step(s)) == SQLITE_ROW && n < max) {
      out[n] = (summary_node_info_t){
         .id = sqlite3_column_int64(s, 0),
         .superseded_by = column_id_or_zero(s, 1),
         .depth = sqlite3_column_int(s, 2),
         .msg_id_start = sqlite3_column_int64(s, 3),
         .msg_id_end = sqlite3_column_int64(s, 4),
         .token_count = sqlite3_column_int(s, 5),
         .first_at = (time_t)sqlite3_column_int64(s, 6),
         .last_at = (time_t)sqlite3_column_int64(s, 7),
      };
      total = sqlite3_column_int(s, 8);
      n++;
   }
   sqlite3_finalize(s);
   AUTH_DB_UNLOCK();
   if (step != SQLITE_ROW && step != SQLITE_DONE) {
      return AUTH_DB_FAILURE;
   }
   *n_out = n;
   if (total_out) {
      *total_out = total;
   }
   return AUTH_DB_SUCCESS;
}

int summary_node_index(int64_t conv_id,
                       summary_node_info_t *out,
                       int max,
                       int *n_out,
                       int *total_out) {
   /* The stack first, so it is listed whole however many nodes came since. */
   return node_infos("n.conversation_id = ?1 ORDER BY n.superseded_by IS NOT NULL, "
                     "n.msg_id_start DESC, n.id DESC",
                     conv_id, out, max, n_out, total_out);
}

int summary_node_replaced(int64_t node_id, summary_node_info_t *out, int max, int *n_out) {
   /* Only those inside its range: a rebuild links a wider node it made again
    * as several leaves to the last of them, which didn't replace it. */
   return node_infos("n.superseded_by = ?1 AND n.msg_id_start >= (SELECT s.msg_id_start FROM "
                     "summary_nodes s WHERE s.id = ?1) ORDER BY n.msg_id_start, n.id",
                     node_id, out, max, n_out, NULL);
}

/* Node @p a's leaves into @p out at *@p k (room for them all): the leaves of
 * the nodes it replaced inside its range, in turn, when those follow one
 * another, then its own past them when its range goes on; else (none replaced,
 * or they overlap) it alone over its range.  A replaced node starting before
 * it is not inside it: a rebuild links a node it made again as several leaves
 * to the last of them.  A leaf of depth 0 stands for no other node, whatever
 * it replaced (a conversation's first leaf replaces nodes its requests never
 * carried).  @p nodes are in range order. */
static void node_leaves(const summary_node_info_t *nodes,
                        int n,
                        const summary_node_info_t *a,
                        summary_leaf_t *out,
                        int *k) {
   int64_t end = 0;
   bool follow = true;
   int replaced = 0;
   for (int i = 0; a->depth > 0 && i < n; i++) {
      if (nodes[i].superseded_by == a->id && nodes[i].msg_id_start >= a->msg_id_start) {
         follow = follow && nodes[i].msg_id_start > end && nodes[i].msg_id_end <= a->msg_id_end;
         end = nodes[i].msg_id_end;
         replaced++;
      }
   }
   if (replaced == 0 || !follow) {
      out[(*k)++] = (summary_leaf_t){ a->id, a->msg_id_start, a->msg_id_end, replaced > 0 };
      return;
   }
   for (int i = 0; i < n; i++) {
      if (nodes[i].superseded_by == a->id && nodes[i].msg_id_start >= a->msg_id_start) {
         node_leaves(nodes, n, &nodes[i], out, k);
      }
   }
   if (a->msg_id_end > end) {
      out[(*k)++] = (summary_leaf_t){ a->id, end + 1, a->msg_id_end, 0 };
   }
}

int summary_node_leaves(int64_t conv_id, summary_leaf_t *out, int max, int *n_out) {
   if (conv_id <= 0 || !out || max <= 0 || !n_out) {
      return AUTH_DB_INVALID;
   }
   *n_out = 0;
   AUTH_DB_LOCK_OR_FAIL();
   /* Every node, superseded ones included (the bound is on the leaves they
    * make, below): read in growing room. */
   int cap = max;
   summary_node_info_t *nodes = calloc((size_t)cap, sizeof(*nodes));
   sqlite3_stmt *s = NULL;
   int rc = nodes && sqlite3_prepare_v2(
                         s_db.db,
                         "SELECT id, superseded_by, msg_id_start, msg_id_end, depth FROM "
                         "summary_nodes WHERE conversation_id = ? ORDER BY msg_id_start, id",
                         -1, &s, NULL) == SQLITE_OK
                ? AUTH_DB_SUCCESS
                : AUTH_DB_FAILURE;
   int n = 0;
   if (rc == AUTH_DB_SUCCESS) {
      sqlite3_bind_int64(s, 1, conv_id);
      int step;
      while ((step = sqlite3_step(s)) == SQLITE_ROW) {
         if (n == cap) {
            summary_node_info_t *grown = realloc(nodes, (size_t)cap * 2 * sizeof(*nodes));
            if (!grown) {
               break;
            }
            nodes = grown;
            cap *= 2;
         }
         nodes[n++] = (summary_node_info_t){ .id = sqlite3_column_int64(s, 0),
                                             .superseded_by = column_id_or_zero(s, 1),
                                             .msg_id_start = sqlite3_column_int64(s, 2),
                                             .msg_id_end = sqlite3_column_int64(s, 3),
                                             .depth = sqlite3_column_int(s, 4) };
      }
      rc = step == SQLITE_DONE ? AUTH_DB_SUCCESS : AUTH_DB_FAILURE;
   }
   sqlite3_finalize(s);
   AUTH_DB_UNLOCK();
   /* A node is one leaf at most, and a node's own leaf past those it replaced
    * one more: room for twice the nodes. */
   summary_leaf_t *all = rc == AUTH_DB_SUCCESS ? calloc((size_t)(2 * n) + 1, sizeof(*all)) : NULL;
   int k = 0;
   for (int i = 0; all && i < n; i++) {
      if (nodes[i].superseded_by == 0) {
         node_leaves(nodes, n, &nodes[i], all, &k);
      }
   }
   free(nodes);
   if (rc == AUTH_DB_SUCCESS && !all) {
      rc = AUTH_DB_FAILURE;
   } else if (rc == AUTH_DB_SUCCESS && k > max) {
      rc = AUTH_DB_INVALID;
   }
   if (rc == AUTH_DB_SUCCESS) {
      memcpy(out, all, (size_t)k * sizeof(*out));
      *n_out = k;
   }
   free(all);
   return rc;
}

int auth_db_summary_span(sqlite3 *db,
                         int64_t conv_id,
                         int64_t first_id,
                         int64_t last_id,
                         bool cumulative,
                         int64_t *start_out,
                         time_t *first_at_out,
                         time_t *last_at_out) {
   int64_t start = first_id > 0 && first_id <= last_id ? first_id : last_id;
   sqlite3_stmt *s = NULL;
   int rc = AUTH_DB_SUCCESS;
   if (cumulative) {
      if (sqlite3_prepare_v2(db,
                             "SELECT MIN(?2, COALESCE((SELECT MIN(msg_id_start) FROM "
                             "summary_nodes WHERE conversation_id = ?1), (SELECT MIN(id) FROM "
                             "messages WHERE conversation_id = ?1), ?2))",
                             -1, &s, NULL) != SQLITE_OK) {
         return AUTH_DB_FAILURE;
      }
      sqlite3_bind_int64(s, 1, conv_id);
      sqlite3_bind_int64(s, 2, start);
      rc = sqlite3_step(s) == SQLITE_ROW ? AUTH_DB_SUCCESS : AUTH_DB_FAILURE;
      start = rc == AUTH_DB_SUCCESS ? sqlite3_column_int64(s, 0) : 0;
      sqlite3_finalize(s);
      s = NULL;
   }
   if (rc != AUTH_DB_SUCCESS ||
       sqlite3_prepare_v2(
           db,
           "SELECT COALESCE(MIN(created_at), 0), COALESCE(MAX(created_at), 0) "
           "FROM messages WHERE conversation_id = ? AND kind IS NULL AND id BETWEEN ? AND ?",
           -1, &s, NULL) != SQLITE_OK) {
      return AUTH_DB_FAILURE;
   }
   sqlite3_bind_int64(s, 1, conv_id);
   sqlite3_bind_int64(s, 2, start);
   sqlite3_bind_int64(s, 3, last_id);
   rc = sqlite3_step(s) == SQLITE_ROW ? AUTH_DB_SUCCESS : AUTH_DB_FAILURE;
   if (rc == AUTH_DB_SUCCESS) {
      *start_out = start;
      *first_at_out = (time_t)sqlite3_column_int64(s, 0);
      *last_at_out = (time_t)sqlite3_column_int64(s, 1);
   }
   sqlite3_finalize(s);
   return rc;
}

int summary_node_span(int64_t conv_id,
                      int64_t first_id,
                      int64_t last_id,
                      bool cumulative,
                      int64_t *start_out,
                      time_t *first_at_out,
                      time_t *last_at_out) {
   if (conv_id <= 0 || last_id <= 0 || !start_out || !first_at_out || !last_at_out) {
      return AUTH_DB_INVALID;
   }
   AUTH_DB_LOCK_OR_FAIL();
   const int rc = auth_db_summary_span(s_db.db, conv_id, first_id, last_id, cumulative, start_out,
                                       first_at_out, last_at_out);
   AUTH_DB_UNLOCK();
   return rc;
}

/* @p t in @p zone, as the label shows it. */
static void label_time(const tz_t *zone, time_t t, char out[LABEL_TIME_MAX]) {
   struct tm tm;
   tz_local(zone, t, &tm);
   if (strftime(out, LABEL_TIME_MAX, "%Y-%m-%d %H:%M", &tm) == 0) {
      out[0] = '\0';
   }
}

char *summary_node_labelled_range(int64_t conv_id,
                                  const char *body,
                                  int64_t first_id,
                                  int64_t last_id,
                                  time_t from,
                                  time_t until,
                                  const tz_t *zone) {
   int64_t start = 0;
   if (last_id > 0 && summary_node_span(conv_id, first_id, last_id, false, &start, &from, &until) !=
                          AUTH_DB_SUCCESS) {
      from = until = 0; /* the label names the rows alone */
   }
   return summary_node_labelled(body, first_id, last_id, from, until, zone);
}

char *summary_node_labelled(const char *body,
                            int64_t first_id,
                            int64_t last_id,
                            time_t first_at,
                            time_t last_at,
                            const tz_t *zone) {
   char ids[LABEL_IDS_MAX] = "";
   char times[LABEL_TIMES_MAX] = "";
   if (last_id > 0) {
      snprintf(ids, sizeof(ids), LABEL_SEP "messages %lld-%lld",
               (long long)(first_id > 0 ? first_id : last_id), (long long)last_id);
   }
   if (first_at > 0 && last_at > 0) {
      char first[LABEL_TIME_MAX];
      char last[LABEL_TIME_MAX];
      label_time(zone, first_at, first);
      label_time(zone, last_at, last);
      snprintf(times, sizeof(times), LABEL_SEP "%s - %s", first, last);
   }
   char label[LABEL_MAX];
   snprintf(label, sizeof(label), "[Summary%s%s]", ids, times);
   const size_t len = strlen(label) + 1 + strlen(body ? body : "") + 1;
   char *out = malloc(len);
   if (out) {
      snprintf(out, len, "%s\n%s", label, body ? body : "");
   }
   return out;
}
