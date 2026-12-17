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
 * Shared between the YouTube service files (youtube_service.c,
 * youtube_video.c, youtube_reach.c); not for other modules.
 */

#ifndef YOUTUBE_INTERNAL_H
#define YOUTUBE_INTERNAL_H

#include <json-c/json.h>
#include <stdbool.h>
#include <time.h>

#include "core/strbuf.h"
#include "tools/youtube_client.h"
#include "tools/youtube_report.h"

/* Cache lifetimes (seconds). Analytics for a closed window doesn't change. */
#define YT_TTL_SHORT (10 * 60)
#define YT_TTL_CLOSED (12 * 3600)

#define YT_MAX_VIDEOS 50

typedef struct {
   char id[YT_VIDEO_ID_LEN + 1];
   char title[160];
   time_t published;
   char published_pt[YT_DATE_LEN]; /**< publish date as Analytics counts days */
   int duration_s;
   bool was_live;
   double views, likes, comments;
   char type[12]; /**< "short", "long", "live", ... ; "short?" when guessed */
} yt_video_t;

typedef struct {
   char id[32];
   char title[160];
   char handle[64];
   char uploads[40]; /**< uploads playlist ID */
   double subscribers, views, videos;
   bool hidden_subscribers;
} yt_channel_t;

/** A tool result for @p rc ("not linked", quota, ...), malloc'd. */
char *yt_error_result(yt_rc_t rc, int user_id, const char *what, const char *err);

/** The user's channel (channels.list mine=true). */
yt_rc_t yt_owner_channel(const yt_auth_t *a, yt_channel_t *ch, char *err, size_t err_len);

/** Parse one channels.list item. */
void yt_parse_channel(json_object *item, yt_channel_t *ch);

/** The newest @p max uploads of a channel, newest first, with their details. */
yt_rc_t yt_list_uploads(const yt_auth_t *a,
                        const char *uploads_playlist,
                        int max,
                        yt_video_t *out,
                        int *count,
                        char *err,
                        size_t err_len);

/** Details of the videos whose IDs are comma-separated in @p ids (<= 50). */
yt_rc_t yt_fetch_videos(const yt_auth_t *a,
                        const char *ids,
                        yt_video_t *out,
                        int max,
                        int *count,
                        char *err,
                        size_t err_len);

/**
 * One YouTube Analytics query on the user's channel. @p dims, @p filters and
 * @p sort may be NULL; @p max_results 0 = unset.
 */
yt_rc_t yt_analytics(const yt_auth_t *a,
                     const char *start,
                     const char *end,
                     const char *metrics,
                     const char *dims,
                     const char *filters,
                     const char *sort,
                     int max_results,
                     int ttl_s,
                     json_object **out,
                     char *err,
                     size_t err_len);

/** Set each video's type from Analytics' creatorContentType where it has
 *  views since @p since, else by yt_guess_content_type. */
void yt_label_types(const yt_auth_t *a, yt_video_t *v, int n, const char *since);

/** "Tue 2026-12-01 09:04 America/Chicago": the time in the user's zone, with its name. */
void yt_fmt_local(int user_id, time_t t, char *out, size_t out_len);

/** Today's date as YouTube Analytics counts it. */
void yt_today(char out[YT_DATE_LEN]);

/** Append "label share%" pairs for a dimension/metric result, top @p max. */
void yt_append_shares(strbuf_t *sb,
                      json_object *res,
                      const char *dim,
                      const char *metric,
                      int max,
                      const char *(*label)(const char *));

/** Metric @p name of a result's first row (0 when absent). */
double yt_col(json_object *res, const char *name);

/** Append estimated revenue, RPM and CPMs, or why they are unavailable. */
void yt_append_revenue(strbuf_t *sb,
                       const yt_auth_t *a,
                       const char *start,
                       const char *end,
                       const char *filters);

/** US share (percent) of views in a country/views result.
 *  @return false when there is no such result or no views to divide by */
bool yt_us_share(json_object *res, double *pct);

/** Human label for an insightTrafficSourceType value (identity if unknown). */
const char *yt_traffic_label(const char *t);

#endif /* YOUTUBE_INTERNAL_H */
