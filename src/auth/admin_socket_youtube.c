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
 * YouTube channel linking over the admin socket (dawn-admin youtube auth /
 * status / unlink), the same paste-the-redirect flow as Schwab: `auth-url` mints a
 * read-only Google authorize URL, the operator approves in a browser and
 * pastes the redirect URL from the address bar to `auth-complete`, which
 * exchanges and stores the tokens under provider "youtube". The redirect is
 * the Google client's registered /oauth/callback, so nothing new needs
 * registering. Neither the URL nor the code is ever logged.
 */

#define ADMIN_SOCKET_INTERNAL_ALLOWED

#ifdef DAWN_ENABLE_YOUTUBE_TOOL

#include <sodium.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "auth/admin_socket_internal.h"
#include "auth/auth_db.h"
#include "logging.h"
#include "tools/oauth_client.h"
#include "tools/youtube_client.h" /* YOUTUBE_ACCOUNT_KEY, yt_cache_forget_user */

#define SCOPE_DATA "https://www.googleapis.com/auth/youtube.readonly"
#define SCOPE_ANALYTICS "https://www.googleapis.com/auth/yt-analytics.readonly"
#define SCOPE_REVENUE "https://www.googleapis.com/auth/yt-analytics-monetary.readonly"

static const char *const NOT_CONFIGURED =
    "Google OAuth is not configured: set client_id/client_secret in secrets.toml "
    "[secrets.google] (docs/YOUTUBE_SETUP.md).";

/* Validate the required user id (first 4 payload bytes, little-endian). */
static int require_valid_user(int client_fd,
                              const unsigned char *p,
                              uint16_t payload_len,
                              int *user_id_out) {
   if (payload_len < 4) {
      send_text_response(client_fd, ADMIN_RESP_FAILURE, "Invalid payload (need user_id).");
      return 1;
   }
   int user_id = (int)((uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
                       ((uint32_t)p[3] << 24));
   auth_user_identity_t ident;
   if (user_id <= 0) {
      send_text_response(client_fd, ADMIN_RESP_FAILURE, "A valid --user is required.");
      return 1;
   }
   if (auth_db_get_user_identity(user_id, &ident) != AUTH_DB_SUCCESS) {
      send_text_response(client_fd, ADMIN_RESP_NOT_FOUND, "No such user.");
      return 1;
   }
   *user_id_out = user_id;
   return 0;
}

int handle_youtube_auth_url_cmd(int client_fd, const char *payload, uint16_t payload_len) {
   int user_id = 0;
   if (require_valid_user(client_fd, (const unsigned char *)payload, payload_len, &user_id) != 0) {
      return 0;
   }
   oauth_provider_config_t provider;
   if (oauth_build_youtube_provider(&provider) != 0) {
      return send_text_response(client_fd, ADMIN_RESP_FAILURE, NOT_CONFIGURED);
   }
   char url[2048];
   char state[128];
   int rc = oauth_get_auth_url(&provider, user_id, url, sizeof(url), state, sizeof(state));
   sodium_memzero(&provider, sizeof(provider));
   if (rc != 0) {
      return send_text_response(client_fd, ADMIN_RESP_SERVICE_ERROR,
                                "Could not generate the authorization URL (too many pending "
                                "flows? try again in a few minutes).");
   }
   OLOG_INFO("youtube: admin minted an authorize URL for user %d", user_id);
   return send_text_response(client_fd, ADMIN_RESP_SUCCESS, url);
}

/* What the stored grant can read, for the operator. */
static void describe_grant(const oauth_token_set_t *t, char *out, size_t out_len) {
   bool data = oauth_has_scopes(t->scopes, SCOPE_DATA);
   bool analytics = oauth_has_scopes(t->scopes, SCOPE_ANALYTICS);
   bool revenue = oauth_has_scopes(t->scopes, SCOPE_REVENUE);
   if (data && analytics) {
      snprintf(out, out_len, "Read-only channel data and analytics%s.",
               revenue ? ", including revenue"
                       : "; revenue was not granted, so revenue, RPM "
                         "and CPM stay unavailable");
   } else {
      snprintf(out, out_len,
               "Some permissions were left unticked (%s%s); re-run dawn-admin youtube auth and "
               "allow them all.",
               data ? "" : "YouTube data ", analytics ? "" : "YouTube Analytics");
   }
}

int handle_youtube_auth_complete_cmd(int client_fd, const char *payload, uint16_t payload_len) {
   int user_id = 0;
   if (require_valid_user(client_fd, (const unsigned char *)payload, payload_len, &user_id) != 0) {
      return 0;
   }
   if (payload_len < 5) {
      return send_text_response(client_fd, ADMIN_RESP_FAILURE, "Missing the pasted redirect URL.");
   }
   uint16_t url_len = (uint16_t)(payload_len - 4);
   char url[2048];
   if (url_len >= sizeof(url)) {
      return send_text_response(client_fd, ADMIN_RESP_FAILURE, "Redirect URL too long.");
   }
   memcpy(url, payload + 4, url_len);
   url[url_len] = '\0';

   oauth_provider_config_t provider;
   if (oauth_build_youtube_provider(&provider) != 0) {
      sodium_memzero(url, sizeof(url));
      return send_text_response(client_fd, ADMIN_RESP_FAILURE, NOT_CONFIGURED);
   }
   char err[256];
   int rc = oauth_complete_from_redirect(&provider, user_id, url, YOUTUBE_ACCOUNT_KEY, err,
                                         sizeof(err));
   sodium_memzero(url, sizeof(url));
   sodium_memzero(&provider, sizeof(provider));
   if (rc != 0) {
      return send_text_response(client_fd, ADMIN_RESP_FAILURE, err[0] ? err : "Linking failed.");
   }

   oauth_token_set_t tokens;
   char grant[256] = "";
   if (oauth_load_tokens(user_id, "youtube", YOUTUBE_ACCOUNT_KEY, &tokens) == 0) {
      describe_grant(&tokens, grant, sizeof(grant));
      sodium_memzero(&tokens, sizeof(tokens));
   }
   yt_cache_forget_user(user_id); /* a relink may be another channel */
   OLOG_INFO("youtube: linked a channel for user %d", user_id);
   char msg[512];
   snprintf(msg, sizeof(msg), "YouTube channel linked for user %d. %s", user_id, grant);
   return send_text_response(client_fd, ADMIN_RESP_SUCCESS, msg);
}

int handle_youtube_status_cmd(int client_fd, const char *payload, uint16_t payload_len) {
   int user_id = 0;
   if (require_valid_user(client_fd, (const unsigned char *)payload, payload_len, &user_id) != 0) {
      return 0;
   }
   oauth_token_set_t tokens;
   char msg[512];
   if (oauth_load_tokens(user_id, "youtube", YOUTUBE_ACCOUNT_KEY, &tokens) != 0) {
      snprintf(msg, sizeof(msg),
               "No YouTube channel is linked for user %d. Run: dawn-admin youtube auth --user %d",
               user_id, user_id);
      return send_text_response(client_fd, ADMIN_RESP_SUCCESS, msg);
   }
   char grant[256], when[32] = "an unknown date";
   describe_grant(&tokens, grant, sizeof(grant));
   if (tokens.linked_at > 0) {
      time_t t = (time_t)tokens.linked_at;
      struct tm tm;
      gmtime_r(&t, &tm);
      strftime(when, sizeof(when), "%Y-%m-%d", &tm);
   }
   sodium_memzero(&tokens, sizeof(tokens));
   snprintf(msg, sizeof(msg), "YouTube channel linked for user %d on %s. %s", user_id, when, grant);
   return send_text_response(client_fd, ADMIN_RESP_SUCCESS, msg);
}

/* Deletes DAWN's tokens only.  A revoke at Google would end the user's whole
 * grant to the client, Calendar and Email links to the same Google account
 * included, and the YouTube grant carries no email to tell. */
int handle_youtube_unlink_cmd(int client_fd, const char *payload, uint16_t payload_len) {
   int user_id = 0;
   if (require_valid_user(client_fd, (const unsigned char *)payload, payload_len, &user_id) != 0) {
      return 0;
   }
   char msg[512];
   if (!oauth_has_tokens(user_id, "youtube", YOUTUBE_ACCOUNT_KEY)) {
      snprintf(msg, sizeof(msg), "No YouTube channel is linked for user %d.", user_id);
      return send_text_response(client_fd, ADMIN_RESP_SUCCESS, msg);
   }
   if (oauth_delete_tokens(user_id, "youtube", YOUTUBE_ACCOUNT_KEY) != 0) {
      return send_text_response(client_fd, ADMIN_RESP_FAILURE,
                                "Couldn't delete the YouTube tokens; see the DAWN log.");
   }
   yt_cache_forget_user(user_id);
   OLOG_INFO("youtube: channel unlinked for user %d", user_id);
   snprintf(msg, sizeof(msg),
            "YouTube channel unlinked for user %d. Google still lists DAWN under "
            "https://myaccount.google.com/permissions; removing it there also ends any "
            "Calendar or Email link to the same Google account.",
            user_id);
   return send_text_response(client_fd, ADMIN_RESP_SUCCESS, msg);
}

#endif /* DAWN_ENABLE_YOUTUBE_TOOL */
