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
 * YouTube tool actions. Each returns a malloc'd, compact text result for the
 * model (a failure starts with TOOL_RESULT_ERROR_MARK), or NULL on OOM.
 * Owner actions read the user's linked channel; youtube_channel and
 * youtube_comments read public data.
 */

#ifndef YOUTUBE_SERVICE_H
#define YOUTUBE_SERVICE_H

/** Subscribers, lifetime views, and the last @p days of views, watch time,
 *  subscribers and revenue against the period before. */
char *youtube_overview(int user_id, int days);

/** The newest @p count uploads with type, publish time, duration and counts. */
char *youtube_uploads(int user_id, int count);

/** Everything about one of the user's videos (see the tool description). */
char *youtube_video(int user_id, const char *ref);

/** Uploads compared by views in their first @p days (7 or 30) days: the newest
 *  @p count, or those published from @p start to @p end (YYYY-MM-DD, either
 *  may be empty), grouped by content type. */
char *youtube_compare(int user_id, int count, int days, const char *start, const char *end);

/** Geography, age/gender, content type, subscribed status and device over
 *  the last @p days. */
char *youtube_audience(int user_id, int days);

/** Sponsor-facing numbers: 30-day views of the last @p count long-form videos,
 *  US share, demographics and subscriber growth. */
char *youtube_media_kit(int user_id, int count);

/** Recent comments on a video (ID or URL). @p order "time" or "relevance". */
char *youtube_comments(int user_id, const char *ref, int count, const char *order);

/** Any channel (ID, @handle, URL or name) and its newest @p count uploads. */
char *youtube_channel(int user_id, const char *ref, int count);

/** Thumbnail impressions, CTR and end-screen clicks over the last @p days,
 *  from the Reporting API; one video when @p ref is set. */
char *youtube_reach(int user_id, const char *ref, int days);

#endif /* YOUTUBE_SERVICE_H */
