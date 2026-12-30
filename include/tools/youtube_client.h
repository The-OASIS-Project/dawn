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
 * YouTube HTTP client: OAuth (the owner's channel) or API key (public data),
 * Google error decoding, and a small in-memory response cache that keeps
 * repeated questions off the Data API's daily quota.
 */

#ifndef YOUTUBE_CLIENT_H
#define YOUTUBE_CLIENT_H

#include <json-c/json.h>
#include <stdbool.h>
#include <stddef.h>

#include "tools/oauth_client.h" /* OAUTH_TOKEN_BUF_SIZE */

/** OAuth storage key for the user's one linked channel. */
#define YOUTUBE_ACCOUNT_KEY "default"

#define YT_DATA_BASE "https://www.googleapis.com/youtube/v3"
#define YT_ANALYTICS_BASE "https://youtubeanalytics.googleapis.com/v2"
#define YT_REPORTING_BASE "https://youtubereporting.googleapis.com/v1"

typedef enum {
   YT_OK = 0,
   YT_ERR = 1,         /**< internal, parse or configuration error */
   YT_NOT_LINKED = 2,  /**< no channel linked / no API key */
   YT_AUTH = 3,        /**< token refresh failed or HTTP 401 */
   YT_HTTP = 4,        /**< transport failure or unexpected status */
   YT_QUOTA = 5,       /**< daily quota or rate limit reached */
   YT_FORBIDDEN = 6,   /**< HTTP 403 for another reason (scope, not monetized, ...) */
   YT_NOT_FOUND = 7,   /**< HTTP 404 */
   YT_BAD_REQUEST = 8, /**< HTTP 400: a query YouTube doesn't support */
} yt_rc_t;

typedef struct {
   int user_id;
   bool owner; /**< bearer is the user's channel token (else api_key) */
   char bearer[OAUTH_TOKEN_BUF_SIZE];
   char api_key[256];
} yt_auth_t;

/** The user's channel token, refreshed as needed. */
yt_rc_t yt_auth_owner(int user_id, yt_auth_t *a);

/** Credentials for public data: the API key when set, else the user's
 *  channel token (youtube.readonly reads any public channel too). */
yt_rc_t yt_auth_public(int user_id, yt_auth_t *a);

/** Scrub credentials. */
void yt_auth_clear(yt_auth_t *a);

/**
 * GET @p url and parse its JSON body. A 200 body is cached for @p ttl_s
 * seconds (0 = no cache) per user. On failure @p err (optional) gets Google's
 * error message. @return YT_OK with *out owned by the caller.
 */
yt_rc_t yt_get_json(const yt_auth_t *a,
                    const char *url,
                    int ttl_s,
                    json_object **out,
                    char *err,
                    size_t err_len);

/** GET @p url as text (a Reporting API download); cached like yt_get_json.
 *  @return YT_OK with *out malloc'd, caller frees. */
yt_rc_t yt_get_text(const yt_auth_t *a,
                    const char *url,
                    int ttl_s,
                    char **out,
                    char *err,
                    size_t err_len);

/** POST a JSON body (not cached). @return YT_OK with *out owned by the caller. */
yt_rc_t yt_post_json(const yt_auth_t *a,
                     const char *url,
                     const char *body,
                     json_object **out,
                     char *err,
                     size_t err_len);

/** A copy of the finished answer cached under @p name for @p a's user, or NULL.
 *  Answers share the response cache, keyed apart from URLs. */
char *yt_answer_get(const yt_auth_t *a, const char *name);

/** Cache @p text as the finished answer @p name for @p ttl_s seconds. */
void yt_answer_put(const yt_auth_t *a, const char *name, const char *text, int ttl_s);

/** Drop @p user_id's cached owner responses (a relink may be another channel). */
void yt_cache_forget_user(int user_id);

#endif /* YOUTUBE_CLIENT_H */
