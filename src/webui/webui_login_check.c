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
 * The WebUI login's credential check (see webui_login_check.h).
 */

#include "webui/webui_login_check.h"

#include <libwebsockets.h>
#include <time.h>

#include "auth/auth_crypto.h"
#include "logging.h"

/* One reply for an unknown name and a wrong password, so they can't be told apart. */
static const char k_invalid_credentials[] = "{\"success\":false,\"error\":\"Invalid credentials\"}";

int webui_login_check(const char *username,
                      const char *password,
                      const char *client_ip,
                      const char *normalized_ip,
                      const char *user_agent,
                      auth_user_t *user_out,
                      char token_out[AUTH_TOKEN_LEN],
                      const char **refusal_out) {
   auth_user_t *user = user_out;
   *refusal_out = NULL;

   if (auth_db_get_user(username, user) != AUTH_DB_SUCCESS) {
      (void)auth_password_matches_nobody(password);
      /* The name isn't logged: a password typed into the username box lands here. */
      OLOG_WARNING("WebUI: Login failed - user not found, from %s", client_ip);
      auth_db_log_attempt(normalized_ip, username, false);
      *refusal_out = k_invalid_credentials;
      return HTTP_STATUS_UNAUTHORIZED;
   }

   /* Check if account is locked */
   time_t now = time(NULL);
   if (user->lockout_until > now) {
      OLOG_WARNING("WebUI: Login failed - account locked: %s from %s", username, client_ip);
      auth_db_log_attempt(normalized_ip, username, false);
      *refusal_out = "{\"success\":false,\"error\":\"Account temporarily locked\"}";
      return HTTP_STATUS_FORBIDDEN;
   } else if (user->lockout_until > 0 && user->lockout_until <= now) {
      /* Lockout expired - reset failed attempts counter */
      auth_db_reset_failed_attempts(username);
      auth_db_set_lockout(username, 0);
      OLOG_INFO("WebUI: Lockout expired, reset failed attempts: %s", username);
   }

   if (!auth_user_password_matches(user, password)) {
      auth_db_increment_failed_attempts(username);
      auth_db_log_attempt(normalized_ip, username, false);

      /* Check if account should be locked after this failed attempt */
      auth_user_t updated_user;
      if (auth_db_get_user(username, &updated_user) == AUTH_DB_SUCCESS) {
         if (updated_user.failed_attempts >= AUTH_MAX_LOGIN_ATTEMPTS) {
            time_t lockout_until = time(NULL) + AUTH_LOCKOUT_DURATION_SEC;
            auth_db_set_lockout(username, lockout_until);
            auth_db_log_event("ACCOUNT_LOCKED", username, client_ip,
                              "Too many failed login attempts");
            OLOG_WARNING("WebUI: Account locked due to %d failed attempts: %s",
                         updated_user.failed_attempts, username);
         }
      }

      OLOG_WARNING("WebUI: Login failed - wrong password: %s from %s", username, client_ip);
      *refusal_out = k_invalid_credentials;
      return HTTP_STATUS_UNAUTHORIZED;
   }

   /* Generate session token */
   if (auth_generate_token(token_out) != AUTH_CRYPTO_SUCCESS) {
      OLOG_ERROR("WebUI: Failed to generate session token");
      *refusal_out = "{\"success\":false,\"error\":\"Server error\"}";
      return HTTP_STATUS_INTERNAL_SERVER_ERROR;
   }

   /* Create session in database */
   if (auth_db_create_session(user->id, token_out, client_ip, user_agent) != AUTH_DB_SUCCESS) {
      OLOG_ERROR("WebUI: Failed to create session for user: %s", username);
      auth_secure_zero(token_out, AUTH_TOKEN_LEN);
      *refusal_out = "{\"success\":false,\"error\":\"Server error\"}";
      return HTTP_STATUS_INTERNAL_SERVER_ERROR;
   }

   return HTTP_STATUS_OK;
}
