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
 * YouTube thumbnail impressions, impressions click-through rate and end-screen
 * clicks. The Analytics API has none of these; YouTube serves them only as
 * daily CSV reports from the Reporting API (channel_reach_basic_a1 and
 * channel_end_screens_a2). A reporting job must exist first: the first call
 * schedules one per report type, YouTube posts the first reports about two
 * days later together with the previous 30 days, and keeps reports for 60
 * days (backfilled ones for 30).
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "tools/tool_registry.h"
#include "tools/youtube_internal.h"
#include "tools/youtube_service.h"
#include "utils/string_utils.h"

#define REACH_REPORT "channel_reach_basic_a1"
#define END_SCREEN_REPORT "channel_end_screens_a2"
#define REPORT_HOST YT_REPORTING_BASE "/"
#define MAX_REPORTS 64
#define MAX_PAGES 4
/* How long a complete answer is reused.  YouTube posts each day's report once,
 * at no fixed hour, so a repeat within a few hours re-reads the same files. */
#define REACH_ANSWER_TTL (3 * 3600)

typedef struct {
   char start[32];
   char created[32];
   char url[512];
} report_ref_t;

/* The job ID for @p type, scheduling one when there is none. *created says so. */
static yt_rc_t ensure_job(const yt_auth_t *a,
                          json_object *jobs,
                          const char *type,
                          char *id,
                          size_t id_len,
                          bool *created,
                          char *err,
                          size_t err_len) {
   *created = false;
   json_object *list = NULL;
   if (json_object_object_get_ex(jobs, "jobs", &list)) {
      for (size_t i = 0; i < json_object_array_length(list); i++) {
         json_object *j = json_object_array_get_idx(list, i), *t = NULL, *jid = NULL, *x = NULL;
         time_t expires = 0;
         /* An expired job posts nothing more: skip it, so a new one is made */
         if (json_object_object_get_ex(j, "expireTime", &x) &&
             yt_parse_rfc3339(json_object_get_string(x), &expires) == SUCCESS &&
             expires <= time(NULL)) {
            continue;
         }
         if (json_object_object_get_ex(j, "reportTypeId", &t) &&
             strcmp(json_object_get_string(t), type) == 0 &&
             json_object_object_get_ex(j, "id", &jid)) {
            snprintf(id, id_len, "%s", json_object_get_string(jid));
            return YT_OK;
         }
      }
   }
   char body[160];
   snprintf(body, sizeof(body), "{\"reportTypeId\":\"%s\",\"name\":\"DAWN %s\"}", type, type);
   json_object *job = NULL;
   yt_rc_t rc = yt_post_json(a, YT_REPORTING_BASE "/jobs", body, &job, err, err_len);
   if (rc == YT_OK) {
      json_object *jid = NULL;
      if (json_object_object_get_ex(job, "id", &jid)) {
         snprintf(id, id_len, "%s", json_object_get_string(jid));
      }
      json_object_put(job);
      *created = true;
   }
   return rc;
}

/* Whether YouTube offers report type @p type to this channel (reportTypes
 * lists only what the channel can retrieve; creating a job for anything else
 * is refused with a 404).  An unreadable list counts as offered. */
static bool report_type_offered(const yt_auth_t *a, const char *type) {
   json_object *root = NULL, *list = NULL;
   if (yt_get_json(a, YT_REPORTING_BASE "/reportTypes?pageSize=100", YT_TTL_CLOSED, &root, NULL,
                   0) != YT_OK) {
      return true;
   }
   bool offered = false;
   if (json_object_object_get_ex(root, "reportTypes", &list)) {
      for (size_t i = 0; i < json_object_array_length(list) && !offered; i++) {
         json_object *id = NULL;
         offered = json_object_object_get_ex(json_object_array_get_idx(list, i), "id", &id) &&
                   strcmp(json_object_get_string(id), type) == 0;
      }
   }
   json_object_put(root);
   return offered;
}

/* Reports of a job starting at or after @p since, one per day (the newest
 * version of a day YouTube re-posted).  A later page that fails sets
 * @p list_short: the reports listed are then only some of the posted ones. */
static int list_reports(const yt_auth_t *a,
                        const char *job_id,
                        const char *since,
                        report_ref_t *out,
                        int max,
                        bool *list_short,
                        yt_rc_t *rc,
                        char *err,
                        size_t err_len) {
   int n = 0;
   char token[256] = "";
   for (int page = 0; page < MAX_PAGES; page++) {
      char url[1024], enc_token[512];
      str_url_encode(token, enc_token, sizeof(enc_token));
      snprintf(url, sizeof(url), YT_REPORTING_BASE "/jobs/%s/reports?startTimeAtOrAfter=%s%s%s",
               job_id, since, token[0] ? "&pageToken=" : "", enc_token);
      json_object *root = NULL, *list = NULL, *next = NULL;
      yt_rc_t prc = yt_get_json(a, url, YT_TTL_SHORT, &root, err, err_len);
      if (prc != YT_OK) {
         if (page == 0) {
            *rc = prc;
         } else {
            *list_short = true;
         }
         break;
      }
      if (json_object_object_get_ex(root, "reports", &list)) {
         for (size_t i = 0; i < json_object_array_length(list); i++) {
            json_object *r = json_object_array_get_idx(list, i), *s = NULL, *c = NULL, *u = NULL;
            if (!json_object_object_get_ex(r, "startTime", &s) ||
                !json_object_object_get_ex(r, "createTime", &c) ||
                !json_object_object_get_ex(r, "downloadUrl", &u)) {
               continue;
            }
            /* The bearer token goes with the download: only to YouTube. */
            if (strncmp(json_object_get_string(u), REPORT_HOST, strlen(REPORT_HOST)) != 0) {
               continue;
            }
            int slot = -1;
            for (int k = 0; k < n; k++) {
               if (strcmp(out[k].start, json_object_get_string(s)) == 0) {
                  slot = k;
               }
            }
            if (slot >= 0 && strcmp(out[slot].created, json_object_get_string(c)) >= 0) {
               continue;
            }
            if (slot < 0) {
               if (n >= max) {
                  *list_short = true;
                  continue;
               }
               slot = n++;
            }
            snprintf(out[slot].start, sizeof(out[slot].start), "%s", json_object_get_string(s));
            snprintf(out[slot].created, sizeof(out[slot].created), "%s", json_object_get_string(c));
            snprintf(out[slot].url, sizeof(out[slot].url), "%s", json_object_get_string(u));
         }
      }
      token[0] = '\0';
      if (json_object_object_get_ex(root, "nextPageToken", &next)) {
         snprintf(token, sizeof(token), "%s", json_object_get_string(next));
      }
      json_object_put(root);
      if (!token[0]) {
         break;
      }
      if (page == MAX_PAGES - 1) {
         *list_short = true; /* more pages posted than read */
      }
   }
   return n;
}

/* Fold a job's reports into @p t; returns the days read, with the first and
 * last report dates in @p first / @p last, and in @p failed the posted reports
 * that couldn't be downloaded or read. */
static int read_reports(const yt_auth_t *a,
                        const char *job_id,
                        const char *since,
                        const char *only_video,
                        yt_reach_table_t *t,
                        char *first,
                        char *last,
                        int *failed,
                        yt_rc_t *rc,
                        char *err,
                        size_t err_len) {
   report_ref_t *refs = calloc(MAX_REPORTS, sizeof(report_ref_t));
   if (!refs) {
      return 0;
   }
   bool list_short = false;
   int n = list_reports(a, job_id, since, refs, MAX_REPORTS, &list_short, rc, err, err_len);
   int read = 0;
   *failed = list_short ? 1 : 0; /* at least one more posted report unread */
   for (int i = 0; i < n; i++) {
      char *csv = NULL;
      /* Not cached: one file per day per report would push every other
       * action's cached answers out of the shared cache.  The thread's kept
       * connection makes the re-download cheap. */
      if (yt_get_text(a, refs[i].url, 0, &csv, NULL, 0) != YT_OK) {
         (*failed)++;
         continue;
      }
      if (yt_reach_accumulate(csv, only_video, t) == 0) {
         read++;
         if (!first[0] || strncmp(refs[i].start, first, 10) < 0) {
            snprintf(first, YT_DATE_LEN, "%.10s", refs[i].start);
         }
         if (!last[0] || strncmp(refs[i].start, last, 10) > 0) {
            snprintf(last, YT_DATE_LEN, "%.10s", refs[i].start);
         }
      } else {
         (*failed)++;
      }
      free(csv);
   }
   free(refs);
   return read;
}

static int by_impressions(const void *x, const void *y) {
   const yt_reach_row_t *a = x, *b = y;
   return (a->impressions < b->impressions) - (a->impressions > b->impressions);
}

/* Titles for the listed videos, best effort. */
static const char *title_of(const yt_video_t *v, int n, const char *id) {
   for (int i = 0; i < n; i++) {
      if (strcmp(v[i].id, id) == 0) {
         return v[i].title;
      }
   }
   return "";
}

/* @p ends_read: end-screen reports read (0: none posted or none readable, so
 * no end-screen numbers are shown rather than zeros) */
static void append_table(strbuf_t *sb,
                         const yt_auth_t *a,
                         yt_reach_table_t *t,
                         int top,
                         int ends_read) {
   const yt_reach_row_t *all = &t->total;
   double es_imp = all->es_impressions, es_clicks = all->es_clicks;
   char n_imp[16];
   yt_fmt_count(all->impressions, n_imp, sizeof(n_imp));
   strbuf_appendf(sb, "thumbnail impressions %s, click-through rate %.1f%%; ", n_imp,
                  100 * yt_reach_ctr(t, all));
   if (ends_read > 0) {
      strbuf_appendf(sb, "end-screen elements %.0f shown, %.0f clicks (%.1f%%)\n", es_imp,
                     es_clicks, es_imp > 0 ? 100 * es_clicks / es_imp : 0.0);
   } else {
      strbuf_append(sb, "end-screen numbers not available (no end-screen report read)\n");
   }

   qsort(t->rows, (size_t)t->count, sizeof(yt_reach_row_t), by_impressions);
   int shown = t->count < top ? t->count : top;
   if (shown <= 1) {
      return;
   }
   char ids[YT_MAX_VIDEOS * (YT_VIDEO_ID_LEN + 1) + 1] = "";
   size_t off = 0;
   for (int i = 0; i < shown && i < YT_MAX_VIDEOS; i++) {
      int w = snprintf(ids + off, sizeof(ids) - off, "%s%s", i ? "," : "", t->rows[i].video_id);
      if (w < 0 || (size_t)w >= sizeof(ids) - off) {
         break; /* full: the list is sized for YT_MAX_VIDEOS ids */
      }
      off += (size_t)w;
   }
   yt_video_t *v = calloc(YT_MAX_VIDEOS, sizeof(yt_video_t));
   int nv = 0;
   if (v) {
      yt_fetch_videos(a, ids, v, YT_MAX_VIDEOS, &nv, NULL, 0);
   }
   strbuf_append(sb, "By video (most impressions first):\n");
   for (int i = 0; i < shown; i++) {
      const yt_reach_row_t *r = &t->rows[i];
      yt_fmt_count(r->impressions, n_imp, sizeof(n_imp));
      strbuf_appendf(sb, "- \"%s\" (%s): %s impressions, CTR %.1f%%", title_of(v, nv, r->video_id),
                     r->video_id, n_imp, 100 * yt_reach_ctr(t, r));
      if (r->es_impressions > 0) {
         strbuf_appendf(sb, "; end screen %.0f shown, %.0f clicks", r->es_impressions,
                        r->es_clicks);
      }
      strbuf_append(sb, "\n");
   }
   free(v);
}

char *youtube_reach(int user_id, const char *ref, int days) {
   days = days <= 0 ? 28 : (days > 60 ? 60 : days);
   char vid[YT_VIDEO_ID_LEN + 1] = "";
   if (ref && ref[0] && !yt_extract_video_id(ref, vid)) {
      return strdup(TOOL_RESULT_ERROR_MARK "Give a video ID or YouTube URL, or none for all.");
   }
   yt_auth_t a;
   char err[256] = "";
   yt_rc_t rc = yt_auth_owner(user_id, &a);
   char today[YT_DATE_LEN], answer_name[80];
   yt_today(today);
   snprintf(answer_name, sizeof(answer_name), "reach|%s|%s|%d", today, vid, days);
   char *cached = rc == YT_OK ? yt_answer_get(&a, answer_name) : NULL;
   if (cached) {
      yt_auth_clear(&a);
      return cached;
   }
   json_object *jobs = NULL;
   if (rc == YT_OK) {
      /* Uncached: a job made a minute ago must be seen, not made twice. */
      rc = yt_get_json(&a, YT_REPORTING_BASE "/jobs", 0, &jobs, err, sizeof(err));
   }
   char reach_id[64] = "", ends_id[64] = "";
   bool new_reach = false, new_ends = false;
   if (rc == YT_OK) {
      rc = ensure_job(&a, jobs, REACH_REPORT, reach_id, sizeof(reach_id), &new_reach, err,
                      sizeof(err));
   }
   bool ends_offered = rc == YT_OK && report_type_offered(&a, END_SCREEN_REPORT);
   yt_rc_t ends_rc = YT_OK;
   if (ends_offered) {
      ends_rc = ensure_job(&a, jobs, END_SCREEN_REPORT, ends_id, sizeof(ends_id), &new_ends, NULL,
                           0);
   }
   if (jobs) {
      json_object_put(jobs);
   }
   if (rc != YT_OK) {
      yt_auth_clear(&a);
      return yt_error_result(rc, user_id, "impressions report", err);
   }
   if (new_reach) {
      yt_auth_clear(&a);
      return strdup("YouTube serves impressions and click-through rate only as daily bulk "
                    "reports, so DAWN just scheduled them on the channel. YouTube posts the "
                    "first ones within about 2 days, including the previous 30 days; ask "
                    "again then.");
   }

   char since_day[YT_DATE_LEN], since[40];
   yt_date_add(today, -days, since_day);
   snprintf(since, sizeof(since), "%sT00%%3A00%%3A00Z", since_day);

   yt_reach_table_t *t = calloc(1, sizeof(yt_reach_table_t));
   if (!t) {
      yt_auth_clear(&a);
      return NULL;
   }
   char first[YT_DATE_LEN] = "", last[YT_DATE_LEN] = "";
   int failed = 0;
   int read = read_reports(&a, reach_id, since, vid, t, first, last, &failed, &rc, err,
                           sizeof(err));
   if (rc == YT_OK && read == 0 && failed > 0) {
      snprintf(err, sizeof(err), "posted reports couldn't be downloaded or read");
      rc = YT_ERR;
   }
   if (rc != YT_OK) {
      free(t);
      yt_auth_clear(&a);
      return yt_error_result(rc, user_id, "impressions report", err);
   }
   int ends_read = 0, ends_failed = 0;
   if (ends_id[0]) {
      char f2[YT_DATE_LEN] = "", l2[YT_DATE_LEN] = "";
      ends_read = read_reports(&a, ends_id, since, vid, t, f2, l2, &ends_failed, &ends_rc, NULL, 0);
   }

   strbuf_t sb;
   strbuf_init(&sb, 2048);
   if (read == 0) {
      strbuf_append(&sb, "No impressions reports are posted for that period yet. YouTube posts "
                         "each day's report about 2 days later.");
   } else {
      strbuf_appendf(&sb, "Reach %s%s, %d daily reports from %s to %s (Pacific days):\n",
                     vid[0] ? "of video " : "of the channel", vid, read, first, last);
      if (failed > 0) {
         strbuf_append(&sb, "(incomplete: some posted reports couldn't be read, so these totals "
                            "leave those days out)\n");
      }
      append_table(&sb, &a, t, vid[0] ? 1 : 10, ends_read);
      if (ends_read > 0 && ends_failed > 0) {
         strbuf_append(&sb, "(end screens: some posted reports couldn't be read)\n");
      }
   }
   if (new_ends) {
      strbuf_append(&sb, "\nEnd-screen reports were just scheduled; they appear in about 2 days.");
   } else if (!ends_offered) {
      strbuf_append(&sb, "\nYouTube doesn't offer end-screen reports for this channel.");
   }
   free(t);
   if (strbuf_oom(&sb)) {
      yt_auth_clear(&a);
      strbuf_free(&sb);
      return NULL;
   }
   char *answer = strbuf_steal(&sb);
   /* Only a complete answer: one with days missing, end screens that couldn't
    * be reached, or a job just scheduled is asked again in full. */
   if (answer && read > 0 && failed == 0 && ends_rc == YT_OK && ends_failed == 0 && !new_ends) {
      yt_answer_put(&a, answer_name, answer, REACH_ANSWER_TTL);
   }
   yt_auth_clear(&a);
   return answer;
}
