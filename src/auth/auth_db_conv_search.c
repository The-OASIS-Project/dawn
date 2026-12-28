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
 * Finding where in a conversation something was said (auth_db_conv_search.h).
 */

#define AUTH_DB_INTERNAL_ALLOWED

#include "auth/auth_db_conv_search.h"

#include <sqlite3.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "auth/auth_db_internal.h"
#include "logging.h"
#include "utils/string_utils.h"

/* One term's match, counted (1 or 0) toward a message's score.  The term is
 * bound lowercase; SQLite's lower() folds ASCII only, as the caller does. */
#define TERM_MATCH "(instr(lower(m.content), ?%d) > 0)"
/* One TERM_MATCH as written, with its joiner and a two-digit index. */
#define TERM_MATCH_MAX 48

/* Caller holds the lock.  SUCCESS when @p conv_id is @p user_id's, FORBIDDEN
 * when it isn't (or doesn't exist), FAILURE on a read error. */
static int owned_or_forbidden_locked(int64_t conv_id, int user_id) {
   const int rc = user_id > 0 ? conv_db_owned_locked(conv_id, user_id) : AUTH_DB_NOT_FOUND;
   return rc == AUTH_DB_NOT_FOUND ? AUTH_DB_FORBIDDEN : rc;
}

/* A tool result row is left out when the call it answers was to the skipped
 * tool: the ids of the conversation's calls to it, gathered once (a list the
 * query builds a single time, not a lookup per row).  The bare kind is a's:
 * json_each has no such column. */
#define SKIP_TOOL_ROWS                                                                      \
   "AND NOT (m.role = 'tool' AND m.tool_call_id IS NOT NULL AND m.tool_call_id IN (SELECT " \
   "json_extract(j.value, '$.id') "                                                         \
   "FROM messages a, json_each(CASE WHEN json_valid(a.tool_calls) THEN a.tool_calls ELSE "  \
   "'[]' END) j WHERE a.conversation_id = ? AND kind IS NULL AND a.role = 'assistant' "     \
   "AND a.tool_calls IS NOT NULL AND json_extract(j.value, '$.function.name') = ?)) "

int conv_db_search_messages(int64_t conv_id,
                            int user_id,
                            const conv_search_t *s,
                            message_callback_t callback,
                            void *ctx) {
   if (conv_id <= 0 || !s || !callback || s->n_terms < 1 || s->n_terms > CONV_SEARCH_MAX_TERMS ||
       s->limit <= 0) {
      return AUTH_DB_INVALID;
   }
   char score[CONV_SEARCH_MAX_TERMS * TERM_MATCH_MAX];
   size_t used = 0;
   for (int i = 0; i < s->n_terms; i++) {
      used += (size_t)snprintf(score + used, sizeof(score) - used, "%s" TERM_MATCH,
                               i > 0 ? " + " : "", i + 1);
   }
   char sql[2048];
   snprintf(sql, sizeof(sql),
            "SELECT id, conversation_id, role, content, created_at FROM ("
            "SELECT m.id, m.conversation_id, m.role, m.content, m.created_at, (%s) AS hits "
            "FROM messages m INNER JOIN conversations c ON m.conversation_id = c.id "
            "WHERE m.conversation_id = ? AND c.user_id = ? %s"
            "AND m.kind IS NULL AND m.id BETWEEN ? AND ? "
            "AND m.created_at >= ? AND m.created_at < ? " SKIP_TOOL_ROWS
            ") WHERE hits > 0 ORDER BY hits DESC, id DESC LIMIT ?",
            score, s->include_private ? "" : "AND c.is_private = 0 ");

   AUTH_DB_LOCK_OR_FAIL();
   int result = owned_or_forbidden_locked(conv_id, user_id);
   if (result != AUTH_DB_SUCCESS) {
      AUTH_DB_UNLOCK();
      return result;
   }
   sqlite3_stmt *st = NULL;
   if (sqlite3_prepare_v2(s_db.db, sql, -1, &st, NULL) != SQLITE_OK) {
      OLOG_ERROR("conv_db_search_messages: prepare failed: %s", sqlite3_errmsg(s_db.db));
      AUTH_DB_UNLOCK();
      return AUTH_DB_FAILURE;
   }
   int p = 1;
   for (int i = 0; i < s->n_terms; i++) {
      sqlite3_bind_text(st, p++, s->terms[i], -1, SQLITE_STATIC);
   }
   sqlite3_bind_int64(st, p++, conv_id);
   sqlite3_bind_int(st, p++, user_id);
   sqlite3_bind_int64(st, p++, s->start_id > 0 ? s->start_id : 0);
   sqlite3_bind_int64(st, p++, s->end_id > 0 ? s->end_id : INT64_MAX);
   sqlite3_bind_int64(st, p++, s->since > 0 ? (int64_t)s->since : 0);
   sqlite3_bind_int64(st, p++, s->until > 0 ? (int64_t)s->until : INT64_MAX);
   sqlite3_bind_int64(st, p++, conv_id);
   sqlite3_bind_text(st, p++, s->skip_tool, -1, SQLITE_STATIC); /* NULL: none skipped */
   sqlite3_bind_int(st, p++, s->limit);

   int rc;
   while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
      conversation_message_t msg = { 0 };
      msg.id = sqlite3_column_int64(st, 0);
      msg.conversation_id = sqlite3_column_int64(st, 1);
      const char *role = (const char *)sqlite3_column_text(st, 2);
      if (role) {
         safe_strscpy(msg.role, role);
      }
      msg.content = (char *)sqlite3_column_text(st, 3);
      msg.created_at = (time_t)sqlite3_column_int64(st, 4);
      if (callback(&msg, ctx) != 0) {
         break;
      }
   }
   result = (rc == SQLITE_DONE || rc == SQLITE_ROW) ? AUTH_DB_SUCCESS : AUTH_DB_FAILURE;
   if (result != AUTH_DB_SUCCESS) {
      OLOG_ERROR("conv_db_search_messages: step failed: %s", sqlite3_errmsg(s_db.db));
   }
   sqlite3_finalize(st);
   AUTH_DB_UNLOCK();
   return result;
}

int conv_db_ids_in_window(int64_t conv_id,
                          int user_id,
                          time_t since,
                          time_t until,
                          int64_t *first_out,
                          int64_t *last_out) {
   if (conv_id <= 0 || !first_out || !last_out) {
      return AUTH_DB_INVALID;
   }
   *first_out = 0;
   *last_out = 0;
   AUTH_DB_LOCK_OR_FAIL();
   int result = owned_or_forbidden_locked(conv_id, user_id);
   if (result != AUTH_DB_SUCCESS) {
      AUTH_DB_UNLOCK();
      return result;
   }
   sqlite3_stmt *st = NULL;
   if (sqlite3_prepare_v2(s_db.db,
                          "SELECT MIN(id), MAX(id) FROM messages WHERE conversation_id = ? "
                          "AND kind IS NULL AND created_at >= ? AND created_at < ?",
                          -1, &st, NULL) != SQLITE_OK) {
      OLOG_ERROR("conv_db_ids_in_window: prepare failed: %s", sqlite3_errmsg(s_db.db));
      AUTH_DB_UNLOCK();
      return AUTH_DB_FAILURE;
   }
   sqlite3_bind_int64(st, 1, conv_id);
   sqlite3_bind_int64(st, 2, since > 0 ? (int64_t)since : 0);
   sqlite3_bind_int64(st, 3, until > 0 ? (int64_t)until : INT64_MAX);
   if (sqlite3_step(st) == SQLITE_ROW) {
      *first_out = sqlite3_column_int64(st, 0); /* NULL (no rows) reads as 0 */
      *last_out = sqlite3_column_int64(st, 1);
   } else {
      result = AUTH_DB_FAILURE;
      OLOG_ERROR("conv_db_ids_in_window: step failed: %s", sqlite3_errmsg(s_db.db));
   }
   sqlite3_finalize(st);
   AUTH_DB_UNLOCK();
   return result;
}
