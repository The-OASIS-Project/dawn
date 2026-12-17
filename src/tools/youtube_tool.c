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
 * YouTube tool: metadata and dispatch. The work is in youtube_service.c,
 * youtube_video.c and youtube_reach.c (docs/YOUTUBE_SETUP.md).
 */

#include "tools/youtube_tool.h"

#include <stdlib.h>
#include <string.h>

#include "tools/tool_registry.h"
#include "tools/youtube_service.h"

static char *youtube_tool_callback(const char *action, char *value, int *should_respond);

static const treg_param_t youtube_params[] = {
   {
       .name = "action",
       .description =
           "The user's own channel: 'overview' (subscribers, views, watch time, subscriber "
           "change and revenue for the last 'days' vs the period before), 'uploads' (newest "
           "videos: long/short/live, publish time, duration, lifetime counts), 'video' (one "
           "video in depth: first-7/30-day views, views over time, retention curve, traffic "
           "sources, search terms, referrers, subscribers, devices, revenue, cards), 'compare' "
           "(uploads ranked by views in their first 'days' = 7 or 30 days, with averages and "
           "medians per content type: which kind of video performs best), 'audience' "
           "(countries/US share, age and gender, Shorts vs long-form, subscribed vs not, "
           "devices), 'media_kit' (sponsor numbers: average and median 30-day views of recent "
           "long-form videos, US share, demographics, subscriber growth), 'reach' (thumbnail "
           "impressions, click-through rate, end-screen clicks). Any channel: 'channel' "
           "(public stats and recent videos), 'comments' (a video's comments).",
       .type = TOOL_PARAM_TYPE_ENUM,
       .required = true,
       .maps_to = TOOL_MAPS_TO_ACTION,
       .enum_values = { "overview", "uploads", "video", "compare", "audience", "media_kit", "reach",
                        "channel", "comments" },
       .enum_count = 9,
   },
   {
       .name = "target",
       .description = "video/comments/reach: a video ID or URL (reach: optional, all videos when "
                      "omitted). channel: an @handle, channel URL, UC... ID or channel name.",
       .type = TOOL_PARAM_TYPE_STRING,
       .required = false,
       .maps_to = TOOL_MAPS_TO_VALUE,
   },
   {
       .name = "days",
       .description = "overview (default 28), audience (default 90), reach (default 28, max "
                      "60): the period in days. compare: the window after each publish, 7 "
                      "(default) or 30.",
       .type = TOOL_PARAM_TYPE_INT,
       .required = false,
       .maps_to = TOOL_MAPS_TO_CUSTOM,
       .field_name = "days",
   },
   {
       .name = "count",
       .description = "How many: uploads (default 10, max 50), compare (default 15, max 25), "
                      "media_kit long-form videos (default 10), channel videos (default 15), "
                      "comments (default 20, max 100).",
       .type = TOOL_PARAM_TYPE_INT,
       .required = false,
       .maps_to = TOOL_MAPS_TO_CUSTOM,
       .field_name = "count",
   },
   {
       .name = "start",
       .description = "compare only: first publish date to include, YYYY-MM-DD.",
       .type = TOOL_PARAM_TYPE_STRING,
       .required = false,
       .maps_to = TOOL_MAPS_TO_CUSTOM,
       .field_name = "start",
   },
   {
       .name = "end",
       .description = "compare only: last publish date to include, YYYY-MM-DD.",
       .type = TOOL_PARAM_TYPE_STRING,
       .required = false,
       .maps_to = TOOL_MAPS_TO_CUSTOM,
       .field_name = "end",
   },
   {
       .name = "order",
       .description = "comments only: 'relevance' (top comments, default) or 'time' (newest).",
       .type = TOOL_PARAM_TYPE_ENUM,
       .required = false,
       .maps_to = TOOL_MAPS_TO_CUSTOM,
       .field_name = "order",
       .enum_values = { "relevance", "time" },
       .enum_count = 2,
   },
};

/* Results are the owner's own (TOOL_RESULTS_OWN): their channel's numbers and
 * titles.  The actions that carry other people's text (video: viewers' search
 * terms and referrers; channel: other channels; comments) put it in the WEB
 * frame.  The reach action may schedule YouTube's own report jobs on the
 * channel: nothing anyone notices. */
static const tool_action_kind_entry_t s_youtube_action_kinds[] = {
   { "overview", TOOL_KIND_READ, NULL },
   { "uploads", TOOL_KIND_READ, NULL },
   { "video", TOOL_KIND_READ, NULL, TOOL_FRAME_WEB },
   { "compare", TOOL_KIND_READ, NULL },
   { "audience", TOOL_KIND_READ, NULL },
   { "media_kit", TOOL_KIND_READ, NULL },
   { "reach", TOOL_KIND_READ, NULL },
   { "channel", TOOL_KIND_READ, NULL, TOOL_FRAME_WEB },
   { "comments", TOOL_KIND_READ, NULL, TOOL_FRAME_WEB },
};

static const tool_metadata_t youtube_metadata = {
   .name = "youtube",
   /* The user's own analytics; others' text (comments, other channels,
    * viewers' search terms) is in the WEB frame of the actions that carry it */
   .results = TOOL_RESULTS_OWN,
   .action_kinds = s_youtube_action_kinds,
   .action_kind_count = TOOL_KIND_COUNT(s_youtube_action_kinds),
   .device_string = "youtube",
   .topic = "dawn",

   .description =
       "YouTube analytics for the user's own linked channel (read-only) and public data about "
       "any channel. Use it to judge which content performs best ('compare' normalizes by "
       "first-7/30-day views so old and new videos compare fairly), to dig into one video "
       "('video'), for audience and sponsor numbers ('audience', 'media_kit'), impressions "
       "and CTR ('reach'), and to look up other channels ('channel') or read comments. "
       "Analytics days are Pacific time and the newest 2-3 days are incomplete.",
   .params = youtube_params,
   .param_count = TOOL_PARAM_COUNT(youtube_params),

   .device_type = TOOL_DEVICE_TYPE_GETTER,
   .capabilities = TOOL_CAP_NETWORK | TOOL_CAP_SECRETS | TOOL_CAP_INFORMATIONAL |
                   TOOL_CAP_SCHEDULABLE,
   .default_local = true,
   .default_remote = true,
   .callback = youtube_tool_callback,
};

static int custom_int(const char *value, const char *field) {
   char buf[16] = "";
   if (value) {
      tool_param_extract_custom(value, field, buf, sizeof(buf));
   }
   return atoi(buf);
}

static char *youtube_tool_callback(const char *action, char *value, int *should_respond) {
   *should_respond = 1;
   int user_id = tool_get_current_user_id();
   if (user_id <= 0) {
      return strdup(TOOL_GUEST_REFUSAL);
   }
   if (!action) {
      action = "overview";
   }
   char target[512] = "", start[16] = "", end[16] = "", order[16] = "";
   if (value) {
      tool_param_extract_base(value, target, sizeof(target));
      tool_param_extract_custom(value, "start", start, sizeof(start));
      tool_param_extract_custom(value, "end", end, sizeof(end));
      tool_param_extract_custom(value, "order", order, sizeof(order));
   }
   int days = custom_int(value, "days");
   int count = custom_int(value, "count");

   char *r = NULL;
   if (strcmp(action, "overview") == 0) {
      r = youtube_overview(user_id, days);
   } else if (strcmp(action, "uploads") == 0) {
      r = youtube_uploads(user_id, count);
   } else if (strcmp(action, "video") == 0) {
      r = youtube_video(user_id, target);
   } else if (strcmp(action, "compare") == 0) {
      r = youtube_compare(user_id, count, days, start, end);
   } else if (strcmp(action, "audience") == 0) {
      r = youtube_audience(user_id, days);
   } else if (strcmp(action, "media_kit") == 0) {
      r = youtube_media_kit(user_id, count);
   } else if (strcmp(action, "reach") == 0) {
      r = youtube_reach(user_id, target, days);
   } else if (strcmp(action, "channel") == 0) {
      r = youtube_channel(user_id, target, count);
   } else if (strcmp(action, "comments") == 0) {
      r = youtube_comments(user_id, target, count, order);
   } else {
      return strdup(TOOL_RESULT_ERROR_MARK
                    "Unknown youtube action. Use overview, uploads, video, compare, audience, "
                    "media_kit, reach, channel or comments.");
   }
   return r ? r : strdup(TOOL_RESULT_ERROR_MARK "YouTube: out of memory.");
}

int youtube_tool_register(void) {
   return tool_registry_register(&youtube_metadata);
}
