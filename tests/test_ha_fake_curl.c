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
 * A fake Home Assistant behind libcurl's easy API, for tests that run the
 * Home Assistant service: a test links this instead of libcurl, and every
 * request the service makes is counted and answered here.
 */

#define CURL_DISABLE_TYPECHECK
#include "test_ha_fake_curl.h"

#include <curl/curl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int ha_fake_states_requests;
int ha_fake_service_requests;
long ha_fake_service_code = 200;
int ha_fake_unreachable;

static const char FAKE_STATES[] = "[{\"entity_id\":\"light.office\",\"state\":\"off\","
                                  "\"attributes\":{\"friendly_name\":\"Office Light\"}}]";

typedef struct {
   char url[512];
   curl_write_callback write_fn;
   void *write_data;
   long code;
} fake_curl_t;

CURL *curl_easy_init(void) {
   return calloc(1, sizeof(fake_curl_t));
}

CURLcode curl_easy_setopt(CURL *curl, CURLoption option, ...) {
   fake_curl_t *f = curl;
   va_list ap;
   va_start(ap, option);
   if (option == CURLOPT_URL)
      snprintf(f->url, sizeof(f->url), "%s", va_arg(ap, const char *));
   else if (option == CURLOPT_WRITEFUNCTION)
      f->write_fn = va_arg(ap, curl_write_callback);
   else if (option == CURLOPT_WRITEDATA)
      f->write_data = va_arg(ap, void *);
   va_end(ap);
   return CURLE_OK;
}

CURLcode curl_easy_perform(CURL *curl) {
   fake_curl_t *f = curl;
   const char *path = f->url + strlen(HA_FAKE_BASE);
   const char *body = "{}";
   if (ha_fake_unreachable) {
      f->code = 0;
      return CURLE_COULDNT_CONNECT;
   }
   f->code = 200;
   if (strcmp(path, "/api/") == 0) {
      body = "{\"message\":\"API running.\",\"version\":\"test\"}";
   } else if (strcmp(path, "/api/states") == 0) {
      ha_fake_states_requests++;
      body = FAKE_STATES;
   } else if (strcmp(path, "/api/template") == 0) {
      body = "[]";
   } else if (strncmp(path, "/api/services/", 14) == 0) {
      ha_fake_service_requests++;
      f->code = ha_fake_service_code;
   }
   if (f->write_fn)
      f->write_fn((char *)body, 1, strlen(body), f->write_data);
   return CURLE_OK;
}

CURLcode curl_easy_getinfo(CURL *curl, CURLINFO info, ...) {
   fake_curl_t *f = curl;
   va_list ap;
   va_start(ap, info);
   if (info == CURLINFO_RESPONSE_CODE)
      *va_arg(ap, long *) = f->code;
   va_end(ap);
   return CURLE_OK;
}

void curl_easy_cleanup(CURL *curl) {
   free(curl);
}

const char *curl_easy_strerror(CURLcode code) {
   (void)code;
   return "fake";
}

static struct curl_slist s_fake_slist;

struct curl_slist *curl_slist_append(struct curl_slist *list, const char *data) {
   (void)list;
   (void)data;
   return &s_fake_slist;
}

void curl_slist_free_all(struct curl_slist *list) {
   (void)list;
}
