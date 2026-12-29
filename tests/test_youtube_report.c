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
 * Unit tests for the YouTube tool's pure helpers: Pacific-time dates, ISO 8601
 * durations, video/channel references, Analytics result tables and the
 * Reporting API's daily CSVs. No network.
 */

#include <stdlib.h>
#include <string.h>

#include "tools/youtube_report.h"
#include "unity.h"

void setUp(void) {
}
void tearDown(void) {
}

static time_t utc(const char *s) {
   time_t t = 0;
   TEST_ASSERT_EQUAL_INT(0, yt_parse_rfc3339(s, &t));
   return t;
}

/* US daylight time switches at 10:00 UTC on 2026-03-08 and 09:00 UTC on 2026-11-01. */
static void test_pacific_offset(void) {
   TEST_ASSERT_EQUAL_INT(8, yt_pacific_hours_behind(utc("2026-01-15T12:00:00Z")));
   TEST_ASSERT_EQUAL_INT(7, yt_pacific_hours_behind(utc("2026-07-01T12:00:00Z")));
   TEST_ASSERT_EQUAL_INT(8, yt_pacific_hours_behind(utc("2026-03-08T09:59:59Z")));
   TEST_ASSERT_EQUAL_INT(7, yt_pacific_hours_behind(utc("2026-03-08T10:00:00Z")));
   TEST_ASSERT_EQUAL_INT(7, yt_pacific_hours_behind(utc("2026-11-01T08:59:59Z")));
   TEST_ASSERT_EQUAL_INT(8, yt_pacific_hours_behind(utc("2026-11-01T09:00:00Z")));
}

static void test_pacific_date(void) {
   char d[YT_DATE_LEN];
   yt_pacific_date(utc("2026-12-02T05:00:00Z"), 0, d); /* 21:00 the day before */
   TEST_ASSERT_EQUAL_STRING("2026-12-01", d);
   yt_pacific_date(utc("2026-12-02T08:00:00Z"), 0, d);
   TEST_ASSERT_EQUAL_STRING("2026-12-02", d);
   yt_pacific_date(utc("2026-07-01T06:59:00Z"), 0, d); /* PDT: still June 30 */
   TEST_ASSERT_EQUAL_STRING("2026-06-30", d);
   yt_pacific_date(utc("2026-12-31T20:00:00Z"), 1, d);
   TEST_ASSERT_EQUAL_STRING("2027-01-01", d);
}

static void test_date_math(void) {
   char d[YT_DATE_LEN];
   TEST_ASSERT_EQUAL_INT(0, yt_date_add("2026-12-25", 29, d));
   TEST_ASSERT_EQUAL_STRING("2027-01-23", d);
   TEST_ASSERT_EQUAL_INT(0, yt_date_add("2028-03-01", -1, d));
   TEST_ASSERT_EQUAL_STRING("2028-02-29", d);
   TEST_ASSERT_NOT_EQUAL(0, yt_date_add("2026-13-01", 1, d));
   /* Days a month doesn't have are refused, not rolled over */
   TEST_ASSERT_NOT_EQUAL(0, yt_date_add("2026-11-31", 0, d));
   TEST_ASSERT_NOT_EQUAL(0, yt_date_add("2026-02-29", 0, d));
   TEST_ASSERT_EQUAL_INT(0, yt_date_add("2028-02-29", 0, d));
   TEST_ASSERT_EQUAL_STRING("2028-02-29", d);
   TEST_ASSERT_NOT_EQUAL(0, yt_date_add("yesterday", 1, d));
   int days = 0;
   TEST_ASSERT_EQUAL_INT(0, yt_date_diff("2026-12-20", "2027-01-19", &days));
   TEST_ASSERT_EQUAL_INT(30, days);
   TEST_ASSERT_EQUAL_INT(0, yt_date_diff("2027-01-19", "2026-12-20", &days));
   TEST_ASSERT_EQUAL_INT(-30, days);
}

static void test_rfc3339(void) {
   TEST_ASSERT_EQUAL_INT64(0, (long long)utc("1970-01-01T00:00:00Z"));
   TEST_ASSERT_EQUAL_INT64(1796137445LL, (long long)utc("2026-12-01T15:04:05.123Z"));
   time_t t;
   TEST_ASSERT_NOT_EQUAL(0, yt_parse_rfc3339("2026-12-01", &t));
   TEST_ASSERT_NOT_EQUAL(0, yt_parse_rfc3339(NULL, &t));
}

static void test_duration(void) {
   int s = -1;
   TEST_ASSERT_EQUAL_INT(0, yt_parse_duration("PT1H2M3S", &s));
   TEST_ASSERT_EQUAL_INT(3723, s);
   TEST_ASSERT_EQUAL_INT(0, yt_parse_duration("PT45S", &s));
   TEST_ASSERT_EQUAL_INT(45, s);
   TEST_ASSERT_EQUAL_INT(0, yt_parse_duration("P1DT1H", &s));
   TEST_ASSERT_EQUAL_INT(90000, s);
   TEST_ASSERT_EQUAL_INT(0, yt_parse_duration("PT0S", &s)); /* a live stream in progress */
   TEST_ASSERT_EQUAL_INT(0, s);
   TEST_ASSERT_NOT_EQUAL(0, yt_parse_duration("PT", &s));
   TEST_ASSERT_NOT_EQUAL(0, yt_parse_duration("1H", &s));
   TEST_ASSERT_NOT_EQUAL(0, yt_parse_duration("PT5X", &s));
   TEST_ASSERT_NOT_EQUAL(0, yt_parse_duration("", &s));
}

static void test_video_id(void) {
   char id[YT_VIDEO_ID_LEN + 1];
   TEST_ASSERT_TRUE(yt_extract_video_id("dQw4w9WgXcQ", id));
   TEST_ASSERT_EQUAL_STRING("dQw4w9WgXcQ", id);
   TEST_ASSERT_TRUE(yt_extract_video_id("https://www.youtube.com/watch?v=dQw4w9WgXcQ&t=42s", id));
   TEST_ASSERT_EQUAL_STRING("dQw4w9WgXcQ", id);
   TEST_ASSERT_TRUE(yt_extract_video_id("https://youtu.be/a_b-c1d2e3F?si=x", id));
   TEST_ASSERT_EQUAL_STRING("a_b-c1d2e3F", id);
   TEST_ASSERT_TRUE(yt_extract_video_id("youtube.com/shorts/AbCdEfGhIjK", id));
   TEST_ASSERT_EQUAL_STRING("AbCdEfGhIjK", id);
   TEST_ASSERT_TRUE(
       yt_extract_video_id("https://www.youtube.com/live/AbCdEfGhIjK?feature=share", id));
   TEST_ASSERT_FALSE(yt_extract_video_id("dQw4w9WgXc", id));   /* 10 characters */
   TEST_ASSERT_FALSE(yt_extract_video_id("dQw4w9WgXcQQ", id)); /* 12 characters */
   TEST_ASSERT_FALSE(yt_extract_video_id("https://www.youtube.com/@examplechannel", id));
   TEST_ASSERT_FALSE(yt_extract_video_id("", id));
}

static void test_channel_ref(void) {
   yt_channel_ref_kind_t k;
   char out[128];
   TEST_ASSERT_EQUAL_INT(0, yt_channel_ref("UCabcdefghijklmnopqrstuv", &k, out, sizeof(out)));
   TEST_ASSERT_EQUAL_INT(YT_CHANNEL_REF_ID, k);
   TEST_ASSERT_EQUAL_INT(0, yt_channel_ref(" @examplechannel ", &k, out, sizeof(out)));
   TEST_ASSERT_EQUAL_INT(YT_CHANNEL_REF_HANDLE, k);
   TEST_ASSERT_EQUAL_STRING("@examplechannel", out);
   TEST_ASSERT_EQUAL_INT(0, yt_channel_ref("https://www.youtube.com/@examplechannel/videos", &k,
                                           out, sizeof(out)));
   TEST_ASSERT_EQUAL_INT(YT_CHANNEL_REF_HANDLE, k);
   TEST_ASSERT_EQUAL_STRING("@examplechannel", out);
   /* A copied URL's percent-encoding is undone once (the lookup encodes it) */
   TEST_ASSERT_EQUAL_INT(0, yt_channel_ref("https://www.youtube.com/@caf%C3%A9", &k, out,
                                           sizeof(out)));
   TEST_ASSERT_EQUAL_INT(YT_CHANNEL_REF_HANDLE, k);
   TEST_ASSERT_EQUAL_STRING("@caf\xC3\xA9", out);
   TEST_ASSERT_EQUAL_INT(0, yt_channel_ref("https://www.youtube.com/@a%zz%", &k, out, sizeof(out)));
   TEST_ASSERT_EQUAL_STRING("@a%zz%", out);
   {
      /* 15 encoded 3-byte characters: decoded whole (46 bytes), never a prefix */
      char url[256] = "https://www.youtube.com/@";
      for (int i = 0; i < 15; i++) {
         strcat(url, "%E0%A4%95");
      }
      TEST_ASSERT_EQUAL_INT(0, yt_channel_ref(url, &k, out, sizeof(out)));
      TEST_ASSERT_EQUAL_INT(46, (int)strlen(out));
      /* Too long for the buffer once decoded: refused, not cut */
      char small[20];
      TEST_ASSERT_NOT_EQUAL(0, yt_channel_ref(url, &k, small, sizeof(small)));
   }
   TEST_ASSERT_EQUAL_INT(0,
                         yt_channel_ref("https://youtube.com/channel/UCabcdefghijklmnopqrstuv?x=1",
                                        &k, out, sizeof(out)));
   TEST_ASSERT_EQUAL_INT(YT_CHANNEL_REF_ID, k);
   TEST_ASSERT_EQUAL_STRING("UCabcdefghijklmnopqrstuv", out);
   TEST_ASSERT_EQUAL_INT(0, yt_channel_ref("Example Channel", &k, out, sizeof(out)));
   TEST_ASSERT_EQUAL_INT(YT_CHANNEL_REF_NAME, k);
   TEST_ASSERT_EQUAL_STRING("Example Channel", out);
   TEST_ASSERT_NOT_EQUAL(0, yt_channel_ref("   ", &k, out, sizeof(out)));
}

static void test_content_types(void) {
   TEST_ASSERT_EQUAL_STRING("short", yt_content_type_label("SHORTS"));
   TEST_ASSERT_EQUAL_STRING("long", yt_content_type_label("VIDEO_ON_DEMAND"));
   TEST_ASSERT_EQUAL_STRING("live", yt_content_type_label("LIVE_STREAM"));
   TEST_ASSERT_EQUAL_STRING("unknown", yt_content_type_label("UNSPECIFIED"));
   TEST_ASSERT_EQUAL_STRING("long", yt_content_type_label("videoOnDemand"));
   TEST_ASSERT_EQUAL_STRING("short", yt_content_type_label("shorts"));
   TEST_ASSERT_EQUAL_STRING("live", yt_content_type_label("liveStream"));
   TEST_ASSERT_EQUAL_STRING("unknown", yt_content_type_label(""));
   TEST_ASSERT_TRUE(yt_content_type_unspecified("UNSPECIFIED"));
   TEST_ASSERT_TRUE(yt_content_type_unspecified("creatorContentTypeUnspecified"));
   TEST_ASSERT_FALSE(yt_content_type_unspecified("videoOnDemand"));
   TEST_ASSERT_FALSE(yt_content_type_unspecified(NULL));
   TEST_ASSERT_EQUAL_STRING("live", yt_guess_content_type(30, true));
   TEST_ASSERT_EQUAL_STRING("short?", yt_guess_content_type(180, false));
   TEST_ASSERT_EQUAL_STRING("long", yt_guess_content_type(181, false));
}

static void test_report_table(void) {
   json_object *res = json_tokener_parse(
       "{\"kind\":\"youtubeAnalytics#resultTable\",\"columnHeaders\":["
       "{\"name\":\"day\",\"columnType\":\"DIMENSION\",\"dataType\":\"STRING\"},"
       "{\"name\":\"views\",\"columnType\":\"METRIC\",\"dataType\":\"INTEGER\"},"
       "{\"name\":\"averageViewPercentage\",\"columnType\":\"METRIC\",\"dataType\":\"FLOAT\"}],"
       "\"rows\":[[\"2026-12-01\",120,41.5],[\"2026-12-02\",80,38.25]]}");
   TEST_ASSERT_NOT_NULL(res);
   int c_day, c_views, c_pct, c_none;
   TEST_ASSERT_TRUE(yt_report_col(res, "day", &c_day));
   TEST_ASSERT_TRUE(yt_report_col(res, "views", &c_views));
   TEST_ASSERT_TRUE(yt_report_col(res, "averageViewPercentage", &c_pct));
   TEST_ASSERT_FALSE(yt_report_col(res, "likes", &c_none));
   json_object *rows = yt_report_rows(res);
   TEST_ASSERT_NOT_NULL(rows);
   json_object *r1 = json_object_array_get_idx(rows, 1);
   TEST_ASSERT_EQUAL_STRING("2026-12-02", yt_row_str(r1, c_day));
   TEST_ASSERT_EQUAL_DOUBLE(80.0, yt_row_num(r1, c_views));
   TEST_ASSERT_EQUAL_DOUBLE(38.25, yt_row_num(r1, c_pct));
   TEST_ASSERT_EQUAL_DOUBLE(0.0, yt_row_num(r1, 7));
   TEST_ASSERT_EQUAL_DOUBLE(0.0, yt_row_num(r1, c_day)); /* a string isn't a number */
   json_object_put(res);

   json_object *empty = json_tokener_parse("{\"columnHeaders\":[]}");
   TEST_ASSERT_NULL(yt_report_rows(empty));
   json_object_put(empty);
}

static void test_stats_and_format(void) {
   double odd[] = { 5, 1, 3 };
   TEST_ASSERT_EQUAL_DOUBLE(3.0, yt_median(odd, 3));
   double even[] = { 40, 10, 30, 20 };
   TEST_ASSERT_EQUAL_DOUBLE(25.0, yt_median(even, 4));
   TEST_ASSERT_EQUAL_DOUBLE(0.0, yt_median(NULL, 0));

   char b[16];
   yt_fmt_count(950, b, sizeof(b));
   TEST_ASSERT_EQUAL_STRING("950", b);
   yt_fmt_count(12345, b, sizeof(b));
   TEST_ASSERT_EQUAL_STRING("12.3K", b);
   yt_fmt_count(4100000, b, sizeof(b));
   TEST_ASSERT_EQUAL_STRING("4.1M", b);
   yt_fmt_duration(754, b, sizeof(b));
   TEST_ASSERT_EQUAL_STRING("12:34", b);
   yt_fmt_duration(3723, b, sizeof(b));
   TEST_ASSERT_EQUAL_STRING("1:02:03", b);
}

static const char *REACH_DAY1 =
    "date,channel_id,video_id,video_thumbnail_impressions,video_thumbnail_impressions_ctr\n"
    "20261201,UCx,AAAAAAAAAAA,1000,0.05\n"
    "20261201,UCx,BBBBBBBBBBB,200,0.10\n";
static const char *REACH_DAY2 =
    "date,channel_id,video_id,video_thumbnail_impressions,video_thumbnail_impressions_ctr\r\n"
    "20261202,UCx,AAAAAAAAAAA,3000,0.03\r\n";
static const char *ENDS_DAY1 =
    "date,channel_id,video_id,live_or_on_demand,subscribed_status,country_code,"
    "end_screen_element_type,end_screen_element_id,end_screen_element_clicks,"
    "end_screen_element_impressions,end_screen_element_click_rate\n"
    "20261201,UCx,AAAAAAAAAAA,on_demand,subscribed,US,VIDEO,\"id,with,commas\",4,100,0.04\n"
    "20261201,UCx,AAAAAAAAAAA,on_demand,unsubscribed,CA,CHANNEL,c1,1,50,0.02\n";

static void test_reach_accumulate(void) {
   yt_reach_table_t *t = calloc(1, sizeof(*t));
   TEST_ASSERT_NOT_NULL(t);
   TEST_ASSERT_EQUAL_INT(0, yt_reach_accumulate(REACH_DAY1, NULL, t));
   TEST_ASSERT_EQUAL_INT(0, yt_reach_accumulate(REACH_DAY2, NULL, t));
   TEST_ASSERT_EQUAL_INT(0, yt_reach_accumulate(ENDS_DAY1, NULL, t));
   TEST_ASSERT_EQUAL_INT(2, t->count);
   yt_reach_row_t *a = &t->rows[0];
   TEST_ASSERT_EQUAL_STRING("AAAAAAAAAAA", a->video_id);
   TEST_ASSERT_EQUAL_DOUBLE(4000.0, a->impressions);
   /* (1000 x 5% + 3000 x 3%) / 4000 = 3.5% */
   TEST_ASSERT_DOUBLE_WITHIN(1e-9, 0.035, yt_reach_ctr(t, a));
   TEST_ASSERT_EQUAL_DOUBLE(150.0, a->es_impressions);
   TEST_ASSERT_EQUAL_DOUBLE(5.0, a->es_clicks);
   TEST_ASSERT_DOUBLE_WITHIN(1e-9, 0.10, yt_reach_ctr(t, &t->rows[1]));

   /* One video only. */
   memset(t, 0, sizeof(*t));
   TEST_ASSERT_EQUAL_INT(0, yt_reach_accumulate(REACH_DAY1, "BBBBBBBBBBB", t));
   TEST_ASSERT_EQUAL_INT(1, t->count);
   TEST_ASSERT_EQUAL_DOUBLE(200.0, t->rows[0].impressions);

   /* A CTR column in percent reads the same. */
   memset(t, 0, sizeof(*t));
   TEST_ASSERT_EQUAL_INT(
       0,
       yt_reach_accumulate("video_id,video_thumbnail_impressions,video_thumbnail_impressions_ctr\n"
                           "AAAAAAAAAAA,1000,5.0\nBBBBBBBBBBB,1000,0.5\n",
                           NULL, t));
   TEST_ASSERT_DOUBLE_WITHIN(1e-9, 0.05, yt_reach_ctr(t, &t->rows[0]));
   TEST_ASSERT_DOUBLE_WITHIN(1e-9, 0.005, yt_reach_ctr(t, &t->rows[1]));

   /* One video whose CTR stays under 1 (percent) is still read as percent:
    * the unit comes from every row, not only the video asked about. */
   memset(t, 0, sizeof(*t));
   TEST_ASSERT_EQUAL_INT(
       0,
       yt_reach_accumulate("video_id,video_thumbnail_impressions,video_thumbnail_impressions_ctr\n"
                           "AAAAAAAAAAA,1000,5.0\nBBBBBBBBBBB,1000,0.8\n",
                           "BBBBBBBBBBB", t));
   TEST_ASSERT_EQUAL_INT(1, t->count);
   TEST_ASSERT_DOUBLE_WITHIN(1e-9, 0.008, yt_reach_ctr(t, &t->rows[0]));
   TEST_ASSERT_EQUAL_DOUBLE(1000.0, t->total.impressions);

   /* Totals keep every row when the per-video list is full. */
   memset(t, 0, sizeof(*t));
   t->count = YT_REACH_MAX_VIDEOS; /* as if 512 other videos were held */
   TEST_ASSERT_EQUAL_INT(0, yt_reach_accumulate(REACH_DAY1, NULL, t));
   TEST_ASSERT_EQUAL_INT(YT_REACH_MAX_VIDEOS, t->count);
   TEST_ASSERT_EQUAL_DOUBLE(1200.0, t->total.impressions);
   /* (1000 x 5% + 200 x 10%) / 1200 */
   TEST_ASSERT_DOUBLE_WITHIN(1e-9, 70.0 / 1200.0, yt_reach_ctr(t, &t->total));

   /* Some other report: refused. */
   TEST_ASSERT_NOT_EQUAL(0, yt_reach_accumulate("date,channel_id,views\n1,2,3\n", NULL, t));
   TEST_ASSERT_NOT_EQUAL(0, yt_reach_accumulate("", NULL, t));
   free(t);
}

int main(void) {
   UNITY_BEGIN();
   RUN_TEST(test_pacific_offset);
   RUN_TEST(test_pacific_date);
   RUN_TEST(test_date_math);
   RUN_TEST(test_rfc3339);
   RUN_TEST(test_duration);
   RUN_TEST(test_video_id);
   RUN_TEST(test_channel_ref);
   RUN_TEST(test_content_types);
   RUN_TEST(test_report_table);
   RUN_TEST(test_stats_and_format);
   RUN_TEST(test_reach_accumulate);
   return UNITY_END();
}
