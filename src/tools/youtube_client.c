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
 * YouTube HTTP client (see youtube_client.h). Never logs a URL (an API key
 * rides in it), a token or a response body.
 */

#include "tools/youtube_client.h"

#include <ctype.h>
#include <curl/curl.h>
#include <pthread.h>
#include <sodium.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "config/dawn_config.h"
#include "core/curl_buffer.h"
#include "logging.h"

#define YT_MAX_RESPONSE (8 * 1024 * 1024)
#define YT_HTTP_TIMEOUT 30L

/* =============================================================================
 * Response cache: a few dozen recent bodies, bounded in total bytes. Owner
 * data is keyed by user; API-key data is public and shared.
 * ============================================================================= */

#define YT_CACHE_SLOTS 64
#define YT_CACHE_MAX_ENTRY (1024 * 1024)
#define YT_CACHE_MAX_TOTAL (8 * 1024 * 1024)

typedef struct {
   char *key;
   char *body;
   size_t size;
   time_t expires;
   time_t stored;
} yt_cache_entry_t;

static yt_cache_entry_t s_cache[YT_CACHE_SLOTS];
static size_t s_cache_bytes;
static pthread_mutex_t s_cache_mutex = PTHREAD_MUTEX_INITIALIZER;

static void cache_drop(yt_cache_entry_t *e) {
   s_cache_bytes -= e->size;
   free(e->key);
   free(e->body);
   memset(e, 0, sizeof(*e));
}

void yt_cache_forget_user(int user_id) {
   char prefix[24];
   int n = snprintf(prefix, sizeof(prefix), "%d|", user_id);
   if (user_id <= 0 || n <= 0 || (size_t)n >= sizeof(prefix)) {
      return;
   }
   pthread_mutex_lock(&s_cache_mutex);
   for (int i = 0; i < YT_CACHE_SLOTS; i++) {
      if (s_cache[i].key && strncmp(s_cache[i].key, prefix, (size_t)n) == 0) {
         cache_drop(&s_cache[i]);
      }
   }
   pthread_mutex_unlock(&s_cache_mutex);
}

static char *cache_key(const yt_auth_t *a, const char *url) {
   size_t n = strlen(url) + 32;
   char *k = malloc(n);
   if (k) {
      snprintf(k, n, "%d|%s", a->owner ? a->user_id : 0, url);
   }
   return k;
}

/* A copy of the cached body for @p key, or NULL. */
static char *cache_get(const char *key) {
   char *out = NULL;
   time_t now = time(NULL);
   pthread_mutex_lock(&s_cache_mutex);
   for (int i = 0; i < YT_CACHE_SLOTS; i++) {
      yt_cache_entry_t *e = &s_cache[i];
      if (e->key && e->expires <= now) {
         cache_drop(e);
      } else if (e->key && strcmp(e->key, key) == 0) {
         out = strdup(e->body);
      }
   }
   pthread_mutex_unlock(&s_cache_mutex);
   return out;
}

static void cache_put(const char *key, const char *body, size_t size, int ttl_s) {
   if (ttl_s <= 0 || size > YT_CACHE_MAX_ENTRY) {
      return;
   }
   char *k = strdup(key);
   char *b = malloc(size + 1);
   if (!k || !b) {
      free(k);
      free(b);
      return;
   }
   memcpy(b, body, size);
   b[size] = '\0';

   pthread_mutex_lock(&s_cache_mutex);
   for (int i = 0; i < YT_CACHE_SLOTS; i++) {
      if (s_cache[i].key && strcmp(s_cache[i].key, key) == 0) {
         cache_drop(&s_cache[i]);
      }
   }
   /* Evict the oldest until there is a free slot and room. */
   for (;;) {
      int free_slot = -1, oldest = -1;
      for (int i = 0; i < YT_CACHE_SLOTS; i++) {
         if (!s_cache[i].key) {
            free_slot = free_slot < 0 ? i : free_slot;
         } else if (oldest < 0 || s_cache[i].stored < s_cache[oldest].stored) {
            oldest = i;
         }
      }
      if (free_slot >= 0 && s_cache_bytes + size <= YT_CACHE_MAX_TOTAL) {
         time_t now = time(NULL);
         s_cache[free_slot] = (yt_cache_entry_t){ k, b, size, now + ttl_s, now };
         s_cache_bytes += size;
         break;
      }
      if (oldest < 0) {
         free(k);
         free(b);
         break;
      }
      cache_drop(&s_cache[oldest]);
   }
   pthread_mutex_unlock(&s_cache_mutex);
}

/* An answer's key: "answer:" can't begin a URL, so it never meets a response. */
static char *answer_key(const yt_auth_t *a, const char *name) {
   size_t n = strlen(name) + sizeof("answer:");
   char *tagged = malloc(n);
   if (!tagged) {
      return NULL;
   }
   snprintf(tagged, n, "answer:%s", name);
   char *k = cache_key(a, tagged);
   free(tagged);
   return k;
}

char *yt_answer_get(const yt_auth_t *a, const char *name) {
   char *k = a && name ? answer_key(a, name) : NULL;
   char *hit = k ? cache_get(k) : NULL;
   free(k);
   return hit;
}

void yt_answer_put(const yt_auth_t *a, const char *name, const char *text, int ttl_s) {
   char *k = a && name && text ? answer_key(a, name) : NULL;
   if (k) {
      cache_put(k, text, strlen(text), ttl_s);
   }
   free(k);
}

/* =============================================================================
 * Credentials
 * ============================================================================= */

void yt_auth_clear(yt_auth_t *a) {
   if (a) {
      sodium_memzero(a, sizeof(*a));
   }
}

yt_rc_t yt_auth_owner(int user_id, yt_auth_t *a) {
   memset(a, 0, sizeof(*a));
   a->user_id = user_id;
   a->owner = true;
   oauth_provider_config_t provider;
   /* Unconfigured is a supported setup (API key only): no error log for it. */
   if (!g_secrets.google_client_id[0] || oauth_build_youtube_provider(&provider) != 0) {
      return YT_NOT_LINKED;
   }
   yt_rc_t rc = YT_OK;
   if (!oauth_has_tokens(user_id, provider.provider, YOUTUBE_ACCOUNT_KEY)) {
      rc = YT_NOT_LINKED;
   } else if (oauth_get_access_token(&provider, user_id, YOUTUBE_ACCOUNT_KEY, a->bearer,
                                     sizeof(a->bearer)) != 0) {
      rc = YT_AUTH;
   }
   sodium_memzero(&provider, sizeof(provider));
   return rc;
}

yt_rc_t yt_auth_public(int user_id, yt_auth_t *a) {
   if (g_secrets.youtube_api_key[0]) {
      memset(a, 0, sizeof(*a));
      a->user_id = user_id;
      /* Trimmed: a pasted key with a space or newline would make every URL bad */
      const char *k = g_secrets.youtube_api_key;
      while (isspace((unsigned char)*k)) {
         k++;
      }
      size_t klen = strlen(k);
      while (klen > 0 && isspace((unsigned char)k[klen - 1])) {
         klen--;
      }
      snprintf(a->api_key, sizeof(a->api_key), "%.*s", (int)klen, k);
      return YT_OK;
   }
   return yt_auth_owner(user_id, a);
}

/* =============================================================================
 * HTTP
 * ============================================================================= */

/* Google's error body: {"error":{"code":403,"message":"...","errors":[{"reason":"..."}]}} */
/* @p url names the endpoint in the log: its path only, never the query (the
 * API key rides there) */
static yt_rc_t decode_error(long http,
                            const char *url,
                            const char *body,
                            char *err,
                            size_t err_len) {
   char reason[64] = "";
   char message[256] = "";
   json_object *root = body ? json_tokener_parse(body) : NULL;
   json_object *e = NULL, *m = NULL, *list = NULL;
   if (root && json_object_object_get_ex(root, "error", &e) &&
       json_object_is_type(e, json_type_object)) {
      if (json_object_object_get_ex(e, "message", &m)) {
         snprintf(message, sizeof(message), "%s", json_object_get_string(m));
      }
      if (json_object_object_get_ex(e, "errors", &list) && json_object_array_length(list) > 0) {
         json_object *r = NULL;
         if (json_object_object_get_ex(json_object_array_get_idx(list, 0), "reason", &r)) {
            snprintf(reason, sizeof(reason), "%s", json_object_get_string(r));
         }
      }
   }
   if (root) {
      json_object_put(root);
   }
   if (err && err_len) {
      snprintf(err, err_len, "HTTP %ld%s%s", http, message[0] ? ": " : "", message);
   }
   const char *path = strstr(url, "googleapis.com");
   path = path ? path + strlen("googleapis.com") : url;
   size_t path_len = strcspn(path, "?");
   /* Google's own message says what it refused (a dimension, a report type):
    * logged, since many callers here don't pass it on */
   OLOG_WARNING("youtube: HTTP %ld%s%s on %.*s%s%s", http, reason[0] ? " " : "", reason,
                (int)path_len, path, message[0] ? ": " : "", message);

   if (http == 401) {
      return YT_AUTH;
   }
   if (http == 429 || strstr(reason, "quota") || strstr(reason, "Limit")) {
      return YT_QUOTA;
   }
   if (http == 403) {
      return YT_FORBIDDEN;
   }
   if (http == 404) {
      return YT_NOT_FOUND;
   }
   if (http == 400) {
      return YT_BAD_REQUEST;
   }
   return YT_HTTP;
}

/* One curl handle per thread, reused (after a reset) across requests so a
 * multi-call action keeps its TLS connection to Google instead of opening a
 * new one per call; freed when the thread exits. */
static pthread_key_t s_curl_key;
static pthread_once_t s_curl_once = PTHREAD_ONCE_INIT;

static void curl_key_free(void *handle) {
   curl_easy_cleanup((CURL *)handle);
}

static void curl_key_make(void) {
   pthread_key_create(&s_curl_key, curl_key_free);
}

static CURL *thread_curl(void) {
   pthread_once(&s_curl_once, curl_key_make);
   CURL *curl = pthread_getspecific(s_curl_key);
   if (curl) {
      curl_easy_reset(curl); /* options cleared; open connections kept */
      return curl;
   }
   curl = curl_easy_init();
   if (curl && pthread_setspecific(s_curl_key, curl) != 0) {
      curl_easy_cleanup(curl);
      curl = NULL;
   }
   return curl;
}

/* One request. @p body NULL = GET. On YT_OK *out_body is the malloc'd body. */
static yt_rc_t perform(const yt_auth_t *a,
                       const char *url,
                       const char *body,
                       char **out_body,
                       size_t *out_size,
                       char *err,
                       size_t err_len) {
   *out_body = NULL;
   size_t ulen = strlen(url) + sizeof(a->api_key) + 8;
   char *full = malloc(ulen);
   CURL *curl = thread_curl();
   if (!full || !curl) {
      free(full);
      return YT_ERR;
   }
   struct curl_slist *headers = NULL;
   char auth_header[OAUTH_TOKEN_BUF_SIZE + 32];
   auth_header[0] = '\0';
   if (a->owner) {
      snprintf(full, ulen, "%s", url);
      snprintf(auth_header, sizeof(auth_header), "Authorization: Bearer %s", a->bearer);
      headers = curl_slist_append(headers, auth_header);
   } else {
      snprintf(full, ulen, "%s%ckey=%s", url, strchr(url, '?') ? '&' : '?', a->api_key);
   }
   headers = curl_slist_append(headers, "Accept: application/json");
   if (body) {
      headers = curl_slist_append(headers, "Content-Type: application/json");
      curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body);
   }

   curl_buffer_t resp;
   curl_buffer_init_with_max(&resp, YT_MAX_RESPONSE);
   curl_easy_setopt(curl, CURLOPT_URL, full);
   curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
   curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_buffer_write_callback);
   curl_easy_setopt(curl, CURLOPT_WRITEDATA, &resp);
   curl_easy_setopt(curl, CURLOPT_TIMEOUT, YT_HTTP_TIMEOUT);
   curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
   curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, ""); /* report downloads may be gzip */
   curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
   curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
   DAWN_CURL_SET_PROTOCOLS(curl, "https");

   CURLcode cres = curl_easy_perform(curl);
   long http = 0;
   curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http);
   curl_slist_free_all(headers);
   sodium_memzero(auth_header, sizeof(auth_header));
   sodium_memzero(full, ulen);
   free(full);

   yt_rc_t rc = YT_OK;
   if (cres != CURLE_OK) {
      OLOG_ERROR("youtube: request failed (curl %d)", cres);
      if (err && err_len) {
         snprintf(err, err_len, "network error (%s)", curl_easy_strerror(cres));
      }
      rc = YT_HTTP;
   } else if (http != 200) {
      rc = decode_error(http, url, resp.data, err, err_len);
   } else if (resp.truncated || !resp.data) {
      if (err && err_len) {
         snprintf(err, err_len, "%s", resp.truncated ? "response too large" : "empty response");
      }
      rc = YT_HTTP;
   }
   if (rc == YT_OK) {
      *out_body = resp.data;
      *out_size = resp.size;
   } else {
      curl_buffer_free(&resp);
   }
   return rc;
}

yt_rc_t yt_get_text(const yt_auth_t *a,
                    const char *url,
                    int ttl_s,
                    char **out,
                    char *err,
                    size_t err_len) {
   if (!a || !url || !out) {
      return YT_ERR;
   }
   *out = NULL;
   char *key = cache_key(a, url);
   if (!key) {
      return YT_ERR;
   }
   char *hit = ttl_s > 0 ? cache_get(key) : NULL;
   if (hit) {
      free(key);
      *out = hit;
      return YT_OK;
   }
   size_t size = 0;
   yt_rc_t rc = perform(a, url, NULL, out, &size, err, err_len);
   if (rc == YT_OK) {
      cache_put(key, *out, size, ttl_s);
   }
   free(key);
   return rc;
}

static yt_rc_t parse_body(char *body, json_object **out, char *err, size_t err_len) {
   *out = json_tokener_parse(body);
   free(body);
   if (!*out) {
      if (err && err_len) {
         snprintf(err, err_len, "unreadable response");
      }
      return YT_ERR;
   }
   return YT_OK;
}

yt_rc_t yt_get_json(const yt_auth_t *a,
                    const char *url,
                    int ttl_s,
                    json_object **out,
                    char *err,
                    size_t err_len) {
   if (!out) {
      return YT_ERR;
   }
   *out = NULL;
   char *body = NULL;
   yt_rc_t rc = yt_get_text(a, url, ttl_s, &body, err, err_len);
   return rc == YT_OK ? parse_body(body, out, err, err_len) : rc;
}

yt_rc_t yt_post_json(const yt_auth_t *a,
                     const char *url,
                     const char *body,
                     json_object **out,
                     char *err,
                     size_t err_len) {
   if (!a || !url || !body || !out) {
      return YT_ERR;
   }
   *out = NULL;
   char *resp = NULL;
   size_t size = 0;
   yt_rc_t rc = perform(a, url, body, &resp, &size, err, err_len);
   return rc == YT_OK ? parse_body(resp, out, err, err_len) : rc;
}
