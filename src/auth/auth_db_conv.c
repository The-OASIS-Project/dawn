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
 * the project author(s). Contributions include any modifications,
 * enhancements, or additions to the project. These contributions become
 * part of the project and are adopted by the project author(s).
 *
 * Authentication Database - Conversation History Module
 *
 * Handles user conversation storage and retrieval:
 * - Create, get, list, rename, delete conversations
 * - Add and retrieve messages
 * - Search by title and content
 * - Conversation continuation (compaction)
 * - Context token tracking
 */

#define AUTH_DB_INTERNAL_ALLOWED
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "auth/auth_db_conv_prefix.h"
#include "auth/auth_db_internal.h"
#include "core/conv_turn_lease.h"
#include "core/outside_kind.h"
#include "llm/llm_context_text.h"
#include "logging.h"
#include "prompts.h"
#include "tools/tool_registry.h" /* the frame names CONV_TOOL_FRAME_KIND_SQL reads */
#include "utils/string_utils.h"

/* Weak no-op fallback for the WebUI "conversation list changed, update" broadcast.
 * When WebUI is on, the strong override in src/webui/webui_broadcasts.c wins the
 * link and emits the WS frame; this weak def is the fallback everywhere else. Unlike
 * calendar_broadcast_events_changed (whose weak stub is #ifndef ENABLE_WEBUI), this
 * one is defined UNCONDITIONALLY and weakly, because the CALLER lives in
 * auth_db_conv.c — which several standalone test binaries in tests/ bare-link WITH
 * ENABLE_WEBUI defined but WITHOUT webui_broadcasts.c (test_blob_migration,
 * test_v69/v70_migration, test_image_store, test_ota, test_document_original_store).
 * An #ifndef guard would compile the fallback out of those builds and leave the
 * symbol undefined at link (a green `make dawn` but a red `tests-ci`). weak+strong
 * resolves to the strong daemon def with no double-definition. Phase-7 weak-symbol
 * consolidation candidate. */
void conversation_list_changed_notify(int user_id, int64_t conv_id, conv_list_change_t reason)
    __attribute__((weak));
void conversation_list_changed_notify(int user_id, int64_t conv_id, conv_list_change_t reason) {
   (void)user_id;
   (void)conv_id;
   (void)reason;
}

/* =============================================================================
 * Helper Functions
 * ============================================================================= */

/**
 * @brief Build a LIKE pattern with escaped wildcards
 *
 * Escapes SQL LIKE wildcards (%, _, \) in the input and wraps with %...%
 * Uses backslash as the escape character.
 *
 * @param query Input search query
 * @param pattern Output buffer for escaped pattern
 * @param pattern_size Size of output buffer
 */
static void build_like_pattern(const char *query, char *pattern, size_t pattern_size) {
   if (!query || !pattern || pattern_size < 4) {
      if (pattern && pattern_size > 0) {
         pattern[0] = '\0';
      }
      return;
   }

   size_t j = 0;
   pattern[j++] = '%'; /* Leading wildcard */

   for (size_t i = 0; query[i] && j < pattern_size - 2; i++) {
      char c = query[i];
      /* Escape LIKE special characters: % _ \ */
      if (c == '%' || c == '_' || c == '\\') {
         if (j < pattern_size - 3) {
            pattern[j++] = '\\';
            pattern[j++] = c;
         }
      } else {
         pattern[j++] = c;
      }
   }

   if (j < pattern_size - 1) {
      pattern[j++] = '%'; /* Trailing wildcard */
   }
   pattern[j] = '\0';
}

/* =============================================================================
 * Conversation CRUD Operations
 * ============================================================================= */

int conv_db_create(int user_id, const char *title, int64_t *conv_id_out) {
   return conv_db_create_ex(user_id, title, NULL, false, conv_id_out);
}

int conv_db_create_with_origin(int user_id,
                               const char *title,
                               const char *origin,
                               int64_t *conv_id_out) {
   return conv_db_create_ex(user_id, title, origin, false, conv_id_out);
}

int conv_db_create_ex(int user_id,
                      const char *title,
                      const char *origin,
                      bool is_private,
                      int64_t *conv_id_out) {
   return conv_db_create_claimed(user_id, title, origin, is_private, NULL, conv_id_out);
}

int conv_db_create_claimed(int user_id,
                           const char *title,
                           const char *origin,
                           bool is_private,
                           conv_create_claim_t *claim,
                           int64_t *conv_id_out) {
   if (claim) {
      claim->claimed = false;
   }
   if (user_id <= 0 || !conv_id_out) {
      return AUTH_DB_INVALID;
   }

   /* Use 'webui' as default origin if not specified */
   const bool webui = !origin || !origin[0] || strcmp(origin, "webui") == 0;
   const char *safe_origin = webui ? "webui" : origin;

   /* Default title if none given, truncated without splitting a UTF-8
    * character: invalid UTF-8 in a stored title breaks the whole
    * conversation-list JSON frame on the client. */
   char safe_title[CONV_TITLE_MAX];
   if (title && title[0] != '\0') {
      size_t cut = strlen(title);
      if (cut > CONV_TITLE_MAX - 1) {
         cut = CONV_TITLE_MAX - 1;
         while (cut > 0 && ((unsigned char)title[cut] & 0xC0) == 0x80) {
            cut--;
         }
      }
      memcpy(safe_title, title, cut);
      safe_title[cut] = '\0';
   } else {
      safe_strscpy(safe_title, webui ? "New Conversation" : "Voice Conversation");
   }

   AUTH_DB_LOCK_OR_FAIL();

   /* Check conversation limit per user */
   if (CONV_MAX_PER_USER > 0) {
      sqlite3_reset(s_db.stmt_conv_count);
      sqlite3_bind_int(s_db.stmt_conv_count, 1, user_id);
      if (sqlite3_step(s_db.stmt_conv_count) == SQLITE_ROW) {
         int count = sqlite3_column_int(s_db.stmt_conv_count, 0);
         if (count >= CONV_MAX_PER_USER) {
            sqlite3_reset(s_db.stmt_conv_count);
            AUTH_DB_UNLOCK();
            return AUTH_DB_LIMIT_EXCEEDED;
         }
      }
      sqlite3_reset(s_db.stmt_conv_count);
   }

   time_t now = time(NULL);
   sqlite3_reset(s_db.stmt_conv_create_origin);
   sqlite3_bind_int(s_db.stmt_conv_create_origin, 1, user_id);
   sqlite3_bind_text(s_db.stmt_conv_create_origin, 2, safe_title, -1, SQLITE_TRANSIENT);
   sqlite3_bind_int64(s_db.stmt_conv_create_origin, 3, (int64_t)now);
   sqlite3_bind_int64(s_db.stmt_conv_create_origin, 4, (int64_t)now);
   sqlite3_bind_text(s_db.stmt_conv_create_origin, 5, safe_origin, -1, SQLITE_TRANSIENT);
   sqlite3_bind_int64(s_db.stmt_conv_create_origin, 6, (int64_t)now); /* anchor_date = now (v42) */
   sqlite3_bind_int(s_db.stmt_conv_create_origin, 7, is_private ? 1 : 0);

   int rc = sqlite3_step(s_db.stmt_conv_create_origin);
   sqlite3_reset(s_db.stmt_conv_create_origin);

   if (rc != SQLITE_DONE) {
      OLOG_ERROR("conv_db_create: insert failed: %s", sqlite3_errmsg(s_db.db));
      AUTH_DB_UNLOCK();
      return AUTH_DB_FAILURE;
   }

   *conv_id_out = sqlite3_last_insert_rowid(s_db.db);

   AUTH_DB_UNLOCK();

   /* Before the list is told: a turn begun from it then waits for the creator. */
   if (claim) {
      claim->claimed = conv_turn_lease_claim_new(*conv_id_out, claim->session, claim->token);
   }
   OLOG_INFO("Created %s%s conversation %lld for user %d", is_private ? "private " : "",
             safe_origin, (long long)*conv_id_out, user_id);
   conversation_list_changed_notify(user_id, *conv_id_out, CONV_LIST_CHANGE_CREATED);
   return AUTH_DB_SUCCESS;
}

int conv_db_reassign(int64_t conv_id, int new_user_id) {
   if (conv_id <= 0 || new_user_id <= 0) {
      return AUTH_DB_INVALID;
   }

   AUTH_DB_LOCK_OR_FAIL();

   /* Verify target user exists before reassigning */
   const char *check_sql = "SELECT 1 FROM users WHERE id = ?";
   sqlite3_stmt *check_stmt;
   int rc = sqlite3_prepare_v2(s_db.db, check_sql, -1, &check_stmt, NULL);
   if (rc != SQLITE_OK) {
      OLOG_ERROR("conv_db_reassign: user check prepare failed: %s", sqlite3_errmsg(s_db.db));
      AUTH_DB_UNLOCK();
      return AUTH_DB_FAILURE;
   }
   sqlite3_bind_int(check_stmt, 1, new_user_id);
   rc = sqlite3_step(check_stmt);
   sqlite3_finalize(check_stmt);
   if (rc != SQLITE_ROW) {
      OLOG_WARNING("conv_db_reassign: target user %d does not exist", new_user_id);
      AUTH_DB_UNLOCK();
      return AUTH_DB_INVALID;
   }

   /* Update conversation to new user */
   sqlite3_reset(s_db.stmt_conv_reassign);
   sqlite3_bind_int(s_db.stmt_conv_reassign, 1, new_user_id);
   sqlite3_bind_int64(s_db.stmt_conv_reassign, 2, conv_id);

   rc = sqlite3_step(s_db.stmt_conv_reassign);
   int changes = sqlite3_changes(s_db.db);
   sqlite3_reset(s_db.stmt_conv_reassign);

   AUTH_DB_UNLOCK();

   if (rc != SQLITE_DONE) {
      OLOG_ERROR("conv_db_reassign: update failed: %s", sqlite3_errmsg(s_db.db));
      return AUTH_DB_FAILURE;
   }

   if (changes == 0) {
      return AUTH_DB_NOT_FOUND;
   }

   OLOG_INFO("Reassigned conversation %lld to user %d", (long long)conv_id, new_user_id);
   return AUTH_DB_SUCCESS;
}

int conv_db_get(int64_t conv_id, int user_id, conversation_t *conv_out) {
   if (conv_id <= 0 || !conv_out) {
      return AUTH_DB_INVALID;
   }

   AUTH_DB_LOCK_OR_FAIL();

   sqlite3_reset(s_db.stmt_conv_get);
   sqlite3_bind_int64(s_db.stmt_conv_get, 1, conv_id);

   int rc = sqlite3_step(s_db.stmt_conv_get);
   if (rc != SQLITE_ROW) {
      sqlite3_reset(s_db.stmt_conv_get);
      AUTH_DB_UNLOCK();
      return (rc == SQLITE_DONE) ? AUTH_DB_NOT_FOUND : AUTH_DB_FAILURE;
   }

   /* Check ownership */
   int owner_id = sqlite3_column_int(s_db.stmt_conv_get, 1);
   if (owner_id != user_id) {
      sqlite3_reset(s_db.stmt_conv_get);
      AUTH_DB_UNLOCK();
      return AUTH_DB_FORBIDDEN;
   }

   memset(conv_out, 0, sizeof(*conv_out));
   conv_out->id = sqlite3_column_int64(s_db.stmt_conv_get, 0);
   conv_out->user_id = owner_id;

   const char *title = (const char *)sqlite3_column_text(s_db.stmt_conv_get, 2);
   if (title) {
      safe_strscpy(conv_out->title, title);
   }

   conv_out->created_at = (time_t)sqlite3_column_int64(s_db.stmt_conv_get, 3);
   conv_out->updated_at = (time_t)sqlite3_column_int64(s_db.stmt_conv_get, 4);
   conv_out->message_count = sqlite3_column_int(s_db.stmt_conv_get, 5);
   conv_out->is_archived = sqlite3_column_int(s_db.stmt_conv_get, 6) != 0;
   conv_out->context_tokens = sqlite3_column_int(s_db.stmt_conv_get, 7);
   conv_out->context_max = sqlite3_column_int(s_db.stmt_conv_get, 8);

   /* Continuation fields (schema v7+) */
   conv_out->continued_from = sqlite3_column_int64(s_db.stmt_conv_get, 9);
   const char *summary = (const char *)sqlite3_column_text(s_db.stmt_conv_get, 10);
   conv_out->compaction_summary = summary ? strdup(summary) : NULL;

   /* Per-conversation LLM settings (schema v11+) */
   const char *llm_type = (const char *)sqlite3_column_text(s_db.stmt_conv_get, 11);
   if (llm_type) {
      safe_strscpy(conv_out->llm_type, llm_type);
   }
   const char *cloud_provider = (const char *)sqlite3_column_text(s_db.stmt_conv_get, 12);
   if (cloud_provider) {
      safe_strscpy(conv_out->cloud_provider, cloud_provider);
   }
   const char *model = (const char *)sqlite3_column_text(s_db.stmt_conv_get, 13);
   if (model) {
      safe_strscpy(conv_out->model, model);
   }
   const char *tools_mode = (const char *)sqlite3_column_text(s_db.stmt_conv_get, 14);
   if (tools_mode) {
      safe_strscpy(conv_out->tools_mode, tools_mode);
   }
   const char *thinking_mode = (const char *)sqlite3_column_text(s_db.stmt_conv_get, 15);
   if (thinking_mode) {
      safe_strscpy(conv_out->thinking_mode, thinking_mode);
   }

   /* Privacy flag (schema v16+) */
   conv_out->is_private = sqlite3_column_int(s_db.stmt_conv_get, 16) != 0;

   /* Origin field (schema v17+) */
   const char *origin = (const char *)sqlite3_column_text(s_db.stmt_conv_get, 17);
   if (origin) {
      safe_strscpy(conv_out->origin, origin);
   } else {
      strcpy(conv_out->origin, "webui"); /* Default for old conversations */
   }

   /* Reasoning effort (schema v36+) */
   const char *reasoning_effort = (const char *)sqlite3_column_text(s_db.stmt_conv_get, 18);
   if (reasoning_effort) {
      safe_strscpy(conv_out->reasoning_effort, reasoning_effort);
   }

   /* Compaction watermark (schema v67+) */
   conv_out->context_watermark_msg_id = sqlite3_column_int64(s_db.stmt_conv_get, 19);

   /* Pinned flag (schema v69+) */
   conv_out->is_pinned = sqlite3_column_int(s_db.stmt_conv_get, 20) != 0;

   sqlite3_reset(s_db.stmt_conv_get);
   AUTH_DB_UNLOCK();

   return AUTH_DB_SUCCESS;
}

void conv_free(conversation_t *conv) {
   if (!conv)
      return;
   if (conv->compaction_summary) {
      free(conv->compaction_summary);
      conv->compaction_summary = NULL;
   }
}

static int create_continuation(int user_id,
                               int64_t parent_id,
                               const char *compaction_summary,
                               int64_t *conv_id_out) {
   if (user_id <= 0 || parent_id <= 0 || !conv_id_out) {
      return AUTH_DB_INVALID;
   }
   AUTH_DB_LOCK_OR_FAIL();
   const char *sql_archive = "UPDATE conversations SET is_archived = 1, updated_at = ? "
                             "WHERE id = ? AND user_id = ?";
   sqlite3_stmt *stmt = NULL;
   int rc = sqlite3_prepare_v2(s_db.db, sql_archive, -1, &stmt, NULL);
   if (rc != SQLITE_OK) {
      OLOG_ERROR("conv_db_create_continuation: prepare archive failed: %s",
                 sqlite3_errmsg(s_db.db));
      AUTH_DB_UNLOCK();
      return AUTH_DB_FAILURE;
   }

   time_t now = time(NULL);
   sqlite3_bind_int64(stmt, 1, (int64_t)now);
   sqlite3_bind_int64(stmt, 2, parent_id);
   sqlite3_bind_int(stmt, 3, user_id);

   rc = sqlite3_step(stmt);
   if (rc != SQLITE_DONE) {
      OLOG_ERROR("conv_db_create_continuation: archive failed: %s", sqlite3_errmsg(s_db.db));
      sqlite3_finalize(stmt);
      AUTH_DB_UNLOCK();
      return AUTH_DB_FAILURE;
   }

   int changes = sqlite3_changes(s_db.db);
   sqlite3_finalize(stmt);

   if (changes == 0) {
      /* Parent not found or doesn't belong to user */
      AUTH_DB_UNLOCK();
      return AUTH_DB_NOT_FOUND;
   }

   /* Get parent title and LLM settings for the continuation */
   const char *sql_get_parent = "SELECT title, llm_type, cloud_provider, model, tools_mode, "
                                "thinking_mode, reasoning_effort, "
                                "is_private FROM conversations WHERE id = ?";
   rc = sqlite3_prepare_v2(s_db.db, sql_get_parent, -1, &stmt, NULL);
   if (rc != SQLITE_OK) {
      AUTH_DB_UNLOCK();
      return AUTH_DB_FAILURE;
   }
   sqlite3_bind_int64(stmt, 1, parent_id);

   char parent_title[CONV_TITLE_MAX] = "Continued";
   char parent_llm_type[16] = "";
   char parent_cloud_provider[16] = "";
   char parent_model[64] = "";
   char parent_tools_mode[16] = "";
   char parent_thinking_mode[16] = "";
   char parent_reasoning_effort[16] = "";
   /* A continuation carries the parent's compaction summary, so it must be at
    * least as private as the parent; otherwise that summary reaches memory. */
   int parent_private = 0;

   if (sqlite3_step(stmt) == SQLITE_ROW) {
      const char *title = (const char *)sqlite3_column_text(stmt, 0);
      if (title) {
         snprintf(parent_title, sizeof(parent_title), "%s (cont.)", title);
      }
      /* Copy parent LLM settings (explicit null termination for safety) */
      const char *val;
      if ((val = (const char *)sqlite3_column_text(stmt, 1)) != NULL) {
         safe_strscpy(parent_llm_type, val);
      }
      if ((val = (const char *)sqlite3_column_text(stmt, 2)) != NULL) {
         safe_strscpy(parent_cloud_provider, val);
      }
      if ((val = (const char *)sqlite3_column_text(stmt, 3)) != NULL) {
         safe_strscpy(parent_model, val);
      }
      if ((val = (const char *)sqlite3_column_text(stmt, 4)) != NULL) {
         safe_strscpy(parent_tools_mode, val);
      }
      if ((val = (const char *)sqlite3_column_text(stmt, 5)) != NULL) {
         safe_strscpy(parent_thinking_mode, val);
      }
      if ((val = (const char *)sqlite3_column_text(stmt, 6)) != NULL) {
         safe_strscpy(parent_reasoning_effort, val);
      }
      parent_private = sqlite3_column_int(stmt, 7);
   }
   sqlite3_finalize(stmt);

   /* Create continuation conversation with inherited LLM settings.
    * anchor_date (v42) is set to now() rather than inherited — relative phrases
    * in the continuation should resolve against the continuation's start, not
    * the parent's.  In the dominant case (compaction-driven continuation in the
    * same session) the choice is functionally equivalent to inheriting because
    * both anchors fall on the same calendar day; the divergence matters only
    * for forks resumed days+ later, where time(NULL) is unambiguously correct. */
   const char *sql_create =
       "INSERT INTO conversations (user_id, title, created_at, updated_at, continued_from, "
       "compaction_summary, llm_type, cloud_provider, model, tools_mode, thinking_mode, "
       "reasoning_effort, anchor_date, is_private, outside) "
       /* The parent's floor as it is now; a later rise reaches the child
        * through the walk in conv_db_get_outside, and deleting the parent
        * hands its floor down (continuations_take_floor_locked). */
       "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, (SELECT outside FROM conversations "
       "WHERE id = ?5))";
   rc = sqlite3_prepare_v2(s_db.db, sql_create, -1, &stmt, NULL);
   if (rc != SQLITE_OK) {
      OLOG_ERROR("conv_db_create_continuation: prepare insert failed: %s", sqlite3_errmsg(s_db.db));
      AUTH_DB_UNLOCK();
      return AUTH_DB_FAILURE;
   }

   sqlite3_bind_int(stmt, 1, user_id);
   sqlite3_bind_text(stmt, 2, parent_title, -1, SQLITE_TRANSIENT);
   sqlite3_bind_int64(stmt, 3, (int64_t)now);
   sqlite3_bind_int64(stmt, 4, (int64_t)now);
   sqlite3_bind_int64(stmt, 5, parent_id);
   if (compaction_summary) {
      sqlite3_bind_text(stmt, 6, compaction_summary, -1, SQLITE_TRANSIENT);
   } else {
      sqlite3_bind_null(stmt, 6);
   }
   /* Bind inherited LLM settings */
   sqlite3_bind_text(stmt, 7, parent_llm_type, -1, SQLITE_TRANSIENT);
   sqlite3_bind_text(stmt, 8, parent_cloud_provider, -1, SQLITE_TRANSIENT);
   sqlite3_bind_text(stmt, 9, parent_model, -1, SQLITE_TRANSIENT);
   sqlite3_bind_text(stmt, 10, parent_tools_mode, -1, SQLITE_TRANSIENT);
   sqlite3_bind_text(stmt, 11, parent_thinking_mode, -1, SQLITE_TRANSIENT);
   sqlite3_bind_text(stmt, 12, parent_reasoning_effort, -1, SQLITE_TRANSIENT);
   sqlite3_bind_int64(stmt, 13, (int64_t)now);
   sqlite3_bind_int(stmt, 14, parent_private != 0);

   rc = sqlite3_step(stmt);
   sqlite3_finalize(stmt);

   if (rc != SQLITE_DONE) {
      OLOG_ERROR("conv_db_create_continuation: insert failed: %s", sqlite3_errmsg(s_db.db));
      AUTH_DB_UNLOCK();
      return AUTH_DB_FAILURE;
   }

   *conv_id_out = sqlite3_last_insert_rowid(s_db.db);

   AUTH_DB_UNLOCK();

   OLOG_INFO("Created continuation conversation %lld from parent %lld for user %d",
             (long long)*conv_id_out, (long long)parent_id, user_id);
   conversation_list_changed_notify(user_id, *conv_id_out, CONV_LIST_CHANGE_CREATED);
   return AUTH_DB_SUCCESS;
}

int conv_db_create_continuation(int user_id,
                                int64_t parent_id,
                                const char *compaction_summary,
                                int64_t *conv_id_out) {
   /* Stored as it would be sent (a compaction summary is replayed verbatim,
    * llm_history_summary_text): neutralized here, once. */
   char *safe = compaction_summary ? llm_context_neutralize(compaction_summary) : NULL;
   if (compaction_summary && !safe) {
      return AUTH_DB_FAILURE;
   }
   const int rc = create_continuation(user_id, parent_id, safe, conv_id_out);
   free(safe);
   return rc;
}

/* =============================================================================
 * Conversation Listing Operations
 * ============================================================================= */

int conv_db_list(int user_id,
                 bool include_archived,
                 const conv_pagination_t *pagination,
                 conversation_callback_t callback,
                 void *ctx) {
   if (user_id <= 0 || !callback) {
      return AUTH_DB_INVALID;
   }

   int limit = CONV_LIST_DEFAULT_LIMIT;
   int offset = 0;
   if (pagination) {
      limit = (pagination->limit > 0 && pagination->limit <= CONV_LIST_MAX_LIMIT)
                  ? pagination->limit
                  : CONV_LIST_DEFAULT_LIMIT;
      offset = (pagination->offset >= 0) ? pagination->offset : 0;
   }

   AUTH_DB_LOCK_OR_FAIL();

   sqlite3_reset(s_db.stmt_conv_list);
   sqlite3_bind_int(s_db.stmt_conv_list, 1, user_id);
   sqlite3_bind_int(s_db.stmt_conv_list, 2, include_archived ? 1 : 0);
   sqlite3_bind_int(s_db.stmt_conv_list, 3, limit);
   sqlite3_bind_int(s_db.stmt_conv_list, 4, offset);

   int rc;
   while ((rc = sqlite3_step(s_db.stmt_conv_list)) == SQLITE_ROW) {
      conversation_t conv = { 0 };

      conv.id = sqlite3_column_int64(s_db.stmt_conv_list, 0);
      conv.user_id = sqlite3_column_int(s_db.stmt_conv_list, 1);

      const char *title = (const char *)sqlite3_column_text(s_db.stmt_conv_list, 2);
      if (title) {
         safe_strscpy(conv.title, title);
      }

      conv.created_at = (time_t)sqlite3_column_int64(s_db.stmt_conv_list, 3);
      conv.updated_at = (time_t)sqlite3_column_int64(s_db.stmt_conv_list, 4);
      conv.message_count = sqlite3_column_int(s_db.stmt_conv_list, 5);
      conv.is_archived = sqlite3_column_int(s_db.stmt_conv_list, 6) != 0;
      conv.context_tokens = sqlite3_column_int(s_db.stmt_conv_list, 7);
      conv.context_max = sqlite3_column_int(s_db.stmt_conv_list, 8);

      /* Continuation fields - only load continued_from for list view (chain indicator) */
      conv.continued_from = sqlite3_column_int64(s_db.stmt_conv_list, 9);
      conv.compaction_summary = NULL; /* Load on demand via conv_db_get */

      /* Privacy flag (schema v16+) */
      conv.is_private = sqlite3_column_int(s_db.stmt_conv_list, 11) != 0;

      /* Origin field (schema v17+) */
      const char *origin = (const char *)sqlite3_column_text(s_db.stmt_conv_list, 12);
      if (origin) {
         safe_strscpy(conv.origin, origin);
      } else {
         strcpy(conv.origin, "webui");
      }

      /* Pinned flag (schema v69+) */
      conv.is_pinned = sqlite3_column_int(s_db.stmt_conv_list, 13) != 0;

      if (callback(&conv, ctx) != 0) {
         break; /* Callback requested stop */
      }
   }

   sqlite3_reset(s_db.stmt_conv_list);
   AUTH_DB_UNLOCK();

   return AUTH_DB_SUCCESS;
}

int conv_db_list_all(bool include_archived,
                     const conv_pagination_t *pagination,
                     conversation_all_callback_t callback,
                     void *ctx) {
   if (!callback) {
      return AUTH_DB_INVALID;
   }

   int limit = CONV_LIST_DEFAULT_LIMIT;
   int offset = 0;
   if (pagination) {
      limit = (pagination->limit > 0 && pagination->limit <= CONV_LIST_MAX_LIMIT)
                  ? pagination->limit
                  : CONV_LIST_DEFAULT_LIMIT;
      offset = (pagination->offset >= 0) ? pagination->offset : 0;
   }

   AUTH_DB_LOCK_OR_FAIL();

   sqlite3_reset(s_db.stmt_conv_list_all);
   sqlite3_bind_int(s_db.stmt_conv_list_all, 1, include_archived ? 1 : 0);
   sqlite3_bind_int(s_db.stmt_conv_list_all, 2, limit);
   sqlite3_bind_int(s_db.stmt_conv_list_all, 3, offset);

   int rc;
   while ((rc = sqlite3_step(s_db.stmt_conv_list_all)) == SQLITE_ROW) {
      conversation_t conv = { 0 };
      char username[AUTH_USERNAME_MAX] = { 0 };

      conv.id = sqlite3_column_int64(s_db.stmt_conv_list_all, 0);
      conv.user_id = sqlite3_column_int(s_db.stmt_conv_list_all, 1);

      const char *title = (const char *)sqlite3_column_text(s_db.stmt_conv_list_all, 2);
      if (title) {
         safe_strscpy(conv.title, title);
      }

      conv.created_at = (time_t)sqlite3_column_int64(s_db.stmt_conv_list_all, 3);
      conv.updated_at = (time_t)sqlite3_column_int64(s_db.stmt_conv_list_all, 4);
      conv.message_count = sqlite3_column_int(s_db.stmt_conv_list_all, 5);
      conv.is_archived = sqlite3_column_int(s_db.stmt_conv_list_all, 6) != 0;
      conv.context_tokens = sqlite3_column_int(s_db.stmt_conv_list_all, 7);
      conv.context_max = sqlite3_column_int(s_db.stmt_conv_list_all, 8);
      conv.continued_from = sqlite3_column_int64(s_db.stmt_conv_list_all, 9);
      conv.compaction_summary = NULL;

      /* Privacy flag (schema v16+) */
      conv.is_private = sqlite3_column_int(s_db.stmt_conv_list_all, 11) != 0;

      /* Origin field (schema v17+) */
      const char *origin = (const char *)sqlite3_column_text(s_db.stmt_conv_list_all, 12);
      if (origin) {
         safe_strscpy(conv.origin, origin);
      } else {
         strcpy(conv.origin, "webui");
      }

      const char *uname = (const char *)sqlite3_column_text(s_db.stmt_conv_list_all, 13);
      if (uname) {
         safe_strscpy(username, uname);
      }

      /* Pinned flag (schema v69+) */
      conv.is_pinned = sqlite3_column_int(s_db.stmt_conv_list_all, 14) != 0;

      if (callback(&conv, username, ctx) != 0) {
         break;
      }
   }

   sqlite3_reset(s_db.stmt_conv_list_all);
   AUTH_DB_UNLOCK();

   return AUTH_DB_SUCCESS;
}

int conv_db_rename(int64_t conv_id, int user_id, const char *new_title) {
   if (conv_id <= 0 || !new_title || strlen(new_title) == 0) {
      return AUTH_DB_INVALID;
   }

   AUTH_DB_LOCK_OR_FAIL();

   sqlite3_reset(s_db.stmt_conv_rename);
   sqlite3_bind_text(s_db.stmt_conv_rename, 1, new_title, -1, SQLITE_STATIC);
   sqlite3_bind_int64(s_db.stmt_conv_rename, 2, conv_id);
   sqlite3_bind_int(s_db.stmt_conv_rename, 3, user_id);

   int rc = sqlite3_step(s_db.stmt_conv_rename);
   int changes = sqlite3_changes(s_db.db);
   sqlite3_reset(s_db.stmt_conv_rename);

   AUTH_DB_UNLOCK();

   if (rc != SQLITE_DONE) {
      return AUTH_DB_FAILURE;
   }

   /* No rows updated means either not found or forbidden */
   return (changes > 0) ? AUTH_DB_SUCCESS : AUTH_DB_NOT_FOUND;
}

int conv_db_auto_title(int64_t conv_id, int user_id, const char *title) {
   if (conv_id <= 0 || !title || title[0] == '\0') {
      return AUTH_DB_INVALID;
   }

   AUTH_DB_LOCK_OR_FAIL();

   sqlite3_reset(s_db.stmt_conv_auto_title);
   sqlite3_bind_text(s_db.stmt_conv_auto_title, 1, title, -1, SQLITE_STATIC);
   sqlite3_bind_int64(s_db.stmt_conv_auto_title, 2, (int64_t)time(NULL));
   sqlite3_bind_int64(s_db.stmt_conv_auto_title, 3, conv_id);
   sqlite3_bind_int(s_db.stmt_conv_auto_title, 4, user_id);

   int rc = sqlite3_step(s_db.stmt_conv_auto_title);
   int changes = sqlite3_changes(s_db.db);
   sqlite3_reset(s_db.stmt_conv_auto_title);

   AUTH_DB_UNLOCK();

   if (rc != SQLITE_DONE) {
      return AUTH_DB_FAILURE;
   }

   return (changes > 0) ? AUTH_DB_SUCCESS : AUTH_DB_NOT_FOUND;
}

int conv_db_set_title_locked(int64_t conv_id, int user_id, int locked) {
   if (conv_id <= 0 || user_id <= 0) {
      return AUTH_DB_INVALID;
   }

   AUTH_DB_LOCK_OR_FAIL();

   sqlite3_reset(s_db.stmt_conv_set_title_locked);
   sqlite3_bind_int(s_db.stmt_conv_set_title_locked, 1, locked);
   sqlite3_bind_int64(s_db.stmt_conv_set_title_locked, 2, conv_id);
   sqlite3_bind_int(s_db.stmt_conv_set_title_locked, 3, user_id);

   int rc = sqlite3_step(s_db.stmt_conv_set_title_locked);
   int changes = sqlite3_changes(s_db.db);
   sqlite3_reset(s_db.stmt_conv_set_title_locked);

   AUTH_DB_UNLOCK();

   if (rc != SQLITE_DONE) {
      return AUTH_DB_FAILURE;
   }

   return (changes > 0) ? AUTH_DB_SUCCESS : AUTH_DB_NOT_FOUND;
}

/* Caller holds the auth_db lock.  Detach the per-call usage rows (llm_usage_log)
 * matching @p where from their conversation: the cost is kept, the link to what
 * was talked about isn't.  Returns SQLITE_DONE or an error. */
static int unlink_usage_rows_locked(const char *where, int64_t arg) {
   char sql[192];
   snprintf(sql, sizeof(sql), "UPDATE llm_usage_log SET conversation_id = 0 WHERE %s", where);
   sqlite3_stmt *st = NULL;
   int rc = sqlite3_prepare_v2(s_db.db, sql, -1, &st, NULL);
   if (rc == SQLITE_OK) {
      sqlite3_bind_int64(st, 1, arg);
      rc = sqlite3_step(st);
   }
   sqlite3_finalize(st);
   return rc;
}

/* Lock held, before the rows go: @p user_id's consolidation batches of the
 * conversations @p convs selects (an SQL condition on the conversation id; ?1
 * is the user, ?2 @p conv_id), and the batches with rows quoting one, the
 * newest CONV_DB_BATCHES_MAX into @p out (may be NULL). */
static int batches_going_locked(int user_id,
                                int64_t conv_id,
                                const char *convs,
                                conv_db_batches_t *out) {
   if (!out) {
      return SQLITE_DONE;
   }
   out->user_id = user_id;
   out->n = 0;
   char sql[512];
   snprintf(sql, sizeof(sql),
            "SELECT id FROM memory_consolidation_batches WHERE user_id = ?1 AND conversation_id "
            "%s UNION SELECT batch_id FROM memory_consolidation_ops WHERE user_id = ?1 AND "
            "source_conversation_id %s ORDER BY 1 DESC LIMIT %d",
            convs, convs, CONV_DB_BATCHES_MAX);
   sqlite3_stmt *st = NULL;
   int rc = sqlite3_prepare_v2(s_db.db, sql, -1, &st, NULL);
   if (rc == SQLITE_OK) {
      sqlite3_bind_int(st, 1, user_id);
      if (sqlite3_bind_parameter_count(st) >= 2) {
         sqlite3_bind_int64(st, 2, conv_id);
      }
      while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
         out->ids[out->n++] = sqlite3_column_int64(st, 0);
      }
   }
   sqlite3_finalize(st);
   return rc;
}

int conv_db_set_private(int64_t conv_id,
                        int user_id,
                        bool is_private,
                        conv_db_batches_t *batches_out) {
   if (batches_out) {
      batches_out->n = 0;
   }
   if (conv_id <= 0 || user_id <= 0) {
      return AUTH_DB_INVALID;
   }

   AUTH_DB_LOCK_OR_FAIL();

   /* Going private updates the conversation and its continuations together. */
   const bool txn = is_private &&
                    auth_db_txn_begin_locked("conv_db_set_private") == AUTH_DB_SUCCESS;
   if (is_private && !txn) {
      AUTH_DB_UNLOCK();
      return AUTH_DB_FAILURE;
   }

   sqlite3_reset(s_db.stmt_conv_set_private);
   sqlite3_bind_int(s_db.stmt_conv_set_private, 1, is_private ? 1 : 0);
   sqlite3_bind_int64(s_db.stmt_conv_set_private, 2, conv_id);
   sqlite3_bind_int(s_db.stmt_conv_set_private, 3, user_id);

   int rc = sqlite3_step(s_db.stmt_conv_set_private);
   int changes = sqlite3_changes(s_db.db);
   sqlite3_reset(s_db.stmt_conv_set_private);

   int cascaded = 0;
   if (rc == SQLITE_DONE && changes > 0 && is_private) {
      /* Continuations open with a summary of this conversation, and its jobs and
       * research runs carry its work (and their results feed memory): all go
       * private with it, and what they continued into or spawned in turn. */
      sqlite3_stmt *st = NULL;
      if (sqlite3_prepare_v2(s_db.db,
                             "WITH RECURSIVE chain(id) AS ("
                             "  SELECT id FROM conversations WHERE (continued_from = ?1 OR "
                             "  parent_id = ?1) AND user_id = ?2 "
                             "  UNION SELECT c.id FROM conversations c JOIN chain ON "
                             "  (c.continued_from = chain.id OR c.parent_id = chain.id) "
                             "  WHERE c.user_id = ?2) "
                             "UPDATE conversations SET is_private = 1 WHERE user_id = ?2 AND "
                             "is_private = 0 AND id IN (SELECT id FROM chain)",
                             -1, &st, NULL) == SQLITE_OK) {
         sqlite3_bind_int64(st, 1, conv_id);
         sqlite3_bind_int(st, 2, user_id);
         rc = sqlite3_step(st);
         cascaded = sqlite3_changes(s_db.db);
         sqlite3_finalize(st);
      } else {
         rc = SQLITE_ERROR;
      }
   }
   if (rc == SQLITE_DONE && changes > 0 && is_private) {
      /* The per-call usage rows of the user's private conversations (this one and
       * the continuations just made private) lose their conversation link. */
      rc = unlink_usage_rows_locked("conversation_id IN (SELECT id FROM conversations WHERE "
                                    "user_id = ?1 AND is_private = 1)",
                                    (int64_t)user_id);
   }
   if (rc == SQLITE_DONE && changes > 0 && is_private) {
      rc = batches_going_locked(user_id, 0,
                                "IN (SELECT id FROM conversations WHERE user_id = ?1 AND "
                                "is_private = 1)",
                                batches_out);
   }
   if (rc == SQLITE_DONE && changes > 0 && is_private) {
      /* What memory recorded of them goes too (it quotes what was learned):
       * their batches, and the rows other batches made quoting a candidate
       * they set aside. */
      static const char *const k_sql[] = {
         "DELETE FROM memory_consolidation_batches WHERE user_id = ?1 AND conversation_id IN "
         "(SELECT id FROM conversations WHERE user_id = ?1 AND is_private = 1)",
         "DELETE FROM memory_consolidation_ops WHERE user_id = ?1 AND source_conversation_id IN "
         "(SELECT id FROM conversations WHERE user_id = ?1 AND is_private = 1)",
      };
      for (size_t i = 0; i < sizeof(k_sql) / sizeof(k_sql[0]) && rc == SQLITE_DONE; i++) {
         sqlite3_stmt *st = NULL;
         rc = sqlite3_prepare_v2(s_db.db, k_sql[i], -1, &st, NULL);
         if (rc == SQLITE_OK) {
            sqlite3_bind_int(st, 1, user_id);
            rc = sqlite3_step(st);
         }
         sqlite3_finalize(st);
      }
   }
   if (rc != SQLITE_DONE) {
      OLOG_ERROR("conv_db_set_private: update failed: %s", sqlite3_errmsg(s_db.db));
   }
   if (txn && auth_db_txn_end_locked(rc == SQLITE_DONE ? AUTH_DB_SUCCESS : AUTH_DB_FAILURE,
                                     "conv_db_set_private") != AUTH_DB_SUCCESS) {
      rc = SQLITE_ERROR;
   }

   AUTH_DB_UNLOCK();

   if (rc != SQLITE_DONE) {
      if (batches_out) {
         batches_out->n = 0;
      }
      return AUTH_DB_FAILURE;
   }

   if (changes > 0) {
      OLOG_INFO("Conversation %lld privacy set to %s%s", (long long)conv_id,
                is_private ? "private" : "public",
                cascaded > 0 ? " (with its continuations and jobs)" : "");
   }

   /* No rows updated means either not found or forbidden */
   return (changes > 0) ? AUTH_DB_SUCCESS : AUTH_DB_NOT_FOUND;
}

int conv_db_continuation_chain(int64_t conv_id,
                               int user_id,
                               int64_t *ids_out,
                               int max,
                               int *count_out) {
   if (count_out) {
      *count_out = 0;
   }
   if (conv_id <= 0 || user_id <= 0 || !ids_out || max <= 0 || !count_out) {
      return AUTH_DB_INVALID;
   }
   AUTH_DB_LOCK_OR_FAIL();
   sqlite3_stmt *st = NULL;
   if (sqlite3_prepare_v2(s_db.db,
                          "WITH RECURSIVE chain(id, depth) AS ("
                          "  SELECT id, 0 FROM conversations WHERE id = ?1 AND user_id = ?2 "
                          "  UNION SELECT c.id, chain.depth + 1 FROM conversations c JOIN chain "
                          "  ON c.continued_from = chain.id WHERE c.user_id = ?2) "
                          "SELECT id FROM chain ORDER BY depth, id LIMIT ?3",
                          -1, &st, NULL) != SQLITE_OK) {
      OLOG_ERROR("conv_db_continuation_chain: prepare failed: %s", sqlite3_errmsg(s_db.db));
      AUTH_DB_UNLOCK();
      return AUTH_DB_FAILURE;
   }
   sqlite3_bind_int64(st, 1, conv_id);
   sqlite3_bind_int(st, 2, user_id);
   sqlite3_bind_int(st, 3, max + 1); /* one more, to tell "exactly max" from "more" */
   int n = 0;
   int rc;
   bool too_long = false;
   while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
      if (n == max) {
         too_long = true;
         break;
      }
      ids_out[n++] = sqlite3_column_int64(st, 0);
   }
   sqlite3_finalize(st);
   AUTH_DB_UNLOCK();
   if (too_long) {
      return AUTH_DB_LIMIT_EXCEEDED;
   }
   if (rc != SQLITE_DONE) {
      return AUTH_DB_FAILURE;
   }
   *count_out = n;
   return AUTH_DB_SUCCESS;
}

int conv_db_set_pinned(int64_t conv_id, int user_id, bool is_pinned) {
   if (conv_id <= 0 || user_id <= 0) {
      return AUTH_DB_INVALID;
   }

   AUTH_DB_LOCK_OR_FAIL();

   sqlite3_reset(s_db.stmt_conv_set_pinned);
   sqlite3_bind_int(s_db.stmt_conv_set_pinned, 1, is_pinned ? 1 : 0);
   sqlite3_bind_int64(s_db.stmt_conv_set_pinned, 2, conv_id);
   sqlite3_bind_int(s_db.stmt_conv_set_pinned, 3, user_id);

   int rc = sqlite3_step(s_db.stmt_conv_set_pinned);
   int changes = sqlite3_changes(s_db.db);
   sqlite3_reset(s_db.stmt_conv_set_pinned);

   AUTH_DB_UNLOCK();

   if (rc != SQLITE_DONE) {
      OLOG_ERROR("conv_db_set_pinned: update failed: %s", sqlite3_errmsg(s_db.db));
      return AUTH_DB_FAILURE;
   }

   if (changes > 0) {
      OLOG_INFO("Conversation %lld %s", (long long)conv_id, is_pinned ? "pinned" : "unpinned");
   }

   /* No rows updated means either not found or forbidden */
   return (changes > 0) ? AUTH_DB_SUCCESS : AUTH_DB_NOT_FOUND;
}

int conv_db_is_private(int64_t conv_id, int user_id, bool *is_private_out) {
   if (conv_id <= 0 || !is_private_out) {
      return AUTH_DB_FAILURE;
   }

   AUTH_DB_LOCK_OR_FAIL();

   /* Use a direct query for efficiency (no prepared statement needed for rare calls) */
   const char *sql = "SELECT is_private FROM conversations WHERE id = ? AND user_id = ?";
   sqlite3_stmt *stmt = NULL;
   int rc = sqlite3_prepare_v2(s_db.db, sql, -1, &stmt, NULL);
   if (rc != SQLITE_OK) {
      AUTH_DB_UNLOCK();
      return AUTH_DB_FAILURE;
   }

   sqlite3_bind_int64(stmt, 1, conv_id);
   sqlite3_bind_int(stmt, 2, user_id);

   rc = sqlite3_step(stmt);
   if (rc == SQLITE_ROW) {
      *is_private_out = (sqlite3_column_int(stmt, 0) != 0);
      sqlite3_finalize(stmt);
      AUTH_DB_UNLOCK();
      return AUTH_DB_SUCCESS;
   }

   sqlite3_finalize(stmt);
   AUTH_DB_UNLOCK();

   return AUTH_DB_NOT_FOUND;
}

int conv_db_get_outside(int64_t conv_id, int user_id, int *outside_out) {
   if (conv_id <= 0 || !outside_out) {
      return AUTH_DB_FAILURE;
   }
   AUTH_DB_LOCK_OR_FAIL();
   /* The conversation and those it continues, closest first: what a parent
    * read shaped the continuation. */
   sqlite3_stmt *stmt = NULL;
   if (sqlite3_prepare_v2(s_db.db,
                          "WITH RECURSIVE chain(id, d) AS (SELECT ?1, 0 UNION ALL SELECT "
                          "c.continued_from, chain.d + 1 FROM chain JOIN conversations c ON "
                          "c.id = chain.id WHERE c.continued_from IS NOT NULL AND chain.d "
                          "< " CONV_CONTINUATION_DEPTH_MAX_SQL
                          ") SELECT c.outside, c.user_id, chain.d "
                          "FROM chain JOIN conversations c ON c.id = chain.id ORDER BY chain.d",
                          -1, &stmt, NULL) != SQLITE_OK) {
      AUTH_DB_UNLOCK();
      return AUTH_DB_FAILURE;
   }
   sqlite3_bind_int64(stmt, 1, conv_id);
   int rc, outside = OUTSIDE_NONE;
   bool found = false;
   while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
      if (sqlite3_column_int(stmt, 2) == 0) {
         if (sqlite3_column_int(stmt, 1) != user_id) {
            break; /* not this user's */
         }
         found = true;
      }
      outside = outside_combine(outside, sqlite3_column_int(stmt, 0));
   }
   sqlite3_finalize(stmt);
   AUTH_DB_UNLOCK();
   if (rc != SQLITE_DONE && rc != SQLITE_ROW) {
      return AUTH_DB_FAILURE;
   }
   if (!found) {
      return AUTH_DB_NOT_FOUND;
   }
   *outside_out = outside;
   return AUTH_DB_SUCCESS;
}

int conv_db_raise_outside(int64_t conv_id, int user_id, int outside) {
   if (conv_id <= 0 || !outside_is_tainted(outside)) {
      return AUTH_DB_SUCCESS;
   }
   AUTH_DB_LOCK_OR_FAIL();
   sqlite3_stmt *stmt = NULL;
   if (sqlite3_prepare_v2(s_db.db,
                          "UPDATE conversations SET outside = ?1 WHERE id = ?2 AND user_id = ?3 "
                          "AND outside IN (" OUTSIDE_UNTAINTED_SQL ")",
                          -1, &stmt, NULL) != SQLITE_OK) {
      AUTH_DB_UNLOCK();
      return AUTH_DB_FAILURE;
   }
   sqlite3_bind_int(stmt, 1, outside);
   sqlite3_bind_int64(stmt, 2, conv_id);
   sqlite3_bind_int(stmt, 3, user_id);
   const int rc = sqlite3_step(stmt);
   sqlite3_finalize(stmt);
   AUTH_DB_UNLOCK();
   return rc == SQLITE_DONE ? AUTH_DB_SUCCESS : AUTH_DB_FAILURE;
}

int conv_db_messages_ownership(int user_id, const char *ids_json, conv_msg_ownership_t *out) {
   if (!ids_json || !out) {
      return AUTH_DB_FAILURE;
   }
   memset(out, 0, sizeof(*out));

   AUTH_DB_LOCK_OR_FAIL();

   /* Extraction-time only (not per turn), so an ad-hoc prepare is fine.
    * kind-rows: rows named by id; any row names its own conversation. */
   const char *sql = "SELECT m.conversation_id, c.is_private, c.job_status IS NOT NULL, COUNT(*) "
                     "FROM messages m JOIN conversations c ON c.id = m.conversation_id "
                     "WHERE c.user_id = ?1 AND m.id IN (SELECT value FROM json_each(?2)) "
                     "GROUP BY m.conversation_id";
   sqlite3_stmt *stmt = NULL;
   if (sqlite3_prepare_v2(s_db.db, sql, -1, &stmt, NULL) != SQLITE_OK) {
      OLOG_WARNING("conv_db: prepare messages_ownership failed: %s", sqlite3_errmsg(s_db.db));
      AUTH_DB_UNLOCK();
      return AUTH_DB_FAILURE;
   }
   sqlite3_bind_int(stmt, 1, user_id);
   sqlite3_bind_text(stmt, 2, ids_json, -1, SQLITE_TRANSIENT);

   int rc;
   while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
      out->distinct_convs++;
      out->conv_id = sqlite3_column_int64(stmt, 0);
      out->any_private = out->any_private || sqlite3_column_int(stmt, 1) != 0;
      out->any_job = out->any_job || sqlite3_column_int(stmt, 2) != 0;
      out->matched += sqlite3_column_int(stmt, 3);
   }
   sqlite3_finalize(stmt);
   AUTH_DB_UNLOCK();
   if (rc != SQLITE_DONE) {
      return AUTH_DB_FAILURE;
   }
   if (out->distinct_convs != 1) {
      out->conv_id = 0;
   }
   return AUTH_DB_SUCCESS;
}

int conv_db_messages_unprompted(int user_id,
                                const char *ids_json,
                                int64_t *ids_out,
                                int max,
                                int *count_out) {
   if (!ids_json || !ids_out || max < 0 || !count_out) {
      return AUTH_DB_FAILURE;
   }
   *count_out = 0;

   AUTH_DB_LOCK_OR_FAIL();
   /* Extraction-time only, like conv_db_messages_ownership. */
   const char *sql = "SELECT p.message_id FROM message_unprompted p "
                     "JOIN messages m ON m.id = p.message_id "
                     "JOIN conversations c ON c.id = m.conversation_id "
                     "WHERE c.user_id = ?1 AND m.kind IS NULL "
                     "AND p.message_id IN (SELECT value FROM json_each(?2))";
   sqlite3_stmt *stmt = NULL;
   if (sqlite3_prepare_v2(s_db.db, sql, -1, &stmt, NULL) != SQLITE_OK) {
      OLOG_WARNING("conv_db: prepare messages_unprompted failed: %s", sqlite3_errmsg(s_db.db));
      AUTH_DB_UNLOCK();
      return AUTH_DB_FAILURE;
   }
   sqlite3_bind_int(stmt, 1, user_id);
   sqlite3_bind_text(stmt, 2, ids_json, -1, SQLITE_TRANSIENT);
   int rc;
   while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
      if (*count_out < max) {
         ids_out[(*count_out)++] = sqlite3_column_int64(stmt, 0);
      }
   }
   sqlite3_finalize(stmt);
   AUTH_DB_UNLOCK();
   return rc == SQLITE_DONE ? AUTH_DB_SUCCESS : AUTH_DB_FAILURE;
}

int conv_db_rows_outside(int64_t conv_id,
                         int user_id,
                         int64_t after_id,
                         int64_t upto_id,
                         int *kind_out) {
   if (!kind_out) {
      return AUTH_DB_FAILURE;
   }
   *kind_out = OUTSIDE_NONE;
   AUTH_DB_LOCK_OR_FAIL();
   /* A framed tool result counts too: another session's isn't in the history
    * the live scan reads. */
   /* clang-format off */
   static const char sql[] =
       "SELECT k FROM (SELECT m.id, COALESCE(" CONV_TOOL_FRAME_KIND_SQL("m") ", "
       /* kind-rows: request context is read for the outside text it put in
        * front of the model; only its kind is returned (extraction-time only).
        * Keep within 4 lines above FROM messages: check_message_kind_confined.sh. */
       CONV_ROW_OUTSIDE_KIND_SQL("m") ") AS k FROM messages m "
       "JOIN conversations c ON c.id = m.conversation_id WHERE m.conversation_id = ?1 AND "
       "c.user_id = ?2 AND m.id > ?3 AND (?4 <= 0 OR m.id <= ?4)) WHERE k IS NOT NULL "
       "ORDER BY id LIMIT 1";
   /* clang-format on */
   sqlite3_stmt *stmt = NULL;
   if (sqlite3_prepare_v2(s_db.db, sql, -1, &stmt, NULL) != SQLITE_OK) {
      OLOG_WARNING("conv_db: prepare rows_outside failed: %s", sqlite3_errmsg(s_db.db));
      AUTH_DB_UNLOCK();
      return AUTH_DB_FAILURE;
   }
   sqlite3_bind_int64(stmt, 1, conv_id);
   sqlite3_bind_int(stmt, 2, user_id);
   sqlite3_bind_int64(stmt, 3, after_id);
   sqlite3_bind_int64(stmt, 4, upto_id);
   int rc = sqlite3_step(stmt);
   if (rc == SQLITE_ROW) {
      *kind_out = sqlite3_column_int(stmt, 0);
      rc = SQLITE_DONE;
   }
   sqlite3_finalize(stmt);
   AUTH_DB_UNLOCK();
   return rc == SQLITE_DONE ? AUTH_DB_SUCCESS : AUTH_DB_FAILURE;
}

int conv_db_exchange_rows_missing(int64_t conv_id,
                                  int user_id,
                                  int64_t after_id,
                                  int64_t upto_id,
                                  const char *ids_json,
                                  int *missing_out,
                                  int64_t *first_out) {
   if (!ids_json || !missing_out || !first_out) {
      return AUTH_DB_FAILURE;
   }
   *missing_out = 0;
   *first_out = 0;
   AUTH_DB_LOCK_OR_FAIL();
   /* Extraction-time only, like conv_db_rows_outside. */
   static const char sql[] =
       "SELECT COUNT(*), COALESCE(MIN(m.id), 0) FROM messages m "
       "JOIN conversations c ON c.id = m.conversation_id WHERE m.conversation_id = ?1 AND "
       "c.user_id = ?2 AND m.id > ?3 AND m.id <= ?4 AND m.kind IS NULL AND "
       "m.role IN ('user', 'assistant') AND COALESCE(m.tool_calls, '') IN ('', '[]') AND "
       "m.id NOT IN (SELECT message_id FROM message_unprompted) AND "
       "m.id NOT IN (SELECT value FROM json_each(?5) WHERE value IS NOT NULL)";
   sqlite3_stmt *stmt = NULL;
   if (sqlite3_prepare_v2(s_db.db, sql, -1, &stmt, NULL) != SQLITE_OK) {
      OLOG_WARNING("conv_db: prepare exchange_rows_missing failed: %s", sqlite3_errmsg(s_db.db));
      AUTH_DB_UNLOCK();
      return AUTH_DB_FAILURE;
   }
   sqlite3_bind_int64(stmt, 1, conv_id);
   sqlite3_bind_int(stmt, 2, user_id);
   sqlite3_bind_int64(stmt, 3, after_id);
   sqlite3_bind_int64(stmt, 4, upto_id);
   sqlite3_bind_text(stmt, 5, ids_json, -1, SQLITE_TRANSIENT);
   int rc = sqlite3_step(stmt);
   if (rc == SQLITE_ROW) {
      *missing_out = sqlite3_column_int(stmt, 0);
      *first_out = sqlite3_column_int64(stmt, 1);
      rc = SQLITE_DONE;
   }
   sqlite3_finalize(stmt);
   AUTH_DB_UNLOCK();
   return rc == SQLITE_DONE ? AUTH_DB_SUCCESS : AUTH_DB_FAILURE;
}

int conv_db_get_anchor_date(int64_t conv_id, int64_t *anchor_out) {
   if (conv_id <= 0 || !anchor_out) {
      return AUTH_DB_FAILURE;
   }

   *anchor_out = 0;

   AUTH_DB_LOCK_OR_FAIL();

   const char *sql = "SELECT anchor_date FROM conversations WHERE id = ?";
   sqlite3_stmt *stmt = NULL;
   int rc = sqlite3_prepare_v2(s_db.db, sql, -1, &stmt, NULL);
   if (rc != SQLITE_OK) {
      AUTH_DB_UNLOCK();
      return AUTH_DB_FAILURE;
   }

   sqlite3_bind_int64(stmt, 1, conv_id);

   rc = sqlite3_step(stmt);
   if (rc == SQLITE_ROW) {
      *anchor_out = sqlite3_column_int64(stmt, 0);
      sqlite3_finalize(stmt);
      AUTH_DB_UNLOCK();
      return AUTH_DB_SUCCESS;
   }

   sqlite3_finalize(stmt);
   AUTH_DB_UNLOCK();
   return AUTH_DB_NOT_FOUND;
}

int conv_db_get_created_at(int64_t conv_id, int64_t *created_at_out) {
   if (conv_id <= 0 || !created_at_out) {
      return AUTH_DB_FAILURE;
   }

   *created_at_out = 0;

   AUTH_DB_LOCK_OR_FAIL();

   const char *sql = "SELECT created_at FROM conversations WHERE id = ?";
   sqlite3_stmt *stmt = NULL;
   int rc = sqlite3_prepare_v2(s_db.db, sql, -1, &stmt, NULL);
   if (rc != SQLITE_OK) {
      AUTH_DB_UNLOCK();
      return AUTH_DB_FAILURE;
   }

   sqlite3_bind_int64(stmt, 1, conv_id);

   rc = sqlite3_step(stmt);
   if (rc == SQLITE_ROW) {
      *created_at_out = sqlite3_column_int64(stmt, 0);
      sqlite3_finalize(stmt);
      AUTH_DB_UNLOCK();
      return AUTH_DB_SUCCESS;
   }

   sqlite3_finalize(stmt);
   AUTH_DB_UNLOCK();
   return AUTH_DB_NOT_FOUND;
}

int conv_db_force_anchor_date_unsafe(int64_t conv_id, int user_id, int64_t anchor) {
   if (conv_id <= 0 || user_id <= 0 || anchor < 0) {
      return AUTH_DB_FAILURE;
   }

   /* Surface accidental production calls in the log.  Bench is the only
    * legitimate caller; if this fires from anywhere else, the convention has
    * been violated and extracted facts may desync from the new anchor. */
   OLOG_WARNING("conv_db_force_anchor_date_unsafe: bench-only API invoked for conv %lld user %d",
                (long long)conv_id, user_id);

   AUTH_DB_LOCK_OR_FAIL();

   const char *sql = "UPDATE conversations SET anchor_date = ? WHERE id = ? AND user_id = ?";
   sqlite3_stmt *stmt = NULL;
   int rc = sqlite3_prepare_v2(s_db.db, sql, -1, &stmt, NULL);
   if (rc != SQLITE_OK) {
      AUTH_DB_UNLOCK();
      return AUTH_DB_FAILURE;
   }

   sqlite3_bind_int64(stmt, 1, anchor);
   sqlite3_bind_int64(stmt, 2, conv_id);
   sqlite3_bind_int(stmt, 3, user_id);

   rc = sqlite3_step(stmt);
   int changes = sqlite3_changes(s_db.db);
   sqlite3_finalize(stmt);
   AUTH_DB_UNLOCK();

   if (rc != SQLITE_DONE) {
      return AUTH_DB_FAILURE;
   }
   if (changes == 0) {
      /* Either conv doesn't exist or user doesn't own it. */
      return AUTH_DB_NOT_FOUND;
   }
   return AUTH_DB_SUCCESS;
}

/* Move the provenance back-pointers off a conversation just deleted: onto
 * another conversation that also taught the row (its *_sources rows, whose own
 * entry for this conversation the FK cascade removes), or NULL.  The memory
 * tables intentionally have NO foreign key to conversations — a fact outlives
 * the chat it was learned from — so nothing updates source_conversation_id
 * automatically; without this, every conversation delete leaves a dangling link
 * behind.  The rows (the knowledge) are kept; the now-meaningless message range
 * is cleared.  Caller holds the auth_db lock. */
static int clear_memory_provenance(int64_t conv_id, int user_id) {
   /* Rows with a sources table point at another conversation that taught them
    * when there is one (as a forget does); summaries have only this one. */
   static const struct {
      const char *table;
      const char *sources; /* NULL = none */
      const char *key;
   } TABLES[] = {
      { "memory_facts", "memory_fact_sources", "fact_id" },
      { "memory_preferences", "memory_preference_sources", "preference_id" },
      { "memory_relations", "memory_relation_sources", "relation_id" },
      { "memory_summaries", NULL, NULL },
   };
   for (size_t i = 0; i < sizeof(TABLES) / sizeof(TABLES[0]); i++) {
      char sql[768];
      /* Scoped to the owner, so the (user_id, source_conversation_id) indexes
       * apply rather than a scan of every user's memory. */
      if (TABLES[i].sources) {
         /* No other source left: the row stays (a delete keeps the knowledge)
          * and counts as learned outside any conversation, so a later forget of
          * a conversation that merely repeats it doesn't take it. */
         snprintf(sql, sizeof(sql),
                  "UPDATE %s SET source_conversation_id = (SELECT MAX(x.conversation_id) FROM %s "
                  "x WHERE x.%s = %s.id AND x.conversation_id != ?1), origin_unsourced = CASE "
                  "WHEN EXISTS (SELECT 1 FROM %s x WHERE x.%s = %s.id AND x.conversation_id != "
                  "?1) THEN origin_unsourced ELSE 1 END, source_msg_id_start=NULL, "
                  "source_msg_id_end=NULL WHERE user_id = ?2 AND source_conversation_id = ?1",
                  TABLES[i].table, TABLES[i].sources, TABLES[i].key, TABLES[i].table,
                  TABLES[i].sources, TABLES[i].key, TABLES[i].table);
      } else {
         snprintf(sql, sizeof(sql),
                  "UPDATE %s SET source_conversation_id=NULL, source_msg_id_start=NULL, "
                  "source_msg_id_end=NULL WHERE user_id = ?2 AND source_conversation_id = ?1",
                  TABLES[i].table);
      } /* table names are a fixed allowlist, never input */
      sqlite3_stmt *st = NULL;
      if (sqlite3_prepare_v2(s_db.db, sql, -1, &st, NULL) != SQLITE_OK) {
         OLOG_WARNING("conv_db_delete: provenance-clear prepare for %s failed: %s", TABLES[i].table,
                      sqlite3_errmsg(s_db.db));
         return AUTH_DB_FAILURE;
      }
      sqlite3_bind_int64(st, 1, conv_id);
      sqlite3_bind_int(st, 2, user_id);
      const int rc = sqlite3_step(st);
      sqlite3_finalize(st);
      if (rc != SQLITE_DONE) {
         OLOG_WARNING("conv_db_delete: provenance-clear on %s failed: %s", TABLES[i].table,
                      sqlite3_errmsg(s_db.db));
         return AUTH_DB_FAILURE;
      }
   }
   return AUTH_DB_SUCCESS;
}

/* Before @p conv_id goes: each conversation continuing it takes what it and
 * the conversations it continues read (as conv_db_get_outside combines them),
 * which its walk up continued_from no longer reaches once the delete sets
 * that NULL; a continuation's own taint stays.  Caller holds the lock. */
static int continuations_take_floor_locked(int64_t conv_id) {
   static const char sql[] =
       "WITH RECURSIVE chain(id, d) AS (SELECT ?1, 0 UNION ALL SELECT c.continued_from, "
       "chain.d + 1 FROM chain JOIN conversations c ON c.id = chain.id WHERE c.continued_from "
       "IS NOT NULL AND chain.d < " CONV_CONTINUATION_DEPTH_MAX_SQL "), "
       "eff(k) AS (SELECT COALESCE((SELECT c.outside FROM chain JOIN conversations c ON c.id = "
       "chain.id WHERE c.outside NOT IN (" OUTSIDE_UNTAINTED_SQL ") ORDER BY chain.d LIMIT 1), "
       "(SELECT c.outside FROM chain JOIN conversations c ON c.id = chain.id WHERE c.outside != 0 "
       "LIMIT 1), 0)) "
       "UPDATE conversations SET outside = (SELECT k FROM eff) WHERE continued_from = ?1 AND "
       "outside IN (" OUTSIDE_UNTAINTED_SQL ") AND (SELECT k FROM eff) != 0";
   sqlite3_stmt *st = NULL;
   if (sqlite3_prepare_v2(s_db.db, sql, -1, &st, NULL) != SQLITE_OK) {
      return SQLITE_ERROR;
   }
   sqlite3_bind_int64(st, 1, conv_id);
   const int rc = sqlite3_step(st);
   sqlite3_finalize(st);
   return rc;
}

/* Caller holds the auth_db lock and has bound @p del.  Clears the owner's
 * (@p owner, 0 = not found or not theirs) memory provenance for the
 * conversation, then deletes it, in one transaction: a memory is never left
 * pointing at a conversation that is gone, nor a conversation deleted with its
 * memories still attributed to it.  The clear runs first: a fresh install's
 * schema has the memory tables' source_conversation_id reference
 * conversations(id) ON DELETE SET NULL, which would otherwise erase the column
 * the clear keys on.  Returns the sqlite step result; @p changes_out the rows
 * deleted. */
static int delete_conversation_locked(sqlite3_stmt *del,
                                      int64_t conv_id,
                                      int owner,
                                      conv_images_mode_t mode,
                                      conv_image_files_t *files,
                                      conv_db_batches_t *batches,
                                      int *changes_out) {
   *changes_out = 0;
   if (sqlite3_exec(s_db.db, "SAVEPOINT conv_delete", NULL, NULL, NULL) != SQLITE_OK) {
      sqlite3_reset(del);
      return SQLITE_ERROR;
   }
   int rc = SQLITE_DONE;
   if (owner > 0 && clear_memory_provenance(conv_id, owner) != AUTH_DB_SUCCESS) {
      rc = SQLITE_ERROR;
   }
   /* The batches the cascade takes (its own, and rows quoting it). */
   if (rc == SQLITE_DONE && owner > 0) {
      rc = batches_going_locked(owner, conv_id, "= ?2", batches);
   }
   if (rc == SQLITE_DONE && owner > 0) {
      rc = continuations_take_floor_locked(conv_id);
   }
   /* The images it owns, before the cascade removes what names them. */
   if (rc == SQLITE_DONE &&
       conv_images_take_locked(conv_id, owner, mode, files) != AUTH_DB_SUCCESS) {
      rc = SQLITE_ERROR;
   }
   int changes = 0;
   if (rc == SQLITE_DONE) {
      rc = sqlite3_step(del);
      changes = sqlite3_changes(s_db.db);
   }
   sqlite3_reset(del);
   if (rc == SQLITE_DONE && changes > 0) {
      rc = unlink_usage_rows_locked("conversation_id = ?1", conv_id);
   }
   if (rc == SQLITE_DONE &&
       sqlite3_exec(s_db.db, "RELEASE conv_delete", NULL, NULL, NULL) == SQLITE_OK) {
      *changes_out = changes;
      return SQLITE_DONE;
   }
   /* Undo all of it (a failed RELEASE, when outermost, is a failed commit). */
   OLOG_WARNING("conv_db_delete: conversation %lld not deleted: %s", (long long)conv_id,
                sqlite3_errmsg(s_db.db));
   sqlite3_exec(s_db.db, "ROLLBACK TO conv_delete", NULL, NULL, NULL);
   sqlite3_exec(s_db.db, "RELEASE conv_delete", NULL, NULL, NULL);
   conv_image_files_free(files);
   if (batches) {
      batches->n = 0;
   }
   return rc == SQLITE_DONE ? SQLITE_ERROR : rc;
}

/* Caller holds the auth_db lock.  The conversation's owner, or 0 when it
 * doesn't exist (or, with @p user_id > 0, isn't @p user_id's). */
static int conversation_owner_locked(int64_t conv_id, int user_id) {
   int owner = 0;
   sqlite3_stmt *st = NULL;
   if (sqlite3_prepare_v2(s_db.db, "SELECT user_id FROM conversations WHERE id = ?", -1, &st,
                          NULL) == SQLITE_OK) {
      sqlite3_bind_int64(st, 1, conv_id);
      if (sqlite3_step(st) == SQLITE_ROW) {
         owner = sqlite3_column_int(st, 0);
      }
   }
   sqlite3_finalize(st);
   return (user_id > 0 && owner != user_id) ? 0 : owner;
}

int conv_db_owner(int64_t conv_id, int *user_id_out) {
   if (conv_id <= 0 || !user_id_out) {
      return AUTH_DB_INVALID;
   }
   AUTH_DB_LOCK_OR_FAIL();
   *user_id_out = conversation_owner_locked(conv_id, 0);
   AUTH_DB_UNLOCK();
   return *user_id_out > 0 ? AUTH_DB_SUCCESS : AUTH_DB_NOT_FOUND;
}

int conv_db_delete_ex(int64_t conv_id,
                      int user_id,
                      bool admin,
                      conv_images_mode_t mode,
                      conv_image_files_t *files_out,
                      conv_db_batches_t *batches_out) {
   if (files_out) {
      memset(files_out, 0, sizeof(*files_out));
   }
   if (batches_out) {
      batches_out->n = 0;
   }
   if (conv_id <= 0 || (mode == CONV_IMAGES_DELETE && !files_out)) {
      return AUTH_DB_INVALID;
   }

   AUTH_DB_LOCK_OR_FAIL();

   /* Messages are deleted automatically via CASCADE */
   sqlite3_stmt *del = admin ? s_db.stmt_conv_delete_admin : s_db.stmt_conv_delete;
   sqlite3_reset(del);
   sqlite3_bind_int64(del, 1, conv_id);
   if (!admin) {
      sqlite3_bind_int(del, 2, user_id);
   }

   int changes = 0;
   const int owner = conversation_owner_locked(conv_id, admin ? 0 : user_id);
   const int rc = delete_conversation_locked(del, conv_id, owner, mode, files_out, batches_out,
                                             &changes);

   AUTH_DB_UNLOCK();

   if (rc != SQLITE_DONE) {
      return AUTH_DB_FAILURE;
   }

   if (changes > 0) {
      if (admin) {
         OLOG_INFO("Admin deleted conversation %lld", (long long)conv_id);
      } else {
         OLOG_INFO("Deleted conversation %lld for user %d", (long long)conv_id, user_id);
      }
      /* Its frozen prompt holds the user's identity and settings. */
      (void)conv_db_prompt_blobs_gc(NULL);
      return AUTH_DB_SUCCESS;
   }

   if (batches_out) {
      batches_out->n = 0;
   }
   return AUTH_DB_NOT_FOUND;
}

int conv_db_delete(int64_t conv_id, int user_id) {
   return conv_db_delete_ex(conv_id, user_id, false, CONV_IMAGES_KEEP, NULL, NULL);
}

/* =============================================================================
 * Search Operations
 * ============================================================================= */

int conv_db_search(int user_id,
                   const char *query,
                   const conv_pagination_t *pagination,
                   conversation_callback_t callback,
                   void *ctx) {
   if (user_id <= 0 || !query || !callback) {
      return AUTH_DB_INVALID;
   }

   int limit = CONV_LIST_DEFAULT_LIMIT;
   int offset = 0;
   if (pagination) {
      limit = (pagination->limit > 0 && pagination->limit <= CONV_LIST_MAX_LIMIT)
                  ? pagination->limit
                  : CONV_LIST_DEFAULT_LIMIT;
      offset = (pagination->offset >= 0) ? pagination->offset : 0;
   }

   /* Build escaped LIKE pattern: %query% with wildcards escaped */
   char pattern[CONV_TITLE_MAX * 2 + 3]; /* Worst case: every char escaped + %...% */
   build_like_pattern(query, pattern, sizeof(pattern));

   AUTH_DB_LOCK_OR_FAIL();

   sqlite3_reset(s_db.stmt_conv_search);
   sqlite3_bind_int(s_db.stmt_conv_search, 1, user_id);
   sqlite3_bind_text(s_db.stmt_conv_search, 2, pattern, -1, SQLITE_TRANSIENT);
   sqlite3_bind_int(s_db.stmt_conv_search, 3, limit);
   sqlite3_bind_int(s_db.stmt_conv_search, 4, offset);

   int rc;
   while ((rc = sqlite3_step(s_db.stmt_conv_search)) == SQLITE_ROW) {
      conversation_t conv = { 0 };

      conv.id = sqlite3_column_int64(s_db.stmt_conv_search, 0);
      conv.user_id = sqlite3_column_int(s_db.stmt_conv_search, 1);

      const char *title = (const char *)sqlite3_column_text(s_db.stmt_conv_search, 2);
      if (title) {
         safe_strscpy(conv.title, title);
      }

      conv.created_at = (time_t)sqlite3_column_int64(s_db.stmt_conv_search, 3);
      conv.updated_at = (time_t)sqlite3_column_int64(s_db.stmt_conv_search, 4);
      conv.message_count = sqlite3_column_int(s_db.stmt_conv_search, 5);
      conv.is_archived = sqlite3_column_int(s_db.stmt_conv_search, 6) != 0;
      conv.context_tokens = sqlite3_column_int(s_db.stmt_conv_search, 7);
      conv.context_max = sqlite3_column_int(s_db.stmt_conv_search, 8);

      /* Continuation fields - only load continued_from for search results (chain indicator) */
      conv.continued_from = sqlite3_column_int64(s_db.stmt_conv_search, 9);
      conv.compaction_summary = NULL; /* Load on demand via conv_db_get */

      /* Privacy flag (schema v16+) */
      conv.is_private = sqlite3_column_int(s_db.stmt_conv_search, 11) != 0;

      /* Origin field (schema v17+) */
      const char *origin = (const char *)sqlite3_column_text(s_db.stmt_conv_search, 12);
      if (origin) {
         safe_strscpy(conv.origin, origin);
      } else {
         strcpy(conv.origin, "webui");
      }

      if (callback(&conv, ctx) != 0) {
         break;
      }
   }

   sqlite3_reset(s_db.stmt_conv_search);
   AUTH_DB_UNLOCK();

   return AUTH_DB_SUCCESS;
}

int conv_db_search_content(int user_id,
                           const char *query,
                           const conv_pagination_t *pagination,
                           conversation_callback_t callback,
                           void *ctx) {
   if (user_id <= 0 || !query || !callback) {
      return AUTH_DB_INVALID;
   }

   int limit = CONV_LIST_DEFAULT_LIMIT;
   int offset = 0;
   if (pagination) {
      limit = (pagination->limit > 0 && pagination->limit <= CONV_LIST_MAX_LIMIT)
                  ? pagination->limit
                  : CONV_LIST_DEFAULT_LIMIT;
      offset = (pagination->offset >= 0) ? pagination->offset : 0;
   }

   /* Build escaped LIKE pattern: %query% with wildcards escaped */
   char pattern[CONV_TITLE_MAX * 2 + 3]; /* Worst case: every char escaped + %...% */
   build_like_pattern(query, pattern, sizeof(pattern));

   AUTH_DB_LOCK_OR_FAIL();

   /* Use pre-prepared statement for content search */
   sqlite3_reset(s_db.stmt_conv_search_content);
   sqlite3_bind_int(s_db.stmt_conv_search_content, 1, user_id);
   sqlite3_bind_text(s_db.stmt_conv_search_content, 2, pattern, -1, SQLITE_TRANSIENT);
   sqlite3_bind_int(s_db.stmt_conv_search_content, 3, limit);
   sqlite3_bind_int(s_db.stmt_conv_search_content, 4, offset);

   int rc;
   while ((rc = sqlite3_step(s_db.stmt_conv_search_content)) == SQLITE_ROW) {
      conversation_t conv = { 0 };

      conv.id = sqlite3_column_int64(s_db.stmt_conv_search_content, 0);
      conv.user_id = sqlite3_column_int(s_db.stmt_conv_search_content, 1);

      const char *title = (const char *)sqlite3_column_text(s_db.stmt_conv_search_content, 2);
      if (title) {
         safe_strscpy(conv.title, title);
      }

      conv.created_at = (time_t)sqlite3_column_int64(s_db.stmt_conv_search_content, 3);
      conv.updated_at = (time_t)sqlite3_column_int64(s_db.stmt_conv_search_content, 4);
      conv.message_count = sqlite3_column_int(s_db.stmt_conv_search_content, 5);
      conv.is_archived = sqlite3_column_int(s_db.stmt_conv_search_content, 6) != 0;
      conv.context_tokens = sqlite3_column_int(s_db.stmt_conv_search_content, 7);
      conv.context_max = sqlite3_column_int(s_db.stmt_conv_search_content, 8);

      /* Continuation fields - only load continued_from for search results (chain indicator) */
      conv.continued_from = sqlite3_column_int64(s_db.stmt_conv_search_content, 9);
      conv.compaction_summary = NULL; /* Load on demand via conv_db_get */

      /* Privacy flag (schema v16+) */
      conv.is_private = sqlite3_column_int(s_db.stmt_conv_search_content, 11) != 0;

      /* Origin field (schema v17+) */
      const char *origin = (const char *)sqlite3_column_text(s_db.stmt_conv_search_content, 12);
      if (origin) {
         safe_strscpy(conv.origin, origin);
      } else {
         strcpy(conv.origin, "webui");
      }

      if (callback(&conv, ctx) != 0) {
         break;
      }
   }

   sqlite3_reset(s_db.stmt_conv_search_content);
   AUTH_DB_UNLOCK();

   return AUTH_DB_SUCCESS;
}

/* =============================================================================
 * Context and Metadata Operations
 * ============================================================================= */

int conv_db_update_context(int64_t conv_id, int user_id, int context_tokens, int context_max) {
   if (conv_id <= 0) {
      return AUTH_DB_INVALID;
   }

   AUTH_DB_LOCK_OR_FAIL();

   /* Use prepared statement with ownership check in WHERE clause */
   sqlite3_reset(s_db.stmt_conv_update_context);
   sqlite3_bind_int(s_db.stmt_conv_update_context, 1, context_tokens);
   sqlite3_bind_int(s_db.stmt_conv_update_context, 2, context_max);
   sqlite3_bind_int64(s_db.stmt_conv_update_context, 3, conv_id);
   sqlite3_bind_int(s_db.stmt_conv_update_context, 4, user_id);

   int rc = sqlite3_step(s_db.stmt_conv_update_context);
   sqlite3_reset(s_db.stmt_conv_update_context);

   if (rc != SQLITE_DONE) {
      AUTH_DB_UNLOCK();
      return AUTH_DB_FAILURE;
   }

   int changes = sqlite3_changes(s_db.db);
   AUTH_DB_UNLOCK();

   /* No rows updated = conversation not found or wrong owner */
   return (changes > 0) ? AUTH_DB_SUCCESS : AUTH_DB_NOT_FOUND;
}

int conv_db_lock_llm_settings(int64_t conv_id,
                              int user_id,
                              const char *llm_type,
                              const char *cloud_provider,
                              const char *model,
                              const char *tools_mode,
                              const char *thinking_mode,
                              const char *reasoning_effort) {
   if (conv_id <= 0) {
      return AUTH_DB_INVALID;
   }

   AUTH_DB_LOCK_OR_FAIL();

   /* Update LLM settings only if message_count is 0 (prevents race conditions) */
   const char *sql = "UPDATE conversations SET "
                     "llm_type = ?, cloud_provider = ?, model = ?, "
                     "tools_mode = ?, thinking_mode = ?, reasoning_effort = ? "
                     "WHERE id = ? AND user_id = ? AND message_count = 0";

   sqlite3_stmt *stmt = NULL;
   int rc = sqlite3_prepare_v2(s_db.db, sql, -1, &stmt, NULL);
   if (rc != SQLITE_OK) {
      OLOG_ERROR("auth_db: prepare lock_llm_settings failed: %s", sqlite3_errmsg(s_db.db));
      AUTH_DB_UNLOCK();
      return AUTH_DB_FAILURE;
   }

   /* Bind parameters - use empty string if NULL to avoid storing NULL */
   sqlite3_bind_text(stmt, 1, llm_type ? llm_type : "", -1, SQLITE_STATIC);
   sqlite3_bind_text(stmt, 2, cloud_provider ? cloud_provider : "", -1, SQLITE_STATIC);
   sqlite3_bind_text(stmt, 3, model ? model : "", -1, SQLITE_STATIC);
   sqlite3_bind_text(stmt, 4, tools_mode ? tools_mode : "", -1, SQLITE_STATIC);
   sqlite3_bind_text(stmt, 5, thinking_mode ? thinking_mode : "", -1, SQLITE_STATIC);
   sqlite3_bind_text(stmt, 6, reasoning_effort ? reasoning_effort : "", -1, SQLITE_STATIC);
   sqlite3_bind_int64(stmt, 7, conv_id);
   sqlite3_bind_int(stmt, 8, user_id);

   rc = sqlite3_step(stmt);
   sqlite3_finalize(stmt);

   if (rc != SQLITE_DONE) {
      OLOG_ERROR("auth_db: lock_llm_settings step failed: %s", sqlite3_errmsg(s_db.db));
      AUTH_DB_UNLOCK();
      return AUTH_DB_FAILURE;
   }

   int changes = sqlite3_changes(s_db.db);
   AUTH_DB_UNLOCK();

   /* No rows updated = conversation not found, wrong owner, or already has messages */
   return (changes > 0) ? AUTH_DB_SUCCESS : AUTH_DB_NOT_FOUND;
}

int conv_db_fill_llm_settings_if_empty(int64_t conv_id,
                                       int user_id,
                                       const char *llm_type,
                                       const char *cloud_provider,
                                       const char *model,
                                       const char *tools_mode,
                                       const char *thinking_mode,
                                       const char *reasoning_effort) {
   if (conv_id <= 0) {
      return AUTH_DB_INVALID;
   }

   AUTH_DB_LOCK_OR_FAIL();

   /* Fill ONLY the columns currently NULL/empty. Never overwrites a value the user
    * chose or a continuation inherited from its parent, and has NO message_count
    * gate — so it's race-proof against the first-turn worker persisting the user
    * message (which would otherwise flip message_count to 1 and defeat the
    * lock-style guard). */
   const char *sql =
       "UPDATE conversations SET "
       "llm_type = CASE WHEN llm_type IS NULL OR llm_type = '' THEN ?1 ELSE llm_type END, "
       "cloud_provider = CASE WHEN cloud_provider IS NULL OR cloud_provider = '' "
       "THEN ?2 ELSE cloud_provider END, "
       "model = CASE WHEN model IS NULL OR model = '' THEN ?3 ELSE model END, "
       "tools_mode = CASE WHEN tools_mode IS NULL OR tools_mode = '' THEN ?4 ELSE tools_mode END, "
       "thinking_mode = CASE WHEN thinking_mode IS NULL OR thinking_mode = '' "
       "THEN ?5 ELSE thinking_mode END, "
       "reasoning_effort = CASE WHEN reasoning_effort IS NULL OR reasoning_effort = '' "
       "THEN ?6 ELSE reasoning_effort END "
       "WHERE id = ?7 AND user_id = ?8";

   sqlite3_stmt *stmt = NULL;
   int rc = sqlite3_prepare_v2(s_db.db, sql, -1, &stmt, NULL);
   if (rc != SQLITE_OK) {
      OLOG_ERROR("auth_db: prepare fill_llm_settings failed: %s", sqlite3_errmsg(s_db.db));
      AUTH_DB_UNLOCK();
      return AUTH_DB_FAILURE;
   }

   sqlite3_bind_text(stmt, 1, llm_type ? llm_type : "", -1, SQLITE_STATIC);
   sqlite3_bind_text(stmt, 2, cloud_provider ? cloud_provider : "", -1, SQLITE_STATIC);
   sqlite3_bind_text(stmt, 3, model ? model : "", -1, SQLITE_STATIC);
   sqlite3_bind_text(stmt, 4, tools_mode ? tools_mode : "", -1, SQLITE_STATIC);
   sqlite3_bind_text(stmt, 5, thinking_mode ? thinking_mode : "", -1, SQLITE_STATIC);
   sqlite3_bind_text(stmt, 6, reasoning_effort ? reasoning_effort : "", -1, SQLITE_STATIC);
   sqlite3_bind_int64(stmt, 7, conv_id);
   sqlite3_bind_int(stmt, 8, user_id);

   rc = sqlite3_step(stmt);
   sqlite3_finalize(stmt);

   if (rc != SQLITE_DONE) {
      OLOG_ERROR("auth_db: fill_llm_settings step failed: %s", sqlite3_errmsg(s_db.db));
      AUTH_DB_UNLOCK();
      return AUTH_DB_FAILURE;
   }

   int changes = sqlite3_changes(s_db.db);
   AUTH_DB_UNLOCK();

   /* changes == 0 only when the id/user_id predicate matched no row. */
   return (changes > 0) ? AUTH_DB_SUCCESS : AUTH_DB_NOT_FOUND;
}

int conv_db_unpin_default_llm(const char *llm_type,
                              const char *cloud_provider,
                              const char *model,
                              int *changed_out) {
   if (changed_out) {
      *changed_out = 0;
   }
   if (!llm_type || !cloud_provider || !model) {
      return AUTH_DB_INVALID;
   }
   AUTH_DB_LOCK_OR_FAIL();
   if (sqlite3_exec(s_db.db, "BEGIN IMMEDIATE", NULL, NULL, NULL) != SQLITE_OK) {
      AUTH_DB_UNLOCK();
      return AUTH_DB_FAILURE;
   }
   int result = AUTH_DB_SUCCESS;
   sqlite3_stmt *stmt = NULL;
   /* Once: a marker in system_metadata. */
   bool done = false;
   if (sqlite3_prepare_v2(s_db.db, "SELECT 1 FROM system_metadata WHERE key = ?1", -1, &stmt,
                          NULL) == SQLITE_OK) {
      sqlite3_bind_text(stmt, 1, CONV_DB_UNPIN_MARKER, -1, SQLITE_STATIC);
      done = sqlite3_step(stmt) == SQLITE_ROW;
   } else {
      result = AUTH_DB_FAILURE;
   }
   sqlite3_finalize(stmt);
   stmt = NULL;

   /* Cloud rows stored with exactly the default.  A local row stays local: it
    * may have been kept off the cloud on purpose, and following a default that
    * later moves to a cloud provider would send its history there.  Messaging
    * rows store a selection only when one was made. */
   const char *sql = "UPDATE conversations SET llm_type = '', cloud_provider = '', model = '' "
                     "WHERE ?1 = 'cloud' AND llm_type = 'cloud' AND LOWER(cloud_provider) = ?2 "
                     "AND COALESCE(model, '') = ?3 "
                     "AND COALESCE(origin, '') NOT LIKE 'messaging:%'";
   if (result == AUTH_DB_SUCCESS && !done) {
      if (sqlite3_prepare_v2(s_db.db, sql, -1, &stmt, NULL) == SQLITE_OK) {
         sqlite3_bind_text(stmt, 1, llm_type, -1, SQLITE_STATIC);
         sqlite3_bind_text(stmt, 2, cloud_provider, -1, SQLITE_STATIC);
         sqlite3_bind_text(stmt, 3, model, -1, SQLITE_STATIC);
         if (sqlite3_step(stmt) != SQLITE_DONE) {
            result = AUTH_DB_FAILURE;
         } else if (changed_out) {
            *changed_out = sqlite3_changes(s_db.db);
         }
      } else {
         result = AUTH_DB_FAILURE;
      }
      sqlite3_finalize(stmt);
      stmt = NULL;
      if (result == AUTH_DB_SUCCESS &&
          sqlite3_prepare_v2(s_db.db,
                             "INSERT INTO system_metadata (key, value) VALUES (?1, "
                             "strftime('%s','now'))",
                             -1, &stmt, NULL) == SQLITE_OK) {
         sqlite3_bind_text(stmt, 1, CONV_DB_UNPIN_MARKER, -1, SQLITE_STATIC);
         if (sqlite3_step(stmt) != SQLITE_DONE) {
            result = AUTH_DB_FAILURE;
         }
      } else if (result == AUTH_DB_SUCCESS) {
         result = AUTH_DB_FAILURE;
      }
      sqlite3_finalize(stmt);
   }
   if (result == AUTH_DB_SUCCESS) {
      if (sqlite3_exec(s_db.db, "COMMIT", NULL, NULL, NULL) != SQLITE_OK) {
         result = AUTH_DB_FAILURE;
      }
   }
   if (result != AUTH_DB_SUCCESS) {
      OLOG_ERROR("auth_db: unpin_default_llm failed: %s", sqlite3_errmsg(s_db.db));
      sqlite3_exec(s_db.db, "ROLLBACK", NULL, NULL, NULL);
      if (changed_out) {
         *changed_out = 0;
      }
   }
   AUTH_DB_UNLOCK();
   return result;
}

int conv_db_update_llm_settings(int64_t conv_id,
                                int user_id,
                                const char *llm_type,
                                const char *cloud_provider,
                                const char *model,
                                const char *tools_mode,
                                const char *thinking_mode,
                                const char *reasoning_effort) {
   if (conv_id <= 0) {
      return AUTH_DB_INVALID;
   }

   AUTH_DB_LOCK_OR_FAIL();

   const char *sql = "UPDATE conversations SET "
                     "llm_type = ?, cloud_provider = ?, model = ?, "
                     "tools_mode = ?, thinking_mode = ?, reasoning_effort = ? "
                     "WHERE id = ? AND user_id = ?";

   sqlite3_stmt *stmt = NULL;
   int rc = sqlite3_prepare_v2(s_db.db, sql, -1, &stmt, NULL);
   if (rc != SQLITE_OK) {
      OLOG_ERROR("auth_db: prepare update_llm_settings failed: %s", sqlite3_errmsg(s_db.db));
      AUTH_DB_UNLOCK();
      return AUTH_DB_FAILURE;
   }

   sqlite3_bind_text(stmt, 1, llm_type ? llm_type : "", -1, SQLITE_STATIC);
   sqlite3_bind_text(stmt, 2, cloud_provider ? cloud_provider : "", -1, SQLITE_STATIC);
   sqlite3_bind_text(stmt, 3, model ? model : "", -1, SQLITE_STATIC);
   sqlite3_bind_text(stmt, 4, tools_mode ? tools_mode : "", -1, SQLITE_STATIC);
   sqlite3_bind_text(stmt, 5, thinking_mode ? thinking_mode : "", -1, SQLITE_STATIC);
   sqlite3_bind_text(stmt, 6, reasoning_effort ? reasoning_effort : "", -1, SQLITE_STATIC);
   sqlite3_bind_int64(stmt, 7, conv_id);
   sqlite3_bind_int(stmt, 8, user_id);

   rc = sqlite3_step(stmt);
   sqlite3_finalize(stmt);

   if (rc != SQLITE_DONE) {
      OLOG_ERROR("auth_db: update_llm_settings step failed: %s", sqlite3_errmsg(s_db.db));
      AUTH_DB_UNLOCK();
      return AUTH_DB_FAILURE;
   }

   int changes = sqlite3_changes(s_db.db);
   AUTH_DB_UNLOCK();

   return (changes > 0) ? AUTH_DB_SUCCESS : AUTH_DB_NOT_FOUND;
}

/* =============================================================================
 * Message Operations
 * ============================================================================= */

/* Read the content + tool/reasoning columns + created_at + is_error + email_ref from a
 * message-SELECT row whose projection is (id, conversation_id, role, content, tool_calls,
 * tool_call_id, reasoning, created_at, is_error, email_ref).  All pointers are borrowed (valid
 * only during the callback). */
static void msg_read_columns(conversation_message_t *msg, sqlite3_stmt *stmt) {
   msg->content = (char *)sqlite3_column_text(stmt, 3);
   msg->tool_calls = (char *)sqlite3_column_text(stmt, 4);
   msg->tool_call_id = (char *)sqlite3_column_text(stmt, 5);
   msg->reasoning = (char *)sqlite3_column_text(stmt, 6);
   msg->created_at = (time_t)sqlite3_column_int64(stmt, 7);
   msg->is_error = sqlite3_column_int(stmt, 8);
   msg->email_ref = (char *)sqlite3_column_text(stmt, 9);
   msg->stopped = sqlite3_column_int(stmt, 10) != 0;
   msg->failed_reason = (const char *)sqlite3_column_text(stmt, 11);
   msg->failed_reasoning = (const char *)sqlite3_column_text(stmt, 12);
}

int conv_db_get_messages(int64_t conv_id, int user_id, message_callback_t callback, void *ctx) {
   if (conv_id <= 0 || !callback) {
      return AUTH_DB_INVALID;
   }

   AUTH_DB_LOCK_OR_FAIL();

   /* Single query with ownership check via JOIN */
   sqlite3_reset(s_db.stmt_msg_get);
   sqlite3_bind_int64(s_db.stmt_msg_get, 1, conv_id);
   sqlite3_bind_int(s_db.stmt_msg_get, 2, user_id);

   int rc;
   while ((rc = sqlite3_step(s_db.stmt_msg_get)) == SQLITE_ROW) {
      conversation_message_t msg = { 0 };

      msg.id = sqlite3_column_int64(s_db.stmt_msg_get, 0);
      msg.conversation_id = sqlite3_column_int64(s_db.stmt_msg_get, 1);

      const char *role = (const char *)sqlite3_column_text(s_db.stmt_msg_get, 2);
      if (role) {
         safe_strscpy(msg.role, role);
      }

      /* Column pointers are only valid during the callback */
      msg_read_columns(&msg, s_db.stmt_msg_get);

      if (callback(&msg, ctx) != 0) {
         break;
      }
   }

   sqlite3_reset(s_db.stmt_msg_get);
   AUTH_DB_UNLOCK();

   return AUTH_DB_SUCCESS;
}

int conv_db_get_messages_after(int64_t conv_id,
                               int user_id,
                               int64_t after_id,
                               message_callback_t callback,
                               void *ctx) {
   if (conv_id <= 0 || !callback) {
      return AUTH_DB_INVALID;
   }

   AUTH_DB_LOCK_OR_FAIL();

   /* Ownership check via JOIN; bounded to messages after the compaction watermark. */
   sqlite3_reset(s_db.stmt_msg_get_after);
   sqlite3_bind_int64(s_db.stmt_msg_get_after, 1, conv_id);
   sqlite3_bind_int(s_db.stmt_msg_get_after, 2, user_id);
   sqlite3_bind_int64(s_db.stmt_msg_get_after, 3, after_id);

   int rc;
   while ((rc = sqlite3_step(s_db.stmt_msg_get_after)) == SQLITE_ROW) {
      conversation_message_t msg = { 0 };

      msg.id = sqlite3_column_int64(s_db.stmt_msg_get_after, 0);
      msg.conversation_id = sqlite3_column_int64(s_db.stmt_msg_get_after, 1);

      const char *role = (const char *)sqlite3_column_text(s_db.stmt_msg_get_after, 2);
      if (role) {
         safe_strscpy(msg.role, role);
      }

      /* Column pointers are only valid during the callback */
      msg_read_columns(&msg, s_db.stmt_msg_get_after);

      if (callback(&msg, ctx) != 0) {
         break;
      }
   }

   sqlite3_reset(s_db.stmt_msg_get_after);
   AUTH_DB_UNLOCK();

   return AUTH_DB_SUCCESS;
}

int conv_db_get_messages_admin(int64_t conv_id, message_callback_t callback, void *ctx) {
   if (conv_id <= 0 || !callback) {
      return AUTH_DB_INVALID;
   }

   AUTH_DB_LOCK_OR_FAIL();

   sqlite3_reset(s_db.stmt_msg_get_admin);
   sqlite3_bind_int64(s_db.stmt_msg_get_admin, 1, conv_id);

   int rc;
   while ((rc = sqlite3_step(s_db.stmt_msg_get_admin)) == SQLITE_ROW) {
      conversation_message_t msg = { 0 };

      msg.id = sqlite3_column_int64(s_db.stmt_msg_get_admin, 0);
      msg.conversation_id = sqlite3_column_int64(s_db.stmt_msg_get_admin, 1);

      const char *role = (const char *)sqlite3_column_text(s_db.stmt_msg_get_admin, 2);
      if (role) {
         safe_strscpy(msg.role, role);
      }

      msg_read_columns(&msg, s_db.stmt_msg_get_admin);

      if (callback(&msg, ctx) != 0) {
         break;
      }
   }

   sqlite3_reset(s_db.stmt_msg_get_admin);
   AUTH_DB_UNLOCK();

   return AUTH_DB_SUCCESS;
}

/* =============================================================================
 * Utility Operations
 * ============================================================================= */

int conv_db_count(int user_id, int *count_out) {
   if (user_id <= 0 || !count_out) {
      return AUTH_DB_FAILURE;
   }

   AUTH_DB_LOCK_OR_FAIL();

   sqlite3_reset(s_db.stmt_conv_count);
   sqlite3_bind_int(s_db.stmt_conv_count, 1, user_id);

   if (sqlite3_step(s_db.stmt_conv_count) == SQLITE_ROW) {
      *count_out = sqlite3_column_int(s_db.stmt_conv_count, 0);
   } else {
      sqlite3_reset(s_db.stmt_conv_count);
      AUTH_DB_UNLOCK();
      return AUTH_DB_FAILURE;
   }

   sqlite3_reset(s_db.stmt_conv_count);
   AUTH_DB_UNLOCK();

   return AUTH_DB_SUCCESS;
}

int conv_db_find_continuation(int64_t parent_id, int user_id, int64_t *continuation_id_out) {
   if (parent_id <= 0 || user_id <= 0 || !continuation_id_out) {
      return AUTH_DB_FAILURE;
   }

   *continuation_id_out = 0;

   AUTH_DB_LOCK_OR_FAIL();

   /* Find conversation where continued_from = parent_id and user_id matches */
   const char *sql = "SELECT id FROM conversations "
                     "WHERE continued_from = ? AND user_id = ? "
                     "ORDER BY created_at DESC LIMIT 1";

   sqlite3_stmt *stmt = NULL;
   int rc = sqlite3_prepare_v2(s_db.db, sql, -1, &stmt, NULL);
   if (rc != SQLITE_OK) {
      OLOG_ERROR("auth_db: prepare find_continuation failed: %s", sqlite3_errmsg(s_db.db));
      AUTH_DB_UNLOCK();
      return AUTH_DB_FAILURE;
   }

   sqlite3_bind_int64(stmt, 1, parent_id);
   sqlite3_bind_int(stmt, 2, user_id);

   int result = AUTH_DB_NOT_FOUND;
   if (sqlite3_step(stmt) == SQLITE_ROW) {
      *continuation_id_out = sqlite3_column_int64(stmt, 0);
      result = AUTH_DB_SUCCESS;
   }

   sqlite3_finalize(stmt);
   AUTH_DB_UNLOCK();

   return result;
}

void conv_generate_title(const char *content, char *title_out, size_t max_len) {
   if (!content || !title_out || max_len == 0) {
      if (title_out && max_len > 0) {
         title_out[0] = '\0';
      }
      return;
   }

   /* Skip leading whitespace */
   while (*content && (*content == ' ' || *content == '\t' || *content == '\n')) {
      content++;
   }

   /* Target ~50 chars, but truncate at word boundary */
   size_t target_len = 50;
   if (target_len >= max_len) {
      target_len = max_len - 4; /* Leave room for "..." */
   }

   size_t content_len = strlen(content);
   if (content_len <= target_len) {
      /* Content fits entirely */
      safe_strncpy(title_out, content, max_len);

      /* Remove trailing newlines */
      size_t len = strlen(title_out);
      while (len > 0 && (title_out[len - 1] == '\n' || title_out[len - 1] == '\r')) {
         title_out[--len] = '\0';
      }
      return;
   }

   /* Find last word boundary before target_len */
   size_t cut_pos = target_len;
   while (cut_pos > 0 && content[cut_pos] != ' ' && content[cut_pos] != '\t') {
      cut_pos--;
   }

   /* If no word boundary found, just cut at target_len */
   if (cut_pos == 0) {
      cut_pos = target_len;
   }

   /* Never split a multibyte UTF-8 codepoint: if the cut lands mid-sequence (the
    * byte at cut_pos is a 10xxxxxx continuation byte), back up to the codepoint
    * boundary.  Invalid UTF-8 in a stored title breaks the ENTIRE conversation-list
    * JSON frame on the client (JSON.parse throws), not just this row — and voice
    * transcripts route non-ASCII text through here. */
   while (cut_pos > 0 && ((unsigned char)content[cut_pos] & 0xC0) == 0x80) {
      cut_pos--;
   }

   /* Copy the bounded substring and NUL-terminate. cut_pos <= target_len < max_len,
    * and content has > target_len bytes here (the fits-entirely case returned above),
    * so all cut_pos bytes are valid and the terminator lands in range. memcpy, not
    * strncpy: the 3rd arg is an exact copy length, not a buffer capacity, and we add
    * the NUL ourselves — strncpy's truncation/padding semantics don't apply. */
   memcpy(title_out, content, cut_pos);
   title_out[cut_pos] = '\0';

   /* Trim trailing whitespace before ellipsis */
   while (cut_pos > 0 && (title_out[cut_pos - 1] == ' ' || title_out[cut_pos - 1] == '\t')) {
      title_out[--cut_pos] = '\0';
   }

   /* Add ellipsis if there's room - use direct assignment instead of strcat */
   if (cut_pos + 3 < max_len) {
      title_out[cut_pos] = '.';
      title_out[cut_pos + 1] = '.';
      title_out[cut_pos + 2] = '.';
      title_out[cut_pos + 3] = '\0';
   }
}

int conv_db_get_messages_by_range(int64_t conv_id,
                                  int user_id,
                                  int64_t start_id,
                                  int64_t end_id,
                                  int max_rows,
                                  bool include_private,
                                  message_callback_t callback,
                                  void *ctx) {
   if (conv_id <= 0 || !callback || start_id <= 0 || end_id <= 0 || end_id < start_id)
      return AUTH_DB_INVALID;

   AUTH_DB_LOCK_OR_FAIL();

   /* Explicit ownership check — return FORBIDDEN rather than silent empty result */
   /* No caller is anonymous here: user_id <= 0 would be the helper's wildcard. */
   if (user_id <= 0 || conversation_owner_locked(conv_id, user_id) == 0) {
      AUTH_DB_UNLOCK();
      return AUTH_DB_FORBIDDEN;
   }
   int rc;

   /* Defense-in-depth: when `include_private = false` (the memory/provenance
    * default), suppress rows from private conversations in SQL itself.  Even
    * if an upstream caller fails to filter, private content cannot leak.
    *
    * The row cap is a SQL `LIMIT` (row count), NOT a `start_id + N` bound on
    * the ID span: `messages.id` is a global sparse autoincrement, so a
    * conversation's messages occupy a high, narrow ID block far above a
    * provenance range that starts at 1 — an arithmetic ID cap would window
    * past every real row and return nothing. */
   const char *base =
       include_private
           ? "SELECT m.id, m.conversation_id, m.role, m.content, "
             "m.created_at, " CONV_MSG_EMAIL_REF_COL(m) ", " CONV_MSG_STOPPED_COL(
                 m) ", " CONV_MSG_FAILED_COLS(m) " FROM messages m "
                                                 "INNER JOIN conversations c ON m.conversation_id "
                                                 "= c.id "
                                                 "WHERE m.conversation_id = ? AND c.user_id = ? "
                                                 "AND m.id BETWEEN ? AND ? AND m.kind IS NULL "
                                                 "ORDER BY m.id ASC"
           : "SELECT m.id, m.conversation_id, m.role, m.content, "
             "m.created_at, " CONV_MSG_EMAIL_REF_COL(m) ", " CONV_MSG_STOPPED_COL(
                 m) ", " CONV_MSG_FAILED_COLS(m) " FROM messages m "
                                                 "INNER JOIN conversations c ON m.conversation_id "
                                                 "= c.id "
                                                 "WHERE m.conversation_id = ? AND c.user_id = ? "
                                                 "AND c.is_private = 0 "
                                                 "AND m.id BETWEEN ? AND ? AND m.kind IS NULL "
                                                 "ORDER BY m.id ASC";

   char sql[768];
   snprintf(sql, sizeof(sql), "%s%s", base, max_rows > 0 ? " LIMIT ?" : "");

   sqlite3_stmt *stmt = NULL;
   rc = sqlite3_prepare_v2(s_db.db, sql, -1, &stmt, NULL);
   if (rc != SQLITE_OK) {
      OLOG_ERROR("conv_db_get_messages_by_range: prepare failed: %s", sqlite3_errmsg(s_db.db));
      AUTH_DB_UNLOCK();
      return AUTH_DB_FAILURE;
   }

   sqlite3_bind_int64(stmt, 1, conv_id);
   sqlite3_bind_int(stmt, 2, user_id);
   sqlite3_bind_int64(stmt, 3, start_id);
   sqlite3_bind_int64(stmt, 4, end_id);
   if (max_rows > 0)
      sqlite3_bind_int(stmt, 5, max_rows);

   while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
      conversation_message_t msg = { 0 };
      msg.id = sqlite3_column_int64(stmt, 0);
      msg.conversation_id = sqlite3_column_int64(stmt, 1);

      const char *role = (const char *)sqlite3_column_text(stmt, 2);
      if (role) {
         safe_strscpy(msg.role, role);
      }

      msg.content = (char *)sqlite3_column_text(stmt, 3);
      msg.created_at = (time_t)sqlite3_column_int64(stmt, 4);
      msg.email_ref = (char *)sqlite3_column_text(stmt, 5);
      msg.stopped = sqlite3_column_int(stmt, 6) != 0;
      msg.failed_reason = (const char *)sqlite3_column_text(stmt, 7);
      msg.failed_reasoning = (const char *)sqlite3_column_text(stmt, 8);

      if (callback(&msg, ctx) != 0)
         break;
   }

   sqlite3_finalize(stmt);

   /* SQLITE_DONE = ran to completion; SQLITE_ROW = a callback asked to stop
    * early (intentional, e.g. a caller-side cap) — both are success.  Any
    * other code is a mid-iteration DB error (BUSY/ERROR/CORRUPT): report it
    * rather than let a partial/empty result masquerade as a clean read.
    * errmsg is read under the lock (before unlock) so it stays accurate. */
   int result = (rc == SQLITE_DONE || rc == SQLITE_ROW) ? AUTH_DB_SUCCESS : AUTH_DB_FAILURE;
   if (result != AUTH_DB_SUCCESS)
      OLOG_ERROR("conv_db_get_messages_by_range: step failed: %s", sqlite3_errmsg(s_db.db));

   AUTH_DB_UNLOCK();
   return result;
}

int conv_db_get_max_msg_id(int64_t conv_id, int user_id, int64_t *max_id_out) {
   if (conv_id <= 0 || !max_id_out)
      return AUTH_DB_FAILURE;
   *max_id_out = 0;

   AUTH_DB_LOCK_OR_FAIL();

   /* Ownership check */
   /* No caller is anonymous here: user_id <= 0 would be the helper's wildcard. */
   if (user_id <= 0 || conversation_owner_locked(conv_id, user_id) == 0) {
      AUTH_DB_UNLOCK();
      return AUTH_DB_FORBIDDEN;
   }
   int rc;

   const char *sql = "SELECT " CONV_EXTRACTION_MAX_MSG_ID_SQL("?");
   sqlite3_stmt *stmt = NULL;
   rc = sqlite3_prepare_v2(s_db.db, sql, -1, &stmt, NULL);
   if (rc != SQLITE_OK) {
      AUTH_DB_UNLOCK();
      return AUTH_DB_FAILURE;
   }
   sqlite3_bind_int64(stmt, 1, conv_id);
   if (sqlite3_step(stmt) == SQLITE_ROW) {
      *max_id_out = sqlite3_column_int64(stmt, 0);
   }
   sqlite3_finalize(stmt);
   AUTH_DB_UNLOCK();
   return AUTH_DB_SUCCESS;
}

/* The briefing's last row and whether the user replied; with @p mark, the
 * cursor moved past it too. */
static int briefing_end(int64_t conv_id,
                        int user_id,
                        bool mark,
                        int64_t *end_id_out,
                        bool *replied_out) {
   if (conv_id <= 0 || !end_id_out || !replied_out)
      return AUTH_DB_FAILURE;
   *end_id_out = 0;
   *replied_out = false;

   /* The briefing is everything before the user's second message; the first
    * row must be the scheduler's line, else this isn't a briefing we can bound.  Request-context
    * rows are never counted, the same units as conversations.message_count and the extraction
    * cursor. */
   static const char *find_sql =
       "WITH v AS (SELECT id, role FROM messages WHERE conversation_id = ?1 AND kind IS NULL), "
       "f AS (SELECT v.id FROM v, messages m WHERE v.id = (SELECT MIN(id) FROM v) "
       "AND v.role = 'user' AND m.id = v.id AND m.content LIKE '" BRIEFING_USER_INTENT_LIKE "'), "
       "r AS (SELECT MIN(v.id) AS id FROM v, f WHERE v.role = 'user' AND v.id > f.id), "
       "e AS (SELECT MAX(v.id) AS id FROM v, r WHERE r.id IS NULL OR v.id < r.id) "
       "SELECT e.id, (SELECT COUNT(*) FROM v WHERE v.id <= e.id), r.id IS NOT NULL "
       "FROM conversations c, f, e, r WHERE c.id = ?1 AND c.origin = 'briefing'";
   /* Forward only: never undo a cursor something else (a forget) moved on.
    * The rows passed are DAWN's digest of outside content: the floor takes
    * OTHER with the cursor. */
   static const char *mark_sql =
       "UPDATE conversations SET last_extracted_msg_id = MAX(last_extracted_msg_id, ?2), "
       "last_extracted_msg_count = MAX(last_extracted_msg_count, ?3), extraction_attempts = 0, "
       "outside = CASE WHEN outside IN (" OUTSIDE_UNTAINTED_SQL ") THEN 7 ELSE outside END "
       "WHERE id = ?1 AND last_extracted_msg_id < ?2";

   AUTH_DB_LOCK_OR_FAIL();
   /* No caller is anonymous here: user_id <= 0 would be the helper's wildcard. */
   if (user_id <= 0 || conversation_owner_locked(conv_id, user_id) == 0) {
      AUTH_DB_UNLOCK();
      return AUTH_DB_FORBIDDEN;
   }

   sqlite3_stmt *stmt = NULL;
   if (sqlite3_prepare_v2(s_db.db, find_sql, -1, &stmt, NULL) != SQLITE_OK) {
      AUTH_DB_UNLOCK();
      return AUTH_DB_FAILURE;
   }
   sqlite3_bind_int64(stmt, 1, conv_id);
   int rc = sqlite3_step(stmt);
   int64_t end = 0;
   int rows = 0;
   bool replied = false;
   if (rc == SQLITE_ROW && sqlite3_column_type(stmt, 0) != SQLITE_NULL) {
      end = sqlite3_column_int64(stmt, 0);
      rows = sqlite3_column_int(stmt, 1);
      replied = sqlite3_column_int(stmt, 2) != 0;
   }
   sqlite3_finalize(stmt);
   if (rc != SQLITE_ROW && rc != SQLITE_DONE) {
      AUTH_DB_UNLOCK();
      return AUTH_DB_FAILURE;
   }

   if (end > 0 && mark) {
      /* No reply: every row is the briefing, so the whole conversation. */
      if (sqlite3_prepare_v2(s_db.db, mark_sql, -1, &stmt, NULL) != SQLITE_OK) {
         AUTH_DB_UNLOCK();
         return AUTH_DB_FAILURE;
      }
      sqlite3_bind_int64(stmt, 1, conv_id);
      sqlite3_bind_int64(stmt, 2, end);
      sqlite3_bind_int(stmt, 3, rows);
      rc = sqlite3_step(stmt);
      sqlite3_finalize(stmt);
      if (rc != SQLITE_DONE) {
         AUTH_DB_UNLOCK();
         return AUTH_DB_FAILURE;
      }
   }
   AUTH_DB_UNLOCK();
   *end_id_out = end;
   *replied_out = replied;
   return AUTH_DB_SUCCESS;
}

int conv_db_briefing_mark_extracted(int64_t conv_id,
                                    int user_id,
                                    int64_t *end_id_out,
                                    bool *replied_out) {
   return briefing_end(conv_id, user_id, true, end_id_out, replied_out);
}

int conv_db_briefing_end(int64_t conv_id, int user_id, int64_t *end_id_out, bool *replied_out) {
   return briefing_end(conv_id, user_id, false, end_id_out, replied_out);
}

/* =============================================================================
 * Summary Nodes (LCM Phase 4 — hierarchical summaries)
 * ============================================================================= */

void summary_node_free(summary_node_t *node) {
   if (node) {
      free(node->summary_text);
      node->summary_text = NULL;
   }
}

static void summary_node_from_row(sqlite3_stmt *stmt, summary_node_t *node) {
   node->id = sqlite3_column_int64(stmt, 0);
   node->conversation_id = sqlite3_column_int64(stmt, 1);
   node->prior_node_id = sqlite3_column_type(stmt, 2) == SQLITE_NULL
                             ? 0
                             : sqlite3_column_int64(stmt, 2);
   node->depth = sqlite3_column_int(stmt, 3);
   node->msg_id_start = sqlite3_column_int64(stmt, 4);
   node->msg_id_end = sqlite3_column_int64(stmt, 5);
   node->level = sqlite3_column_int(stmt, 6);
   const char *text = (const char *)sqlite3_column_text(stmt, 7);
   node->summary_text = text ? strdup(text) : NULL;
   node->token_count = sqlite3_column_int(stmt, 8);
   node->created_at = (time_t)sqlite3_column_int64(stmt, 9);
}

int summary_node_get(int64_t node_id, summary_node_t *node_out) {
   if (node_id <= 0 || !node_out)
      return AUTH_DB_INVALID;

   memset(node_out, 0, sizeof(*node_out));
   AUTH_DB_LOCK_OR_FAIL();

   const char *sql = "SELECT id, conversation_id, prior_node_id, depth, "
                     "msg_id_start, msg_id_end, level, summary_text, token_count, created_at "
                     "FROM summary_nodes WHERE id = ?";

   sqlite3_stmt *s = NULL;
   int rc = sqlite3_prepare_v2(s_db.db, sql, -1, &s, NULL);
   if (rc != SQLITE_OK) {
      AUTH_DB_UNLOCK();
      return AUTH_DB_FAILURE;
   }

   sqlite3_bind_int64(s, 1, node_id);
   rc = sqlite3_step(s);

   if (rc == SQLITE_ROW) {
      summary_node_from_row(s, node_out);
      sqlite3_finalize(s);
      AUTH_DB_UNLOCK();
      return AUTH_DB_SUCCESS;
   }

   sqlite3_finalize(s);
   AUTH_DB_UNLOCK();
   return AUTH_DB_NOT_FOUND;
}

int summary_node_get_latest(int64_t conv_id, summary_node_t *node_out) {
   if (conv_id <= 0 || !node_out)
      return AUTH_DB_INVALID;

   memset(node_out, 0, sizeof(*node_out));
   AUTH_DB_LOCK_OR_FAIL();

   const char *sql = "SELECT id, conversation_id, prior_node_id, depth, "
                     "msg_id_start, msg_id_end, level, summary_text, token_count, created_at "
                     "FROM summary_nodes WHERE conversation_id = ? "
                     "ORDER BY id DESC LIMIT 1";

   sqlite3_stmt *s = NULL;
   int rc = sqlite3_prepare_v2(s_db.db, sql, -1, &s, NULL);
   if (rc != SQLITE_OK) {
      AUTH_DB_UNLOCK();
      return AUTH_DB_FAILURE;
   }

   sqlite3_bind_int64(s, 1, conv_id);
   rc = sqlite3_step(s);

   if (rc == SQLITE_ROW) {
      summary_node_from_row(s, node_out);
      sqlite3_finalize(s);
      AUTH_DB_UNLOCK();
      return AUTH_DB_SUCCESS;
   }

   sqlite3_finalize(s);
   AUTH_DB_UNLOCK();
   return AUTH_DB_NOT_FOUND;
}
