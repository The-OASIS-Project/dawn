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
 * YouTube tool helpers with no I/O: dates in YouTube Analytics' Pacific time,
 * ISO 8601 durations, video/channel references, Analytics result tables,
 * content-type labels and the Reporting API's daily CSVs.
 */

#ifndef YOUTUBE_REPORT_H
#define YOUTUBE_REPORT_H

#include <json-c/json.h>
#include <stdbool.h>
#include <stddef.h>
#include <time.h>

#define YT_VIDEO_ID_LEN 11
#define YT_DATE_LEN 11 /* "YYYY-MM-DD" + NUL */

/** Days after a video's publish date before YouTube Analytics has its data. */
#define YT_ANALYTICS_LAG_DAYS 3

#define YT_SECONDS_PER_MINUTE 60
#define YT_SECONDS_PER_HOUR 3600
#define YT_SECONDS_PER_DAY 86400

/** Longest video taken for a Short when only its length is known (YouTube's
 *  Shorts limit is 3 minutes) */
#define YT_SHORT_MAX_SECONDS 180

/* ---- Dates (YouTube Analytics reports by the America/Los_Angeles day) ---- */

/** Hours US Pacific time is behind UTC at @p utc: 7 in daylight time, else 8. */
int yt_pacific_hours_behind(time_t utc);

/** The Pacific calendar date of @p utc plus @p add_days, as YYYY-MM-DD. */
void yt_pacific_date(time_t utc, int add_days, char out[YT_DATE_LEN]);

/** @p ymd plus @p days into @p out. @return SUCCESS, or FAILURE on a bad date. */
int yt_date_add(const char *ymd, int days, char out[YT_DATE_LEN]);

/** Days from @p from to @p to (negative when @p to is earlier). @return SUCCESS/FAILURE */
int yt_date_diff(const char *from, const char *to, int *days_out);

/** Parse an RFC 3339 UTC timestamp ("2026-12-01T15:04:05Z", fraction allowed). */
int yt_parse_rfc3339(const char *s, time_t *out);

/** Parse an ISO 8601 duration ("PT1H2M3S", "P1DT2H") into seconds. */
int yt_parse_duration(const char *iso, int *seconds_out);

/* ---- References ---- */

/** A video ID from a bare ID or a youtube.com / youtu.be URL (watch, shorts,
 *  live, embed). @return true when @p out holds an 11-character ID. */
bool yt_extract_video_id(const char *in, char out[YT_VIDEO_ID_LEN + 1]);

typedef enum {
   YT_CHANNEL_REF_ID = 0, /**< UC... channel ID */
   YT_CHANNEL_REF_HANDLE, /**< @handle */
   YT_CHANNEL_REF_NAME,   /**< anything else: a search by name */
} yt_channel_ref_kind_t;

/** Classify a channel reference: a UC ID, an @handle, a youtube.com/@handle or
 *  /channel/UC... URL, or a name. @return SUCCESS, or FAILURE when empty. */
int yt_channel_ref(const char *in, yt_channel_ref_kind_t *kind, char *out, size_t out_len);

/* ---- Content type ---- */

/** Short label for an Analytics creatorContentType value: "short", "long",
 *  "live", "story" or "unknown". */
const char *yt_content_type_label(const char *creator_content_type);

/** True for the creatorContentType YouTube reports when it doesn't know the
 *  type (every view before 2019): such a row says nothing about the video. */
bool yt_content_type_unspecified(const char *creator_content_type);

/** Label for a public video with no Analytics data: "live" for a broadcast,
 *  "short?" for 3 minutes or less (YouTube's Shorts limit; the API doesn't say
 *  which videos are Shorts), else "long". */
const char *yt_guess_content_type(int duration_s, bool was_live);

/* ---- Analytics result tables ---- */

/** Index of column @p name in an Analytics result's columnHeaders, or false. */
bool yt_report_col(json_object *result, const char *name, int *idx);

/** The result's rows array (NULL when it has none). */
json_object *yt_report_rows(json_object *result);

/** Cell @p idx of @p row as a number (0 when absent or not numeric). */
double yt_row_num(json_object *row, int idx);

/** Cell @p idx of @p row as a string ("" when absent). */
const char *yt_row_str(json_object *row, int idx);

/* ---- Statistics and formatting ---- */

/** Median of @p v (sorted in place); 0 when @p n is 0. */
double yt_median(double *v, int n);

/** A count in a few characters: 950, 12.3K, 4.1M. */
void yt_fmt_count(double n, char *out, size_t out_len);

/** Seconds as M:SS or H:MM:SS. */
void yt_fmt_duration(int seconds, char *out, size_t out_len);

/* ---- Reporting API daily CSVs ---- */

#define YT_REACH_MAX_VIDEOS 512

typedef struct {
   char video_id[YT_VIDEO_ID_LEN + 1];
   double impressions;    /**< thumbnail impressions */
   double ctr_weighted;   /**< sum of impressions x CTR (views from impressions) */
   double es_impressions; /**< end-screen element impressions */
   double es_clicks;      /**< end-screen element clicks */
} yt_reach_row_t;

typedef struct {
   yt_reach_row_t rows[YT_REACH_MAX_VIDEOS]; /**< per video, the first YT_REACH_MAX_VIDEOS seen */
   yt_reach_row_t total;                     /**< every matching row, whatever the cap */
   int count;
   int days;       /**< daily reports folded in */
   double ctr_max; /**< largest CTR cell in any row of the reports (see yt_reach_ctr) */
} yt_reach_table_t;

/** Click-through rate (0..1) of @p r. The report documents its CTR column as
 *  "the percentage of impressions that resulted in a click" and also as
 *  clicks / impressions, so the largest cell across the whole reports (every
 *  video, not only the one asked about) decides the unit: any value above 1
 *  means percent. */
double yt_reach_ctr(const yt_reach_table_t *t, const yt_reach_row_t *r);

/**
 * Fold one daily report into @p t by video: a channel_reach_basic_a1 CSV
 * (video_thumbnail_impressions, video_thumbnail_impressions_ctr) or a
 * channel_end_screens_a2 CSV (end_screen_element_impressions / _clicks),
 * told apart by their header. Rows for other videos than @p only_video are
 * skipped when it is set. @return SUCCESS, or FAILURE when the header has
 * neither report's columns.
 */
int yt_reach_accumulate(const char *csv, const char *only_video, yt_reach_table_t *t);

#endif /* YOUTUBE_REPORT_H */
