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
 * Memory export and import over HTTP.  GET /api/memory/export?format=json|text
 * downloads the user's memory as a file, GET /api/memory/export/saved the copy
 * a Replace saved.  POST /api/memory/import?commit=0|1[&format=json|text]
 * [&forgotten=1][&as_in_file=1][&replace=1] takes the file or pasted text as
 * the body; &from=saved (no body) puts the saved copy back.  The body is read on
 * the HTTP connection, then a detached worker (holding the user's memory-job
 * slot) runs the import and pushes a memory_import frame to the user's tabs.
 */

#ifndef WEBUI_MEMORY_TRANSFER_H
#define WEBUI_MEMORY_TRANSFER_H

#include <libwebsockets.h>
#include <stddef.h>

#include "auth/auth_db.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct memory_import_upload memory_import_upload_t;

/**
 * @brief Start an upload for @p user_id (the route's login checked)
 *
 * Reads the query (commit, format, forgotten, as_in_file, replace, from) and
 * the Content-Length: one over MEMORY_IMPORT_MAX_BYTES is answered 413 {error,
 * max_bytes}, an empty body 400.  from=saved reads no body: the job starts at
 * once (202, or 404 when there is no saved copy, 409 when busy).
 *
 * @param wsi     The HTTP connection
 * @param out     Receives the upload (NULL when answered already)
 * @param session The logged-in user's login (its user and name; a committed
 *                import is audit-logged as MEMORY_IMPORTED with counts only)
 * @return 0 to read the body (*out set), else the connection's close code
 *         (the reply sent)
 */
int webui_memory_import_upload_start(struct lws *wsi,
                                     memory_import_upload_t **out,
                                     const auth_session_t *session);

/**
 * @brief Take a piece of the body (past the cap it is dropped, and answered
 *        413 at completion)
 *
 * @param wsi  The HTTP connection
 * @param up   The upload
 * @param data The piece
 * @param len  Its length
 * @return 0, or the connection's close code (out of memory)
 */
int webui_memory_import_upload_body(struct lws *wsi,
                                    memory_import_upload_t *up,
                                    const void *data,
                                    size_t len);

/**
 * @brief The body is complete: 202 {import_id, max_bytes} with the worker
 *        started, 409 when the user has another memory job running, 400 for an
 *        empty body, 413 past the cap.  Takes (frees) @p up.
 *
 * @param wsi The HTTP connection
 * @param up  The upload (freed)
 * @return The connection's close code (the reply is sent)
 */
int webui_memory_import_upload_complete(struct lws *wsi, memory_import_upload_t *up);

/**
 * @brief Answer GET /api/memory/export?format=json|text for the logged-in
 *        user (the route's login and origin checked)
 *
 * Writes the export to a temporary file under <data_dir>/memory-exports,
 * serves it as an attachment ("dawn-memory-YYYY-MM-DD.json" or ".txt") and
 * removes the file's name at once (libwebsockets reads it from the open
 * file); audit-logged as MEMORY_EXPORTED.  400 for another format, 409 while
 * another memory job of the user's runs (an import, Delete All, a
 * conversation's forget), 500 when it can't be written.
 *
 * @param wsi     The HTTP connection
 * @param session The logged-in user's login
 * @return 0 while the file is sent, else the connection's close code
 */
int webui_memory_export_serve(struct lws *wsi, const auth_session_t *session);

/**
 * @brief Answer GET /api/memory/export/saved: the copy of the user's memory
 *        the last Replace saved, as an attachment
 *        ("dawn-memory-before-replace-YYYY-MM-DD.json", the date it was
 *        saved); 404 when there is none.  Audit-logged as MEMORY_EXPORTED
 *        ("saved copy").  The copy stays.
 *
 * @param wsi     The HTTP connection (the route's login and origin checked)
 * @param session The logged-in user's login
 * @return 0 while the file is sent, else the connection's close code
 */
int webui_memory_export_saved_serve(struct lws *wsi, const auth_session_t *session);

/**
 * @brief Free an upload the connection closed on
 *
 * @param up The upload (may be NULL)
 */
void webui_memory_import_upload_free(memory_import_upload_t *up);

#ifdef __cplusplus
}
#endif

#endif /* WEBUI_MEMORY_TRANSFER_H */
