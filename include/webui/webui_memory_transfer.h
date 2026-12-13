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
 * Memory import over HTTP: POST /api/memory/import?commit=0|1[&format=json|text]
 * [&forgotten=1] with the file or pasted text as the body.  The body is read on
 * the HTTP connection, then a detached worker (holding the user's memory-job
 * slot) runs the import and pushes a memory_import frame to the user's tabs.
 */

#ifndef WEBUI_MEMORY_TRANSFER_H
#define WEBUI_MEMORY_TRANSFER_H

#include <libwebsockets.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct memory_import_upload memory_import_upload_t;

/**
 * @brief Start an upload for @p user_id (the route's login checked)
 *
 * Reads the query (commit, format, forgotten) and the Content-Length: one over
 * MEMORY_IMPORT_MAX_BYTES is answered 413 {error, max_bytes}, an empty body 400.
 *
 * @param wsi     The HTTP connection
 * @param out     Receives the upload (NULL when answered already)
 * @param user_id The logged-in user
 * @return 0 to read the body (*out set), else the connection's close code
 *         (the reply sent)
 */
int webui_memory_import_upload_start(struct lws *wsi, memory_import_upload_t **out, int user_id);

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
 * @brief Free an upload the connection closed on
 *
 * @param up The upload (may be NULL)
 */
void webui_memory_import_upload_free(memory_import_upload_t *up);

#ifdef __cplusplus
}
#endif

#endif /* WEBUI_MEMORY_TRANSFER_H */
