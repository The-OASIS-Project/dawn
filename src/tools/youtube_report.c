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
 * YouTube tool helpers with no I/O (see youtube_report.h).
 */

#include "tools/youtube_report.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dawn_error.h"

/* Largest number in one ISO 8601 duration field (a sanity bound on input) */
#define YT_DURATION_FIELD_MAX 100000

/* =============================================================================
 * Civil dates (proleptic Gregorian, days since 1970-01-01)
 *
 * days_from_civil / civil_from_days are Howard Hinnant's algorithms ("chrono-
 * compatible low-level date algorithms"): 400-year eras of 146097 days, March-
 * based years so the leap day falls last, 719468 = days from 0000-03-01 to
 * 1970-01-01.
 * ============================================================================= */

static long days_from_civil(int y, int m, int d) {
   y -= m <= 2;
   long era = (y >= 0 ? y : y - 399) / 400;
   long yoe = y - era * 400;
   long doy = (153L * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
   long doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
   return era * 146097 + doe - 719468;
}

static void civil_from_days(long z, int *y, int *m, int *d) {
   z += 719468;
   long era = (z >= 0 ? z : z - 146096) / 146097;
   long doe = z - era * 146097;
   long yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
   long doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
   long mp = (5 * doy + 2) / 153;
   *d = (int)(doy - (153 * mp + 2) / 5 + 1);
   *m = (int)(mp < 10 ? mp + 3 : mp - 9);
   *y = (int)(yoe + era * 400 + (*m <= 2));
}

/* Day number of the n-th Sunday of a month (n >= 1). 1970-01-01 was a Thursday. */
static long nth_sunday(int y, int m, int n) {
   long first = days_from_civil(y, m, 1);
   long wd = ((first % 7) + 11) % 7; /* 0 = Sunday */
   return first + (7 - wd) % 7 + 7L * (n - 1);
}

static int parse_ymd(const char *s, long *days) {
   int y, m, d;
   char tail;
   if (!s || sscanf(s, "%4d-%2d-%2d%c", &y, &m, &d, &tail) != 3 || m < 1 || m > 12 || d < 1 ||
       d > 31) {
      return FAILURE;
   }
   *days = days_from_civil(y, m, d);
   /* A day the month doesn't have (2026-11-31, 2026-02-29) is refused, not
    * rolled into the next month */
   int ry, rm, rd;
   civil_from_days(*days, &ry, &rm, &rd);
   if (ry != y || rm != m || rd != d) {
      return FAILURE;
   }
   return SUCCESS;
}

static void format_days(long days, char out[YT_DATE_LEN]) {
   int y, m, d;
   civil_from_days(days, &y, &m, &d);
   /* Unsigned and bounded so the compiler can see it fits YT_DATE_LEN */
   snprintf(out, YT_DATE_LEN, "%04u-%02u-%02u", (unsigned)y % 10000u, (unsigned)m % 100u,
            (unsigned)d % 100u);
}

int yt_pacific_hours_behind(time_t utc) {
   long day = (long)(utc / YT_SECONDS_PER_DAY);
   int y, m, d;
   civil_from_days(day, &y, &m, &d);
   /* US daylight time: 2:00 local on the second Sunday of March (10:00 UTC)
    * to 2:00 local on the first Sunday of November (09:00 UTC). */
   long start = nth_sunday(y, 3, 2) * YT_SECONDS_PER_DAY + 10 * YT_SECONDS_PER_HOUR;
   long end = nth_sunday(y, 11, 1) * YT_SECONDS_PER_DAY + 9 * YT_SECONDS_PER_HOUR;
   return ((long)utc >= start && (long)utc < end) ? 7 : 8;
}

void yt_pacific_date(time_t utc, int add_days, char out[YT_DATE_LEN]) {
   time_t local = utc - (time_t)yt_pacific_hours_behind(utc) * YT_SECONDS_PER_HOUR;
   long day = (long)(local / YT_SECONDS_PER_DAY) - (local % YT_SECONDS_PER_DAY < 0 ? 1 : 0);
   format_days(day + add_days, out);
}

int yt_date_add(const char *ymd, int days, char out[YT_DATE_LEN]) {
   long d;
   if (parse_ymd(ymd, &d) != SUCCESS) {
      return FAILURE;
   }
   format_days(d + days, out);
   return SUCCESS;
}

int yt_date_diff(const char *from, const char *to, int *days_out) {
   long a, b;
   if (!days_out || parse_ymd(from, &a) != SUCCESS || parse_ymd(to, &b) != SUCCESS) {
      return FAILURE;
   }
   *days_out = (int)(b - a);
   return SUCCESS;
}

int yt_parse_rfc3339(const char *s, time_t *out) {
   int y, mo, d, h, mi, sec;
   if (!s || !out || sscanf(s, "%4d-%2d-%2dT%2d:%2d:%2d", &y, &mo, &d, &h, &mi, &sec) != 6) {
      return FAILURE;
   }
   if (mo < 1 || mo > 12 || d < 1 || d > 31 || h > 23 || mi > 59 || sec > 60) {
      return FAILURE;
   }
   *out = (time_t)(days_from_civil(y, mo, d) * (long)YT_SECONDS_PER_DAY +
                   h * (long)YT_SECONDS_PER_HOUR + mi * (long)YT_SECONDS_PER_MINUTE + sec);
   return SUCCESS;
}

int yt_parse_duration(const char *iso, int *seconds_out) {
   if (!iso || !seconds_out || iso[0] != 'P') {
      return FAILURE;
   }
   long total = 0;
   bool in_time = false;
   bool any = false;
   const char *p = iso + 1;
   while (*p) {
      if (*p == 'T') {
         in_time = true;
         p++;
         continue;
      }
      if (!isdigit((unsigned char)*p)) {
         return FAILURE;
      }
      char *end = NULL;
      long n = strtol(p, &end, 10);
      if (!end || !*end || n > YT_DURATION_FIELD_MAX) {
         return FAILURE;
      }
      switch (*end) {
         case 'W':
            total += n * 7 * YT_SECONDS_PER_DAY;
            break;
         case 'D':
            total += n * YT_SECONDS_PER_DAY;
            break;
         case 'H':
            total += n * YT_SECONDS_PER_HOUR;
            break;
         case 'M':
            total += in_time ? n * YT_SECONDS_PER_MINUTE : n * 30 * YT_SECONDS_PER_DAY;
            break;
         case 'S':
            total += n;
            break;
         default:
            return FAILURE;
      }
      any = true;
      p = end + 1;
   }
   if (!any || total > 0x7fffffffL) {
      return FAILURE;
   }
   *seconds_out = (int)total;
   return SUCCESS;
}

/* =============================================================================
 * References
 * ============================================================================= */

static bool is_id_char(char c) {
   return isalnum((unsigned char)c) || c == '-' || c == '_';
}

/* Copy an 11-character ID starting at @p p when it is one. */
static bool take_video_id(const char *p, char out[YT_VIDEO_ID_LEN + 1]) {
   for (int i = 0; i < YT_VIDEO_ID_LEN; i++) {
      if (!is_id_char(p[i])) {
         return false;
      }
   }
   if (is_id_char(p[YT_VIDEO_ID_LEN])) {
      return false;
   }
   memcpy(out, p, YT_VIDEO_ID_LEN);
   out[YT_VIDEO_ID_LEN] = '\0';
   return true;
}

bool yt_extract_video_id(const char *in, char out[YT_VIDEO_ID_LEN + 1]) {
   if (!in || !out) {
      return false;
   }
   while (isspace((unsigned char)*in)) {
      in++;
   }
   if (!strstr(in, "youtu")) {
      return take_video_id(in, out);
   }
   static const char *const markers[] = { "v=", "youtu.be/", "/shorts/", "/live/", "/embed/" };
   for (size_t i = 0; i < sizeof(markers) / sizeof(markers[0]); i++) {
      const char *m = strstr(in, markers[i]);
      if (m && take_video_id(m + strlen(markers[i]), out)) {
         return true;
      }
   }
   return false;
}

static bool is_channel_id(const char *s, size_t len) {
   if (len != 24 || strncmp(s, "UC", 2) != 0) {
      return false;
   }
   for (size_t i = 2; i < len; i++) {
      if (!is_id_char(s[i])) {
         return false;
      }
   }
   return true;
}

/* Length of a handle/ID token: up to '/', '?', '#' or whitespace. */
static size_t token_len(const char *s) {
   size_t n = 0;
   while (s[n] && s[n] != '/' && s[n] != '?' && s[n] != '#' && !isspace((unsigned char)s[n])) {
      n++;
   }
   return n;
}

static int hex_value(char c) {
   if (c >= '0' && c <= '9') {
      return c - '0';
   }
   if (c >= 'a' && c <= 'f') {
      return c - 'a' + 10;
   }
   if (c >= 'A' && c <= 'F') {
      return c - 'A' + 10;
   }
   return -1;
}

/* A handle copied from a URL may be percent-encoded (@caf%C3%A9): decoded
 * once here, since the lookup encodes it again.  A stray % is kept. */
static void percent_decode(char *s) {
   char *w = s;
   for (const char *r = s; *r; r++) {
      int hi, lo;
      if (r[0] == '%' && (hi = hex_value(r[1])) >= 0 && (lo = hex_value(r[2])) >= 0 && (hi || lo)) {
         *w++ = (char)(hi * 16 + lo);
         r += 2;
      } else {
         *w++ = *r;
      }
   }
   *w = '\0';
}

int yt_channel_ref(const char *in, yt_channel_ref_kind_t *kind, char *out, size_t out_len) {
   if (!in || !kind || !out || out_len == 0) {
      return FAILURE;
   }
   while (isspace((unsigned char)*in)) {
      in++;
   }
   size_t len = strlen(in);
   while (len > 0 && isspace((unsigned char)in[len - 1])) {
      len--;
   }
   if (len == 0) {
      return FAILURE;
   }

   const char *ch = strstr(in, "/channel/");
   const char *at = strstr(in, "youtube.com/@");
   if (ch && is_channel_id(ch + 9, token_len(ch + 9))) {
      *kind = YT_CHANNEL_REF_ID;
      snprintf(out, out_len, "%.*s", 24, ch + 9);
   } else if (at) {
      /* Decoded whole, then refused if it doesn't fit: a cut handle could
       * name another channel */
      size_t tlen = token_len(at + 12);
      char *tmp = malloc(tlen + 1);
      if (!tmp) {
         return FAILURE;
      }
      memcpy(tmp, at + 12, tlen);
      tmp[tlen] = '\0';
      percent_decode(tmp);
      if (strlen(tmp) >= out_len) {
         free(tmp);
         return FAILURE;
      }
      *kind = YT_CHANNEL_REF_HANDLE;
      snprintf(out, out_len, "%s", tmp);
      free(tmp);
   } else if (is_channel_id(in, len)) {
      *kind = YT_CHANNEL_REF_ID;
      snprintf(out, out_len, "%.*s", (int)len, in);
   } else if (in[0] == '@' && token_len(in) == len) {
      *kind = YT_CHANNEL_REF_HANDLE;
      snprintf(out, out_len, "%.*s", (int)len, in);
   } else {
      *kind = YT_CHANNEL_REF_NAME;
      snprintf(out, out_len, "%.*s", (int)len, in);
   }
   return SUCCESS;
}

/* =============================================================================
 * Content type
 * ============================================================================= */

/* True when @p t is @p name ignoring case and underscores (the API's
 * documented SHORTS / VIDEO_ON_DEMAND and a camelCase videoOnDemand alike). */
static bool type_is(const char *t, const char *name) {
   while (*t || *name) {
      if (*t == '_') {
         t++;
         continue;
      }
      if (*name == '_') {
         name++;
         continue;
      }
      if (tolower((unsigned char)*t) != tolower((unsigned char)*name)) {
         return false;
      }
      t++;
      name++;
   }
   return true;
}

const char *yt_content_type_label(const char *t) {
   if (!t) {
      return "unknown";
   }
   if (type_is(t, "SHORTS")) {
      return "short";
   }
   if (type_is(t, "VIDEO_ON_DEMAND")) {
      return "long";
   }
   if (type_is(t, "LIVE_STREAM")) {
      return "live";
   }
   if (type_is(t, "STORY")) {
      return "story";
   }
   return "unknown";
}

bool yt_content_type_unspecified(const char *t) {
   return t && (type_is(t, "UNSPECIFIED") || type_is(t, "creatorContentTypeUnspecified"));
}

const char *yt_guess_content_type(int duration_s, bool was_live) {
   if (was_live) {
      return "live";
   }
   if (duration_s > 0 && duration_s <= YT_SHORT_MAX_SECONDS) {
      return "short?";
   }
   return "long";
}

/* =============================================================================
 * Analytics result tables
 * ============================================================================= */

bool yt_report_col(json_object *result, const char *name, int *idx) {
   json_object *headers = NULL;
   if (!result || !name || !idx || !json_object_object_get_ex(result, "columnHeaders", &headers)) {
      return false;
   }
   size_t n = json_object_array_length(headers);
   for (size_t i = 0; i < n; i++) {
      json_object *h = json_object_array_get_idx(headers, i);
      json_object *jn = NULL;
      if (json_object_object_get_ex(h, "name", &jn) &&
          strcmp(json_object_get_string(jn), name) == 0) {
         *idx = (int)i;
         return true;
      }
   }
   return false;
}

json_object *yt_report_rows(json_object *result) {
   json_object *rows = NULL;
   if (!result || !json_object_object_get_ex(result, "rows", &rows) ||
       !json_object_is_type(rows, json_type_array)) {
      return NULL;
   }
   return rows;
}

double yt_row_num(json_object *row, int idx) {
   json_object *cell = row ? json_object_array_get_idx(row, (size_t)idx) : NULL;
   if (!cell) {
      return 0.0;
   }
   if (json_object_is_type(cell, json_type_int) || json_object_is_type(cell, json_type_double)) {
      return json_object_get_double(cell);
   }
   return 0.0;
}

const char *yt_row_str(json_object *row, int idx) {
   json_object *cell = row ? json_object_array_get_idx(row, (size_t)idx) : NULL;
   const char *s = cell ? json_object_get_string(cell) : NULL;
   return s ? s : "";
}

/* =============================================================================
 * Statistics and formatting
 * ============================================================================= */

static int cmp_double(const void *a, const void *b) {
   double x = *(const double *)a, y = *(const double *)b;
   return (x > y) - (x < y);
}

double yt_median(double *v, int n) {
   if (!v || n <= 0) {
      return 0.0;
   }
   qsort(v, (size_t)n, sizeof(double), cmp_double);
   return (n % 2) ? v[n / 2] : (v[n / 2 - 1] + v[n / 2]) / 2.0;
}

void yt_fmt_count(double n, char *out, size_t out_len) {
   double a = n < 0 ? -n : n;
   if (a >= 1e6) {
      snprintf(out, out_len, "%.1fM", n / 1e6);
   } else if (a >= 1e4) {
      snprintf(out, out_len, "%.1fK", n / 1e3);
   } else {
      snprintf(out, out_len, "%.0f", n);
   }
}

void yt_fmt_duration(int s, char *out, size_t out_len) {
   if (s < 0) {
      s = 0;
   }
   const int hours = s / YT_SECONDS_PER_HOUR;
   const int minutes = (s % YT_SECONDS_PER_HOUR) / YT_SECONDS_PER_MINUTE;
   const int seconds = s % YT_SECONDS_PER_MINUTE;
   if (hours > 0) {
      snprintf(out, out_len, "%d:%02d:%02d", hours, minutes, seconds);
   } else {
      snprintf(out, out_len, "%d:%02d", minutes, seconds);
   }
}

/* =============================================================================
 * Reporting API CSVs
 * ============================================================================= */

#define CSV_MAX_COLS 32

/* Split one CSV line (no embedded newlines) into fields in place. Quoted fields
 * lose their quotes; "" inside quotes becomes ". Returns the field count. */
static int csv_split(char *line, char *fields[], int max) {
   int n = 0;
   char *p = line;
   while (n < max) {
      char *w = p;
      fields[n++] = p;
      if (*p == '"') {
         p++;
         while (*p) {
            if (*p == '"' && p[1] == '"') {
               *w++ = '"';
               p += 2;
            } else if (*p == '"') {
               p++;
               break;
            } else {
               *w++ = *p++;
            }
         }
         while (*p && *p != ',') {
            p++;
         }
      } else {
         while (*p && *p != ',') {
            *w++ = *p++;
         }
      }
      bool more = (*p == ',');
      *w = '\0';
      if (!more) {
         break;
      }
      p++;
   }
   return n;
}

static int find_col(char *fields[], int n, const char *name) {
   for (int i = 0; i < n; i++) {
      if (strcmp(fields[i], name) == 0) {
         return i;
      }
   }
   return CSV_MAX_COLS; /* absent */
}

static yt_reach_row_t *reach_row(yt_reach_table_t *t, const char *video_id) {
   for (int i = 0; i < t->count; i++) {
      if (strcmp(t->rows[i].video_id, video_id) == 0) {
         return &t->rows[i];
      }
   }
   if (t->count >= YT_REACH_MAX_VIDEOS) {
      return NULL;
   }
   yt_reach_row_t *r = &t->rows[t->count++];
   memset(r, 0, sizeof(*r));
   snprintf(r->video_id, sizeof(r->video_id), "%s", video_id);
   return r;
}

int yt_reach_accumulate(const char *csv, const char *only_video, yt_reach_table_t *t) {
   if (!csv || !t) {
      return FAILURE;
   }
   char *copy = strdup(csv);
   if (!copy) {
      return FAILURE;
   }
   char *save = NULL;
   char *line = strtok_r(copy, "\r\n", &save);
   char *fields[CSV_MAX_COLS];
   int nf = line ? csv_split(line, fields, CSV_MAX_COLS) : 0;
   int c_vid = find_col(fields, nf, "video_id");
   int c_imp = find_col(fields, nf, "video_thumbnail_impressions");
   int c_ctr = find_col(fields, nf, "video_thumbnail_impressions_ctr");
   int c_esi = find_col(fields, nf, "end_screen_element_impressions");
   int c_esc = find_col(fields, nf, "end_screen_element_clicks");
   bool reach = c_imp < CSV_MAX_COLS && c_ctr < CSV_MAX_COLS;
   bool ends = c_esi < CSV_MAX_COLS && c_esc < CSV_MAX_COLS;
   if (c_vid >= CSV_MAX_COLS || (!reach && !ends)) {
      free(copy);
      return FAILURE;
   }

   while ((line = strtok_r(NULL, "\r\n", &save)) != NULL) {
      int n = csv_split(line, fields, CSV_MAX_COLS);
      if (c_vid >= n) {
         continue;
      }
      double imp = 0, ctr = 0, esi = 0, esc = 0;
      bool has_reach = reach && c_imp < n && c_ctr < n;
      bool has_ends = ends && c_esi < n && c_esc < n;
      if (has_reach) {
         imp = atof(fields[c_imp]);
         ctr = atof(fields[c_ctr]);
         /* The unit is decided over every row, so one video's low CTRs can't
          * pass for a ratio */
         if (ctr > t->ctr_max) {
            t->ctr_max = ctr;
         }
      }
      if (has_ends) {
         esi = atof(fields[c_esi]);
         esc = atof(fields[c_esc]);
      }
      if (only_video && only_video[0] && strcmp(fields[c_vid], only_video) != 0) {
         continue;
      }
      /* Totals count every row; only the per-video breakdown is capped */
      t->total.impressions += imp;
      t->total.ctr_weighted += imp * ctr;
      t->total.es_impressions += esi;
      t->total.es_clicks += esc;
      yt_reach_row_t *r = reach_row(t, fields[c_vid]);
      if (!r) {
         continue;
      }
      r->impressions += imp;
      r->ctr_weighted += imp * ctr;
      r->es_impressions += esi;
      r->es_clicks += esc;
   }
   t->days++;
   free(copy);
   return SUCCESS;
}

double yt_reach_ctr(const yt_reach_table_t *t, const yt_reach_row_t *r) {
   if (!t || !r || r->impressions <= 0) {
      return 0.0;
   }
   double ctr = r->ctr_weighted / r->impressions;
   return t->ctr_max > 1.0 ? ctr / 100.0 : ctr;
}
