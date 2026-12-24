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
 * YouTube per-video actions: one video in depth, uploads compared by their
 * first 7 or 30 days (so videos of different ages compare fairly), and the
 * sponsor media kit built on the same 30-day numbers.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "logging.h"
#include "tools/tool_registry.h"
#include "tools/youtube_internal.h"
#include "tools/youtube_service.h"

/* =============================================================================
 * First N days after publish
 * ============================================================================= */

/* The daily-views curve's point spacing (days since publish) */
#define RETENTION_DAILY_UNTIL 21
#define RETENTION_WEEKLY_UNTIL 140
#define RETENTION_MAX_POINTS 24

typedef struct {
   double views;
   double minutes;
   double avg_pct; /**< average percentage viewed */
   int days_in;    /**< days of the window that have passed */
   bool complete;  /**< the whole window is past and reported */
   char type[12];  /**< creatorContentType label, "" when no views */
   bool ok;
} yt_window_t;

static void first_days(const yt_auth_t *a, const yt_video_t *v, int days, yt_window_t *w) {
   memset(w, 0, sizeof(*w));
   char today[YT_DATE_LEN], end[YT_DATE_LEN], filter[32];
   yt_today(today);
   if (!v->published_pt[0] || yt_date_add(v->published_pt, days - 1, end) != 0) {
      return;
   }
   int lag = 0, age = 0;
   yt_date_diff(end, today, &lag);
   yt_date_diff(v->published_pt, today, &age);
   if (age < 0) {
      return; /* a scheduled premiere: nothing to ask Analytics yet */
   }
   w->complete = lag >= YT_ANALYTICS_LAG_DAYS;
   w->days_in = age + 1 < days ? age + 1 : days;
   if (lag < 0) {
      snprintf(end, sizeof(end), "%s", today);
   }
   snprintf(filter, sizeof(filter), "video==%s", v->id);

   json_object *res = NULL;
   if (yt_analytics(a, v->published_pt, end, "views,estimatedMinutesWatched,averageViewPercentage",
                    "creatorContentType", filter, NULL, 0,
                    w->complete ? YT_TTL_CLOSED : YT_TTL_SHORT, &res, NULL, 0) != YT_OK) {
      return;
   }
   w->ok = true;
   int c_t, c_v, c_m, c_p;
   json_object *rows = yt_report_rows(res);
   if (rows && yt_report_col(res, "creatorContentType", &c_t) &&
       yt_report_col(res, "views", &c_v) && yt_report_col(res, "estimatedMinutesWatched", &c_m) &&
       yt_report_col(res, "averageViewPercentage", &c_p)) {
      double best = -1, pct_weighted = 0;
      for (size_t i = 0; i < json_object_array_length(rows); i++) {
         json_object *row = json_object_array_get_idx(rows, i);
         double views = yt_row_num(row, c_v);
         w->views += views;
         w->minutes += yt_row_num(row, c_m);
         pct_weighted += views * yt_row_num(row, c_p);
         const char *raw = yt_row_str(row, c_t);
         if (views > best && !yt_content_type_unspecified(raw)) {
            best = views;
            snprintf(w->type, sizeof(w->type), "%s", yt_content_type_label(raw));
            if (strcmp(w->type, "unknown") == 0) {
               OLOG_WARNING("youtube: content type '%s' not recognised", raw);
            }
         }
      }
      w->avg_pct = w->views > 0 ? pct_weighted / w->views : 0;
   }
   json_object_put(res);
}

/* =============================================================================
 * video
 * ============================================================================= */

static void append_window(strbuf_t *sb, const yt_window_t *w, int days) {
   char views[16];
   yt_fmt_count(w->views, views, sizeof(views));
   if (!w->ok) {
      strbuf_appendf(sb, "first %dd: unavailable", days);
   } else {
      strbuf_appendf(sb, "first %dd: %s views, %.1f h watched, %.0f%% viewed%s", days, views,
                     w->minutes / 60.0, w->avg_pct,
                     w->complete ? "" : " (window not complete yet)");
   }
}

/* Views over time in at most ~24 buckets from the publish date. */
static void append_timeline(strbuf_t *sb, json_object *res, const char *published) {
   int c_day, c_v;
   json_object *rows = yt_report_rows(res);
   if (!rows || !yt_report_col(res, "day", &c_day) || !yt_report_col(res, "views", &c_v)) {
      strbuf_append(sb, "views over time: no data\n");
      return;
   }
   int n = (int)json_object_array_length(rows);
   int last = 0;
   if (n > 0) {
      yt_date_diff(published, yt_row_str(json_object_array_get_idx(rows, (size_t)n - 1), c_day),
                   &last);
   }
   /* Daily for the first three weeks, weekly to 20 weeks, then monthly;
    * never more than RETENTION_MAX_POINTS points */
   int bucket = last < RETENTION_DAILY_UNTIL ? 1 : (last < RETENTION_WEEKLY_UNTIL ? 7 : 30);
   if ((last + 1) / bucket > RETENTION_MAX_POINTS) {
      bucket = (last + RETENTION_MAX_POINTS) / RETENTION_MAX_POINTS;
   }
   int nb = last / bucket + 1;
   double *sum = calloc((size_t)nb, sizeof(double));
   if (!sum) {
      return;
   }
   for (int i = 0; i < n; i++) {
      json_object *row = json_object_array_get_idx(rows, (size_t)i);
      int d = 0;
      if (yt_date_diff(published, yt_row_str(row, c_day), &d) == 0 && d >= 0 && d / bucket < nb) {
         sum[d / bucket] += yt_row_num(row, c_v);
      }
   }
   strbuf_appendf(sb, "views over time (by %s since publish): ",
                  bucket == 1 ? "day" : (bucket == 7 ? "week" : "period"));
   for (int b = 0; b < nb; b++) {
      char v[16];
      yt_fmt_count(sum[b], v, sizeof(v));
      if (bucket == 1) {
         strbuf_appendf(sb, "%sd%d %s", b ? ", " : "", b + 1, v);
      } else {
         strbuf_appendf(sb, "%sd%d-%d %s", b ? ", " : "", b * bucket + 1, (b + 1) * bucket, v);
      }
   }
   strbuf_append(sb, "\n");
   free(sum);
}

static void append_retention(strbuf_t *sb, json_object *res, int duration_s) {
   int c_r, c_w, c_rel;
   json_object *rows = yt_report_rows(res);
   if (!rows || json_object_array_length(rows) == 0 ||
       !yt_report_col(res, "elapsedVideoTimeRatio", &c_r) ||
       !yt_report_col(res, "audienceWatchRatio", &c_w) ||
       !yt_report_col(res, "relativeRetentionPerformance", &c_rel)) {
      strbuf_append(sb, "retention: no data yet\n");
      return;
   }
   static const double marks[] = { 0.01, 0.05, 0.1, 0.2, 0.3, 0.4, 0.5, 0.6, 0.7, 0.8, 0.9, 1.0 };
   strbuf_append(sb, "retention (share of viewers still watching / vs similar-length videos, "
                     "0.5 = typical): ");
   size_t n = json_object_array_length(rows);
   for (size_t m = 0; m < sizeof(marks) / sizeof(marks[0]); m++) {
      json_object *best = NULL;
      double gap = 1.0;
      for (size_t i = 0; i < n; i++) {
         json_object *row = json_object_array_get_idx(rows, i);
         double g = yt_row_num(row, c_r) - marks[m];
         g = g < 0 ? -g : g;
         if (g < gap) {
            gap = g;
            best = row;
         }
      }
      if (best) {
         char at[16];
         yt_fmt_duration((int)(marks[m] * duration_s), at, sizeof(at));
         strbuf_appendf(sb, "%s%.0f%% (%s) %.0f%%/%.2f", m ? ", " : "", marks[m] * 100, at,
                        yt_row_num(best, c_w) * 100, yt_row_num(best, c_rel));
      }
   }
   strbuf_append(sb, "\n");
}

/* "label views" lines for a traffic-detail query. */
static void append_detail(strbuf_t *sb, json_object *res, const char *title) {
   int c_d, c_v;
   json_object *rows = yt_report_rows(res);
   strbuf_appendf(sb, "%s: ", title);
   if (!rows || json_object_array_length(rows) == 0 ||
       !yt_report_col(res, "insightTrafficSourceDetail", &c_d) ||
       !yt_report_col(res, "views", &c_v)) {
      strbuf_append(sb, "none reported\n");
      return;
   }
   for (size_t i = 0; i < json_object_array_length(rows); i++) {
      json_object *row = json_object_array_get_idx(rows, i);
      strbuf_appendf(sb, "%s\"%.80s\" %.0f", i ? ", " : "", yt_row_str(row, c_d),
                     yt_row_num(row, c_v));
   }
   strbuf_append(sb, "\n");
}

static void put(json_object *o) {
   if (o) {
      json_object_put(o);
   }
}

static void append_video_analytics(strbuf_t *sb, const yt_auth_t *a, const yt_video_t *v) {
   char today[YT_DATE_LEN], filter[32], f_search[80], f_ext[80];
   yt_today(today);
   snprintf(filter, sizeof(filter), "video==%s", v->id);
   snprintf(f_search, sizeof(f_search), "%s;insightTrafficSourceType==YT_SEARCH", filter);
   snprintf(f_ext, sizeof(f_ext), "%s;insightTrafficSourceType==EXT_URL", filter);
   const char *from = v->published_pt;

   json_object *tot = NULL, *cards = NULL, *days = NULL, *ret = NULL, *traffic = NULL,
               *search = NULL, *ext = NULL, *subs = NULL, *dev = NULL;
   yt_analytics(a, from, today,
                "views,estimatedMinutesWatched,averageViewDuration,averageViewPercentage,"
                "subscribersGained,subscribersLost,likes,comments,shares",
                NULL, filter, NULL, 0, YT_TTL_SHORT, &tot, NULL, 0);
   yt_analytics(a, from, today,
                "cardImpressions,cardClicks,cardClickRate,cardTeaserImpressions,cardTeaserClicks,"
                "cardTeaserClickRate",
                NULL, filter, NULL, 0, YT_TTL_SHORT, &cards, NULL, 0);
   yt_analytics(a, from, today, "views", "day", filter, "day", 0, YT_TTL_SHORT, &days, NULL, 0);
   yt_analytics(a, from, today, "audienceWatchRatio,relativeRetentionPerformance",
                "elapsedVideoTimeRatio", filter, NULL, 0, YT_TTL_SHORT, &ret, NULL, 0);
   yt_analytics(a, from, today, "views,estimatedMinutesWatched", "insightTrafficSourceType", filter,
                "-views", 0, YT_TTL_SHORT, &traffic, NULL, 0);
   yt_analytics(a, from, today, "views", "insightTrafficSourceDetail", f_search, "-views", 10,
                YT_TTL_SHORT, &search, NULL, 0);
   yt_analytics(a, from, today, "views", "insightTrafficSourceDetail", f_ext, "-views", 5,
                YT_TTL_SHORT, &ext, NULL, 0);
   yt_analytics(a, from, today, "views", "subscribedStatus", filter, NULL, 0, YT_TTL_SHORT, &subs,
                NULL, 0);
   yt_analytics(a, from, today, "views", "deviceType", filter, NULL, 0, YT_TTL_SHORT, &dev, NULL,
                0);

   if (tot) {
      char avd[16];
      yt_fmt_duration((int)yt_col(tot, "averageViewDuration"), avd, sizeof(avd));
      double g = yt_col(tot, "subscribersGained"), l = yt_col(tot, "subscribersLost");
      strbuf_appendf(sb,
                     "since publish (Analytics): %.0f views, %.1f h watched, avg view %s "
                     "(%.0f%% viewed); subscribers +%.0f -%.0f; likes %.0f, comments %.0f, "
                     "shares %.0f\n",
                     yt_col(tot, "views"), yt_col(tot, "estimatedMinutesWatched") / 60.0, avd,
                     yt_col(tot, "averageViewPercentage"), g, l, yt_col(tot, "likes"),
                     yt_col(tot, "comments"), yt_col(tot, "shares"));
   } else {
      strbuf_append(sb, "Analytics: unavailable for this video (is it on the linked channel?)\n");
   }
   yt_append_revenue(sb, a, from, today, filter);
   append_timeline(sb, days, from);
   append_retention(sb, ret, v->duration_s);
   strbuf_append(sb, "traffic sources (views): ");
   yt_append_shares(sb, traffic, "insightTrafficSourceType", "views", 8, yt_traffic_label);
   strbuf_append(sb, "\n");
   append_detail(sb, search, "top YouTube search terms (typed by viewers)");
   append_detail(sb, ext, "top external referrers");
   strbuf_append(sb, "subscribed vs not (views): ");
   yt_append_shares(sb, subs, "subscribedStatus", "views", 2, NULL);
   strbuf_append(sb, "\ndevices (views): ");
   yt_append_shares(sb, dev, "deviceType", "views", 6, NULL);
   if (cards && yt_col(cards, "cardTeaserImpressions") + yt_col(cards, "cardImpressions") > 0) {
      strbuf_appendf(sb,
                     "\ncards: teaser %.0f shown, %.0f clicks (%.1f%%); cards %.0f shown, %.0f "
                     "clicks (%.1f%%)",
                     yt_col(cards, "cardTeaserImpressions"), yt_col(cards, "cardTeaserClicks"),
                     yt_col(cards, "cardTeaserClickRate") * 100, yt_col(cards, "cardImpressions"),
                     yt_col(cards, "cardClicks"), yt_col(cards, "cardClickRate") * 100);
   } else {
      strbuf_append(sb, cards ? "\ncards: none shown" : "\ncards: unavailable");
   }
   strbuf_append(sb, "\nend screens, impressions and click-through rate: use action 'reach' "
                     "(YouTube serves them only through its bulk reports).\n");

   json_object *all[] = { tot, cards, days, ret, traffic, search, ext, subs, dev };
   for (size_t i = 0; i < sizeof(all) / sizeof(all[0]); i++) {
      put(all[i]);
   }
}

char *youtube_video(int user_id, const char *ref) {
   char vid[YT_VIDEO_ID_LEN + 1];
   if (!yt_extract_video_id(ref, vid)) {
      return strdup(TOOL_RESULT_ERROR_MARK
                    "Give a video ID or YouTube URL (action 'uploads' lists them).");
   }
   yt_auth_t a;
   char err[256] = "";
   yt_video_t v;
   int n = 0;
   yt_rc_t rc = yt_auth_owner(user_id, &a);
   if (rc == YT_OK) {
      rc = yt_fetch_videos(&a, vid, &v, 1, &n, err, sizeof(err));
   }
   if (rc == YT_OK && n == 0) {
      rc = YT_NOT_FOUND;
   }
   if (rc != YT_OK) {
      yt_auth_clear(&a);
      return yt_error_result(rc, user_id, rc == YT_NOT_FOUND ? "such video" : "video lookup", err);
   }
   yt_window_t w7, w30;
   first_days(&a, &v, 7, &w7);
   first_days(&a, &v, 30, &w30);
   if (w30.type[0]) {
      snprintf(v.type, sizeof(v.type), "%s", w30.type);
   }

   strbuf_t sb;
   strbuf_init(&sb, 4096);
   char when[64], dur[16];
   yt_fmt_local(user_id, v.published, when, sizeof(when));
   yt_fmt_duration(v.duration_s, dur, sizeof(dur));
   strbuf_appendf(&sb,
                  "Video \"%s\" (%s) [%s], published %s, %s long. Public counts: %.0f views, %.0f "
                  "likes, %.0f comments.\n",
                  v.title, v.id, v.type, when, dur, v.views, v.likes, v.comments);
   append_window(&sb, &w7, 7);
   strbuf_append(&sb, "; ");
   append_window(&sb, &w30, 30);
   strbuf_append(&sb, "\n");
   append_video_analytics(&sb, &a, &v);
   yt_auth_clear(&a);
   if (strbuf_oom(&sb)) {
      strbuf_free(&sb);
      return NULL;
   }
   return strbuf_steal(&sb);
}

/* =============================================================================
 * compare
 * ============================================================================= */

typedef struct {
   const yt_video_t *v;
   yt_window_t w;
} yt_compared_t;

static int by_window_views(const void *x, const void *y) {
   const yt_compared_t *a = x, *b = y;
   return (a->w.views < b->w.views) - (a->w.views > b->w.views);
}

#define YT_COMPARE_MAX 25

static void append_group_stats(strbuf_t *sb, const yt_compared_t *c, int n, int days) {
   static const char *const types[] = { "long", "short", "short?", "live", "story", "unknown" };
   double vals[YT_COMPARE_MAX];
   strbuf_appendf(sb, "By content type (complete %d-day windows only):\n", days);
   for (size_t t = 0; t < sizeof(types) / sizeof(types[0]); t++) {
      int k = 0;
      double sum = 0, pct = 0, mins = 0;
      for (int i = 0; i < n; i++) {
         if (c[i].w.ok && c[i].w.complete && strcmp(c[i].v->type, types[t]) == 0) {
            vals[k++] = c[i].w.views;
            sum += c[i].w.views;
            pct += c[i].w.avg_pct;
            mins += c[i].w.minutes;
         }
      }
      if (k > 0) {
         char avg[16], med[16];
         yt_fmt_count(sum / k, avg, sizeof(avg));
         yt_fmt_count(yt_median(vals, k), med, sizeof(med));
         strbuf_appendf(sb,
                        "- %s: %d videos, avg %s, median %s views in %d days; avg %.1f h "
                        "watched, %.0f%% viewed\n",
                        types[t], k, avg, med, days, mins / 60.0 / k, pct / k);
      }
   }
}

char *youtube_compare(int user_id, int count, int days, const char *start_in, const char *end_in) {
   /* Normalized so they compare as text with publish dates ("2026-11-1" too). */
   char start[YT_DATE_LEN] = "", end[YT_DATE_LEN] = "";
   if ((start_in && start_in[0] && yt_date_add(start_in, 0, start) != 0) ||
       (end_in && end_in[0] && yt_date_add(end_in, 0, end) != 0)) {
      return strdup(TOOL_RESULT_ERROR_MARK "Give start and end as real dates, YYYY-MM-DD.");
   }
   if (start[0] && end[0] && strcmp(start, end) > 0) {
      return strdup(TOOL_RESULT_ERROR_MARK "The start date is after the end date.");
   }
   days = days == 30 ? 30 : 7;
   count = count <= 0 ? 15 : (count > YT_COMPARE_MAX ? YT_COMPARE_MAX : count);
   bool ranged = start[0] || end[0];
   yt_auth_t a;
   char err[256] = "";
   yt_channel_t ch;
   yt_rc_t rc = yt_auth_owner(user_id, &a);
   if (rc == YT_OK) {
      rc = yt_owner_channel(&a, &ch, err, sizeof(err));
   }
   yt_video_t *v = calloc(YT_MAX_VIDEOS, sizeof(yt_video_t));
   yt_compared_t *c = calloc(YT_COMPARE_MAX, sizeof(yt_compared_t));
   int n = 0, k = 0;
   if (rc == YT_OK && (!v || !c)) {
      rc = YT_ERR;
   }
   if (rc == YT_OK) {
      rc = yt_list_uploads(&a, ch.uploads, ranged ? YT_MAX_VIDEOS : count, v, &n, err, sizeof(err));
   }
   if (rc != YT_OK) {
      free(v);
      free(c);
      yt_auth_clear(&a);
      return yt_error_result(rc, user_id, "uploads lookup", err);
   }
   for (int i = 0; i < n && k < count; i++) {
      if ((start[0] && strcmp(v[i].published_pt, start) < 0) ||
          (end[0] && strcmp(v[i].published_pt, end) > 0)) {
         continue;
      }
      c[k].v = &v[i];
      first_days(&a, &v[i], days, &c[k].w);
      if (c[k].w.type[0]) {
         snprintf(v[i].type, sizeof(v[i].type), "%s", c[k].w.type);
      }
      k++;
   }
   yt_auth_clear(&a);
   qsort(c, (size_t)k, sizeof(yt_compared_t), by_window_views);

   strbuf_t sb;
   strbuf_init(&sb, 4096);
   strbuf_appendf(&sb, "%d uploads compared by views in their first %d days", k, days);
   if (ranged) {
      strbuf_appendf(&sb, ", published %s to %s (searches the newest %d uploads)",
                     start[0] ? start : "start", end[0] ? end : "now", YT_MAX_VIDEOS);
   }
   strbuf_append(&sb, ":\n");
   append_group_stats(&sb, c, k, days);
   strbuf_append(&sb, "Videos, best first:\n");
   for (int i = 0; i < k; i++) {
      char when[64], dur[16], views[16];
      yt_fmt_local(user_id, c[i].v->published, when, sizeof(when));
      yt_fmt_duration(c[i].v->duration_s, dur, sizeof(dur));
      yt_fmt_count(c[i].w.views, views, sizeof(views));
      strbuf_appendf(&sb, "- [%s] \"%s\" (%s, %s, %s): %s views, %.1f h, %.0f%% viewed",
                     c[i].v->type, c[i].v->title, c[i].v->id, when, dur, c[i].w.ok ? views : "?",
                     c[i].w.minutes / 60.0, c[i].w.avg_pct);
      if (!c[i].w.complete && c[i].w.days_in >= days) {
         strbuf_append(&sb, " (window ended; YouTube hasn't reported its last days yet)");
      } else if (!c[i].w.complete) {
         strbuf_appendf(&sb, " (partial: %d of %d days)", c[i].w.days_in, days);
      }
      strbuf_append(&sb, "\n");
   }
   free(v);
   free(c);
   if (strbuf_oom(&sb)) {
      strbuf_free(&sb);
      return NULL;
   }
   return strbuf_steal(&sb);
}

/* =============================================================================
 * media_kit
 * ============================================================================= */

/* Views and net subscribers over the @p days ending @p today.
 * @return false when the request failed (the numbers are then unknown, not 0) */
static bool net_subs(const yt_auth_t *a, const char *today, int days, double *net, double *views) {
   char start[YT_DATE_LEN];
   yt_date_add(today, -(days - 1), start);
   json_object *res = NULL;
   *views = 0;
   *net = 0;
   if (yt_analytics(a, start, today, "views,subscribersGained,subscribersLost", NULL, NULL, NULL, 0,
                    YT_TTL_SHORT, &res, NULL, 0) != YT_OK) {
      if (res) {
         json_object_put(res);
      }
      return false;
   }
   *views = yt_col(res, "views");
   *net = yt_col(res, "subscribersGained") - yt_col(res, "subscribersLost");
   json_object_put(res);
   return true;
}

static void append_audience_kit(strbuf_t *sb, const yt_auth_t *a, const char *today) {
   char start[YT_DATE_LEN];
   yt_date_add(today, -89, start);
   json_object *geo = NULL, *demo = NULL, *gender = NULL, *avg = NULL;
   /* Every country, so each share divides by all views. */
   yt_analytics(a, start, today, "views", "country", NULL, NULL, 0, YT_TTL_SHORT, &geo, NULL, 0);
   yt_analytics(a, start, today, "viewerPercentage", "ageGroup", NULL, NULL, 0, YT_TTL_SHORT, &demo,
                NULL, 0);
   yt_analytics(a, start, today, "viewerPercentage", "gender", NULL, NULL, 0, YT_TTL_SHORT, &gender,
                NULL, 0);
   yt_analytics(a, start, today, "averageViewDuration,averageViewPercentage", NULL, NULL, NULL, 0,
                YT_TTL_SHORT, &avg, NULL, 0);
   double us = 0;
   if (yt_us_share(geo, &us)) {
      strbuf_appendf(sb, "Audience, last 90 days. US share of views: %.1f%%. Top countries: ", us);
   } else {
      strbuf_append(sb, "Audience, last 90 days. US share of views: not available (no country "
                        "data). Top countries: ");
   }
   yt_append_shares(sb, geo, "country", "views", 5, NULL);
   strbuf_append(sb, "\nage: ");
   yt_append_shares(sb, demo, "ageGroup", "viewerPercentage", 4, NULL);
   strbuf_append(sb, "\ngender: ");
   yt_append_shares(sb, gender, "gender", "viewerPercentage", 3, NULL);
   if (avg) {
      char avd[16];
      yt_fmt_duration((int)yt_col(avg, "averageViewDuration"), avd, sizeof(avd));
      strbuf_appendf(sb, "\naverage view: %s (%.0f%% of the video)", avd,
                     yt_col(avg, "averageViewPercentage"));
   }
   strbuf_append(sb, "\n");
   put(geo);
   put(demo);
   put(gender);
   put(avg);
}

char *youtube_media_kit(int user_id, int count) {
   count = count <= 0 ? 10 : (count > YT_COMPARE_MAX ? YT_COMPARE_MAX : count);
   yt_auth_t a;
   char err[256] = "";
   yt_channel_t ch;
   yt_rc_t rc = yt_auth_owner(user_id, &a);
   if (rc == YT_OK) {
      rc = yt_owner_channel(&a, &ch, err, sizeof(err));
   }
   yt_video_t *v = calloc(YT_MAX_VIDEOS, sizeof(yt_video_t));
   int n = 0;
   if (rc == YT_OK && !v) {
      rc = YT_ERR;
   }
   if (rc == YT_OK) {
      rc = yt_list_uploads(&a, ch.uploads, YT_MAX_VIDEOS, v, &n, err, sizeof(err));
   }
   if (rc != YT_OK) {
      free(v);
      yt_auth_clear(&a);
      return yt_error_result(rc, user_id, "media kit", err);
   }
   if (n > 0) {
      yt_label_types(&a, v, n, v[n - 1].published_pt);
   }

   double vals[YT_COMPARE_MAX];
   int k = 0, failed = 0;
   double sum = 0;
   for (int i = 0; i < n && k < count; i++) {
      if (strcmp(v[i].type, "long") != 0) {
         continue;
      }
      yt_window_t w;
      first_days(&a, &v[i], 30, &w);
      if (w.ok && w.complete) {
         vals[k++] = w.views;
         sum += w.views;
      } else if (w.complete) {
         failed++; /* a full window whose request failed: not an immature video */
      }
   }

   /* Counts end where Analytics is complete, or they undercount */
   char today[YT_DATE_LEN], subs[16], avg[16], med[16];
   yt_today(today);
   yt_date_add(today, -YT_ANALYTICS_LAG_DAYS, today);
   double views28 = 0, views90 = 0, net28 = 0, net90 = 0;
   bool have28 = net_subs(&a, today, 28, &net28, &views28);
   bool have90 = net_subs(&a, today, 90, &net90, &views90);
   yt_fmt_count(ch.subscribers, subs, sizeof(subs));
   yt_fmt_count(k ? sum / k : 0, avg, sizeof(avg));
   yt_fmt_count(yt_median(vals, k), med, sizeof(med));

   strbuf_t sb;
   strbuf_init(&sb, 2048);
   /* A failed period is said to be unavailable: these are sponsor numbers */
   char d28[24] = "not available", d90[24] = "not available";
   char v28[24] = "not available", v90[24] = "not available";
   if (have28) {
      snprintf(d28, sizeof(d28), "%+.0f", net28);
      snprintf(v28, sizeof(v28), "%.0f", views28);
   }
   if (have90) {
      snprintf(d90, sizeof(d90), "%+.0f", net90);
      snprintf(v90, sizeof(v90), "%.0f", views90);
   }
   strbuf_appendf(&sb,
                  "Media kit for %s (%s), complete through %s:\nsubscribers: %s (%s in 28 "
                  "days, %s in 90 days)\nchannel views: %s in 28 days, %s in 90 days\n",
                  ch.title, ch.handle, today, subs, d28, d90, v28, v90);
   if (k > 0) {
      strbuf_appendf(&sb,
                     "long-form views at 30 days, last %d videos with a full 30 days: average %s, "
                     "median %s",
                     k, avg, med);
      if (failed > 0) {
         strbuf_appendf(&sb,
                        " (incomplete: %d video(s) with a full 30 days couldn't be read "
                        "and are left out)",
                        failed);
      }
      strbuf_append(&sb, "\n");
   } else if (failed > 0) {
      strbuf_append(&sb, "long-form views at 30 days: not available (YouTube Analytics couldn't "
                         "be read for those videos)\n");
   } else {
      strbuf_append(&sb, "long-form views at 30 days: no long-form video among the newest uploads "
                         "has a complete 30-day window yet\n");
   }
   append_audience_kit(&sb, &a, today);
   free(v);
   yt_auth_clear(&a);
   if (strbuf_oom(&sb)) {
      strbuf_free(&sb);
      return NULL;
   }
   return strbuf_steal(&sb);
}
