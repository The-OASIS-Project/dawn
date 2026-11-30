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
 * The steps of the Home Assistant realtime listener's thread, for a unit test
 * that drives them without the thread or a network.  Not for anything else:
 * the public API is homeassistant_ws.h.  Only with DAWN_ENABLE_HA_REALTIME.
 */

#ifndef HOMEASSISTANT_WS_INTERNAL_H
#define HOMEASSISTANT_WS_INTERNAL_H

#include <libwebsockets.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/** The listener's libwebsockets callback (connect, receive, writeable, close). */
int ha_ws_callback(struct lws *wsi,
                   enum lws_callback_reasons reason,
                   void *user,
                   void *in,
                   size_t len);

/** Clear the per-connection state before a new connection (keeps the backoff). */
void ha_ws_reset_connection(void);

/** The checks the thread runs after each service pass: liveness, the dirty-set
 *  flush, a due reseed. */
void ha_ws_run_checks(void);

/** True once if a frame asked for the connection to be closed and retried. */
bool ha_ws_take_reconnect_request(void);

#ifdef __cplusplus
}
#endif

#endif /* HOMEASSISTANT_WS_INTERNAL_H */
