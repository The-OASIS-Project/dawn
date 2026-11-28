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
 * The WebUI login's credential check: the user, their lockout, their password,
 * the attempt recorded, and on success a new session.  Kept apart from the
 * HTTP handler (webui_http.c) so it runs without a connection.
 */

#ifndef WEBUI_LOGIN_CHECK_H
#define WEBUI_LOGIN_CHECK_H

#include "auth/auth_db.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Check a login's credentials and, if they pass, open its session
 *
 * Looks up @p username, refuses a locked account (clearing an expired lock),
 * checks @p password, and records the attempt against @p normalized_ip.  A
 * wrong password counts toward the account's lockout.  An unknown name costs
 * the same password check as a known one, and gets the same reply as a wrong
 * password, so neither tells which names exist.  On success a session token
 * is generated and its session created; the caller records the login.
 *
 * @param username      The name given
 * @param password      The password given (NULL is a wrong password)
 * @param client_ip     The client's address, for logs and the session
 * @param normalized_ip The address the attempt is recorded against
 * @param user_agent    The client's User-Agent, for the session
 * @param user_out      Receives the user on success
 * @param token_out     Receives the new session's token on success
 * @param refusal_out   Receives a refusal's JSON body; NULL on success
 * @return The reply's HTTP status: HTTP_STATUS_OK on success, otherwise
 *         that of the refusal in @p refusal_out
 */
int webui_login_check(const char *username,
                      const char *password,
                      const char *client_ip,
                      const char *normalized_ip,
                      const char *user_agent,
                      auth_user_t *user_out,
                      char token_out[AUTH_TOKEN_LEN],
                      const char **refusal_out);

#ifdef __cplusplus
}
#endif

#endif /* WEBUI_LOGIN_CHECK_H */
