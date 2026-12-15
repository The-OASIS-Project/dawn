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
 * A recurring event's occurrences within a window, with bounded work.
 */

#include "tools/calendar_rrule.h"

#include <libical/ical.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "core/tz.h"
#include "dawn_error.h"
#include "logging.h"

/* Recurrence steps libical may walk to reach the window for a rule with a
 * COUNT (which has to be counted from its start).  Its inner loop tries every
 * period, matching or not, so this bounds that work too. */
#define CALENDAR_RRULE_MAX_PERIODS 100000

/* Most recurrence steps taken for one event, counting the ones before the
 * window (a COUNT rule starting long before it). */
#define CALENDAR_RRULE_MAX_STEPS 10000

/* Candidate times libical may try for one event whose dates are limited: each
 * listed hour, minute and second of each day (each minute and second of each
 * hour, for an hourly rule) it walks.  libical tries about
 * 500,000 a second on a Jetson AGX Orin, so this is about half a second for a
 * rule whose dates never match (each time rejected inside one step). */
#define CALENDAR_RRULE_MAX_CANDIDATES 250000

/* A period's approximate length in seconds (months and years rounded down,
 * which only overestimates the count). */
static long period_seconds(icalrecurrencetype_frequency freq) {
   switch (freq) {
      case ICAL_HOURLY_RECURRENCE:
         return 3600;
      case ICAL_DAILY_RECURRENCE:
         return 86400;
      case ICAL_WEEKLY_RECURRENCE:
         return 7 * 86400;
      case ICAL_MONTHLY_RECURRENCE:
         return 28 * 86400;
      default:
         return 365 * 86400;
   }
}

/* Entries in a libical BY* list (ICAL_RECURRENCE_ARRAY_MAX ends it). */
static int by_count(const short *list, int size) {
   int n = 0;
   while (n < size && list[n] != ICAL_RECURRENCE_ARRAY_MAX)
      n++;
   return n;
}

/* Whether a BY* list is filled to libical's array size (for seconds, minutes,
 * hours and months only repeated values can).
 * libical writes the end marker after a list's last entry, so a full list's
 * marker lands on the next list's first entry: that list then reads as absent
 * here, while libical puts the start's value back in that one entry and walks
 * the rest, unbounded by the estimates below. */
static bool by_overfilled(const struct icalrecurrencetype *r) {
   return by_count(r->by_second, ICAL_BY_SECOND_SIZE) == ICAL_BY_SECOND_SIZE ||
          by_count(r->by_minute, ICAL_BY_MINUTE_SIZE) == ICAL_BY_MINUTE_SIZE ||
          by_count(r->by_hour, ICAL_BY_HOUR_SIZE) == ICAL_BY_HOUR_SIZE ||
          by_count(r->by_day, ICAL_BY_DAY_SIZE) == ICAL_BY_DAY_SIZE ||
          by_count(r->by_month_day, ICAL_BY_MONTHDAY_SIZE) == ICAL_BY_MONTHDAY_SIZE ||
          by_count(r->by_year_day, ICAL_BY_YEARDAY_SIZE) == ICAL_BY_YEARDAY_SIZE ||
          by_count(r->by_week_no, ICAL_BY_WEEKNO_SIZE) == ICAL_BY_WEEKNO_SIZE ||
          by_count(r->by_month, ICAL_BY_MONTH_SIZE) == ICAL_BY_MONTH_SIZE ||
          by_count(r->by_set_pos, ICAL_BY_SETPOS_SIZE) == ICAL_BY_SETPOS_SIZE;
}

/* Empties a libical BY* list.  Every entry: libical 3.0 still reads a list
 * whose first entry alone is the end marker. */
static void by_clear(short *list, int size) {
   for (int n = 0; n < size; n++)
      list[n] = ICAL_RECURRENCE_ARRAY_MAX;
}

/* Periods (years, or months for a monthly rule ×12) the probe looks through:
 * the Gregorian calendar's dates and weekdays line up the same way every 28
 * years within a century. */
#define CALENDAR_RRULE_PROBE_YEARS 28

static bool leap_year(int y) {
   return (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;
}

static int month_length(int y, int m) {
   static const int days[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
   return m == 2 && leap_year(y) ? 29 : days[m - 1];
}

/* 1 = Sunday .. 7 = Saturday, as libical numbers weekdays. */
static int weekday_of(int y, int m, int d) {
   static const int t[12] = { 0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4 };
   if (m < 3)
      y--;
   return (y + y / 4 - y / 100 + y / 400 + t[m - 1] + d) % 7 + 1;
}

static bool in_by(const short *list, int size, int value) {
   for (int k = 0; k < size && list[k] != ICAL_RECURRENCE_ARRAY_MAX; k++) {
      if (list[k] == value)
         return true;
   }
   return false;
}

/* Whether a day of the month or year, counted from the start (@p n of
 * @p len), is listed in @p list as a positive or a from-the-end number. */
static bool in_by_signed(const short *list, int size, int n, int len) {
   return in_by(list, size, n) || in_by(list, size, n - len - 1);
}

/* Whether date y-m-d passes a monthly or yearly rule's date filters. */
static bool date_matches(const struct icalrecurrencetype *r,
                         struct icaltimetype first,
                         int y,
                         int m,
                         int d) {
   const bool monthly = r->freq == ICAL_MONTHLY_RECURRENCE;
   const int n_month = by_count(r->by_month, ICAL_BY_MONTH_SIZE);
   const int n_mday = by_count(r->by_month_day, ICAL_BY_MONTHDAY_SIZE);
   const int n_yday = by_count(r->by_year_day, ICAL_BY_YEARDAY_SIZE);
   const int n_day = by_count(r->by_day, ICAL_BY_DAY_SIZE);
   if (n_month && !in_by(r->by_month, ICAL_BY_MONTH_SIZE, m))
      return false;
   const int mlen = month_length(y, m);
   if (n_mday && !in_by_signed(r->by_month_day, ICAL_BY_MONTHDAY_SIZE, d, mlen))
      return false;
   int yday = d;
   for (int k = 1; k < m; k++)
      yday += month_length(y, k);
   const int ylen = leap_year(y) ? 366 : 365;
   if (n_yday && !in_by_signed(r->by_year_day, ICAL_BY_YEARDAY_SIZE, yday, ylen))
      return false;
   if (n_day) {
      /* A position counts within the month (monthly, or yearly in listed
       * months) or the year. */
      const bool in_month = monthly || n_month;
      const int n = in_month ? d : yday;
      const int len = in_month ? mlen : ylen;
      const int wd = weekday_of(y, m, d);
      bool any = false;
      for (int k = 0; k < n_day && !any; k++) {
         const int pos = icalrecurrencetype_day_position(r->by_day[k]);
         if ((int)icalrecurrencetype_day_day_of_week(r->by_day[k]) != wd)
            continue;
         any = pos == 0 || (pos > 0 && (n - 1) / 7 + 1 == pos) ||
               (pos < 0 && (len - n) / 7 + 1 == -pos);
      }
      if (!any)
         return false;
   }
   /* With no day filters, the rule repeats on its first date's day (and,
    * yearly with no months listed, month). */
   if (!n_mday && !n_yday && !n_day)
      return d == first.day && (monthly || n_month || m == first.month);
   return true;
}

/* Whether a monthly or yearly rule has a date in the periods it repeats in
 * (INTERVAL apart from its first), within CALENDAR_RRULE_PROBE_YEARS from
 * @p from_year: libical searches for a match out to year 20000 (with ICU),
 * seconds for a monthly or yearly rule that never matches, so one is refused
 * here first.  Exact for month, day of month or year, weekday and position,
 * and BYSETPOS (against each period's dates times its hours, minutes and
 * seconds); a rule with BYWEEKNO, or with both BYYEARDAY and BYMONTHDAY, is
 * taken as possible. */
static bool rule_has_a_date(const struct icalrecurrencetype *r,
                            struct icaltimetype first,
                            int from_year) {
   if (r->freq != ICAL_MONTHLY_RECURRENCE && r->freq != ICAL_YEARLY_RECURRENCE)
      return true;
   if (by_count(r->by_week_no, ICAL_BY_WEEKNO_SIZE) ||
       (by_count(r->by_year_day, ICAL_BY_YEARDAY_SIZE) &&
        by_count(r->by_month_day, ICAL_BY_MONTHDAY_SIZE)))
      return true;
   const bool monthly = r->freq == ICAL_MONTHLY_RECURRENCE;
   const int interval = r->interval > 0 ? r->interval : 1;
   const int n_hour = by_count(r->by_hour, ICAL_BY_HOUR_SIZE);
   const int n_minute = by_count(r->by_minute, ICAL_BY_MINUTE_SIZE);
   const int n_second = by_count(r->by_second, ICAL_BY_SECOND_SIZE);
   const int per_date = (n_hour ? n_hour : 1) * (n_minute ? n_minute : 1) *
                        (n_second ? n_second : 1);
   const int n_setpos = by_count(r->by_set_pos, ICAL_BY_SETPOS_SIZE);
   int need = n_setpos ? INT_MAX : 1; /* candidates a period needs */
   for (int k = 0; k < n_setpos; k++) {
      if (r->by_set_pos[k] != 0 && abs(r->by_set_pos[k]) < need)
         need = abs(r->by_set_pos[k]);
   }

   /* Periods counted in months (monthly) or years from the first date. */
   const long first_p = monthly ? (long)first.year * 12 + first.month - 1 : first.year;
   const long from_p = monthly ? (long)from_year * 12 : from_year;
   long p = first_p;
   if (from_p > first_p)
      p += (from_p - first_p + interval - 1) / interval * interval;
   const int periods = CALENDAR_RRULE_PROBE_YEARS * (monthly ? 12 : 1);
   for (int j = 0; j < periods; j++, p += interval) {
      const int y = (int)(monthly ? p / 12 : p);
      if (y > 9999)
         return true; /* past what it can check: libical bounds this itself */
      long dates = 0;
      for (int m = monthly ? (int)(p % 12) + 1 : 1; m <= (monthly ? (int)(p % 12) + 1 : 12); m++) {
         for (int d = 1; d <= month_length(y, m); d++)
            dates += date_matches(r, first, y, m, d);
      }
      if (dates * per_date >= need)
         return true;
   }
   return false;
}

time_t calendar_rrule_wall(const struct icaltimetype *t) {
   struct tm tm = { 0 };
   tm.tm_year = t->year - 1900;
   tm.tm_mon = t->month - 1;
   tm.tm_mday = t->day;
   tm.tm_hour = t->hour;
   tm.tm_min = t->minute;
   tm.tm_sec = t->second;
   return timegm(&tm);
}

/* The zone a timed event repeats in: @p tzid's, else UTC. */
static icaltimezone *repeat_zone(const char *tzid) {
   icaltimezone *zone = tz_lookup(tzid);
   return zone ? zone : icaltimezone_get_utc_timezone();
}

/* calendar_rrule_expand for a parsed rule (@p recur is changed: UNTIL). */
static int expand_parsed(const char *rrule,
                         struct icalrecurrencetype recur,
                         time_t dtstart,
                         const char *tzid,
                         bool all_day,
                         const char *start_date,
                         int duration,
                         time_t range_start,
                         time_t range_end,
                         calendar_rrule_emit_fn emit,
                         void *ctx,
                         int *count_out) {
   /* The rule comes from the calendar's server, so libical's work on it must
    * stay bounded whatever it says.  Refused here and below:
    * - repeating every second or minute: no calendar app makes it, and libical
    *   tries every second (or minute) between matches;
    * - a non-Gregorian calendar scale (RSCALE), whose search may never end;
    * - a BY list filled to libical's array size (by_overfilled);
    * - an all-day event repeating hourly (no app makes one): libical doesn't
    *   move a date by hours, so one step could walk every hour since its
    *   first day;
    * - a monthly or yearly rule picking by position (BYSETPOS) among several
    *   listed times: libical finds none and searches to its own limit, over a
    *   second whatever the window, and no app writes the pair (one time per
    *   date, as "the last weekday at 9:00", is picked among dates and kept);
    * - dates that can never occur (rule_has_a_date);
    * - a COUNT rule starting too long before the window (counted from there);
    * - a rule with limited dates and more listed times than libical can try
    *   quickly in the days it walks.
    * Times of day listed on an all-day event (RFC 5545 forbids them with a
    * date start) are ignored: the event repeats on its dates. */
   if (recur.freq == ICAL_NO_RECURRENCE || recur.freq == ICAL_SECONDLY_RECURRENCE ||
       recur.freq == ICAL_MINUTELY_RECURRENCE || recur.rscale || by_overfilled(&recur))
      return FAILURE;
   if (all_day && recur.freq == ICAL_HOURLY_RECURRENCE)
      return FAILURE;
   if (all_day) {
      by_clear(recur.by_hour, ICAL_BY_HOUR_SIZE);
      by_clear(recur.by_minute, ICAL_BY_MINUTE_SIZE);
      by_clear(recur.by_second, ICAL_BY_SECOND_SIZE);
   }
   const int n_hour = by_count(recur.by_hour, ICAL_BY_HOUR_SIZE);
   const int n_minute = by_count(recur.by_minute, ICAL_BY_MINUTE_SIZE);
   const int n_second = by_count(recur.by_second, ICAL_BY_SECOND_SIZE);
   const int n_setpos = by_count(recur.by_set_pos, ICAL_BY_SETPOS_SIZE);
   if (n_setpos && (n_hour > 1 || n_minute > 1 || n_second > 1) &&
       (recur.freq == ICAL_MONTHLY_RECURRENCE || recur.freq == ICAL_YEARLY_RECURRENCE))
      return FAILURE;

   icaltimezone *utc = icaltimezone_get_utc_timezone();
   /* Repeat in the event's own zone, so a weekly 10:00 stays at 10:00 across a
    * daylight-saving change. */
   icaltimezone *zone = all_day ? utc : repeat_zone(tzid);
   struct icaltimetype first;
   if (all_day) {
      first = icaltime_from_string(start_date && start_date[0] ? start_date : "19700101");
      first.is_date = 1;
   } else {
      first = icaltime_from_timet_with_zone(dtstart, 0, zone);
   }
   const time_t first_t = tz_from_wall(zone, calendar_rrule_wall(&first));
   struct tm window_tm;
   gmtime_r(&range_start, &window_tm);
   if (!rule_has_a_date(&recur, first, window_tm.tm_year + 1900))
      return FAILURE;
   const long period = period_seconds(recur.freq) * (recur.interval > 0 ? recur.interval : 1);

   /* Nothing after the window matters, and ending the rule there bounds the
    * search libical runs inside each step (for hourly and daily rules: it
    * checks UNTIL only between periods for the others). */
   if (icaltime_is_null_time(recur.until) ||
       icaltime_as_timet_with_zone(recur.until, utc) > range_end)
      recur.until = icaltime_from_timet_with_zone(range_end, all_day, utc);

   /* A long occurrence still overlapping the window started before it, but no
    * earlier than the window is long: a huge duration mustn't move the start. */
   const time_t lookback = (time_t)duration < range_end - range_start ? (time_t)duration
                                                                      : range_end - range_start;
   const time_t window_start = range_start - lookback;
   if (recur.count > 0 && window_start > first_t &&
       (window_start - first_t) / period > CALENDAR_RRULE_MAX_PERIODS) {
      OLOG_WARNING("calendar: RRULE '%s' starts too long before the window", rrule);
      return FAILURE;
   }
   /* libical tries every listed time of every day (or hour) it walks, and a
    * time the rule's date parts reject isn't a step: a rule whose dates never
    * or rarely match does all of them inside one step, past the step cap (a
    * weekly, monthly or yearly rule too: BYMONTH is checked after the times).
    * An hourly rule's BYHOUR only limits; below it, each list multiplies.
    * With no date part every period matches and the occurrence cap ends the
    * walk at once; so does a weekly rule limited only to its weekdays. */
   const bool on_days = by_count(recur.by_day, ICAL_BY_DAY_SIZE) > 0;
   const bool dated = n_setpos || by_count(recur.by_month, ICAL_BY_MONTH_SIZE) ||
                      by_count(recur.by_month_day, ICAL_BY_MONTHDAY_SIZE) ||
                      by_count(recur.by_year_day, ICAL_BY_YEARDAY_SIZE) ||
                      by_count(recur.by_week_no, ICAL_BY_WEEKNO_SIZE) ||
                      (on_days && recur.freq != ICAL_WEEKLY_RECURRENCE);
   const time_t walk_from = recur.count > 0 || first_t > window_start ? first_t : window_start;
   const time_t walk_to = icaltime_as_timet_with_zone(recur.until, utc);
   const bool hourly = recur.freq == ICAL_HOURLY_RECURRENCE;
   const long long unit = hourly ? 3600 : 86400;
   /* One period more: libical may try a whole period that began earlier. */
   const long long units = (walk_to > walk_from ? (long long)(walk_to - walk_from) / unit : 0) +
                           period_seconds(recur.freq) / unit + 1;
   const long long per_unit = (long long)(n_hour && !hourly ? n_hour : 1) *
                              (n_minute ? n_minute : 1) * (n_second ? n_second : 1);
   if (dated && units > CALENDAR_RRULE_MAX_CANDIDATES / per_unit) {
      OLOG_WARNING("calendar: RRULE '%s' lists too many times to try", rrule);
      return FAILURE;
   }
   /* A weekly rule repeating every few weeks, started at the window in a week
    * it skips, makes libical start from its first week instead: inside one
    * step it walks every listed time of every listed weekday of each week it
    * repeats in since then.  Which weeks the window starts in changes as the
    * window moves, so this is counted whatever the week. */
   if (recur.freq == ICAL_WEEKLY_RECURRENCE && recur.interval > 1 && recur.count == 0 &&
       window_start > first_t) {
      const long long weeks = (long long)(window_start - first_t) / period + 1;
      const long long days = on_days ? by_count(recur.by_day, ICAL_BY_DAY_SIZE) : 1;
      if (weeks * days > CALENDAR_RRULE_MAX_CANDIDATES / per_unit) {
         OLOG_WARNING("calendar: RRULE '%s' lists too many times to try since it began", rrule);
         return FAILURE;
      }
   }

   /* An hourly rule with no COUNT starts at the window, moved by whole periods
    * of wall-clock hours (what it steps on) so its hours stay where they were
    * across a daylight-saving change (set_start re-aligns them); one period
    * short, so the change can't put the start past the window's. */
   if (recur.count == 0 && recur.freq == ICAL_HOURLY_RECURRENCE && window_start > first_t) {
      const struct icaltimetype ws = icaltime_from_timet_with_zone(window_start, 0, zone);
      const time_t periods = (calendar_rrule_wall(&ws) - calendar_rrule_wall(&first)) / period - 1;
      if (periods > 0)
         icaltime_adjust(&first, 0, (int)(periods * (period / 3600)), 0, 0);
   }

   icalrecur_iterator *iter = icalrecur_iterator_new(recur, first);
   if (!iter)
      return SUCCESS; /* a rule that can never occur */

   /* Any other rule with no COUNT starts at the window too (with a COUNT, the
    * occurrences before it are what is counted). */
   if (recur.count == 0 && recur.freq != ICAL_HOURLY_RECURRENCE && window_start > first_t &&
       !icalrecur_iterator_set_start(iter,
                                     icaltime_from_timet_with_zone(window_start, all_day, zone))) {
      icalrecur_iterator_free(iter);
      return SUCCESS; /* nothing left in the window */
   }

   int count = 0;
   int steps = 0;
   for (struct icaltimetype next = icalrecur_iterator_next(iter);
        !icaltime_is_null_time(next) && count < CALENDAR_RRULE_MAX_OCCURRENCES;
        next = icalrecur_iterator_next(iter)) {
      if (++steps > CALENDAR_RRULE_MAX_STEPS) {
         OLOG_WARNING("calendar: RRULE '%s' stopped after %d steps", rrule, steps - 1);
         if (count == 0) {
            /* Never reached the window: refused, not "no occurrences". */
            icalrecur_iterator_free(iter);
            return FAILURE;
         }
         break;
      }
      const time_t start = tz_from_wall(zone, calendar_rrule_wall(&next));
      if (start + duration < range_start)
         continue;
      if (start > range_end)
         break;
      emit(start, ctx);
      count++;
   }
   icalrecur_iterator_free(iter);
   *count_out = count;
   return SUCCESS;
}

int calendar_rrule_expand(const char *rrule,
                          time_t dtstart,
                          const char *tzid,
                          bool all_day,
                          const char *start_date,
                          int duration,
                          time_t range_start,
                          time_t range_end,
                          calendar_rrule_emit_fn emit,
                          void *ctx,
                          int *count_out) {
   *count_out = 0;
   struct icalrecurrencetype recur = icalrecurrencetype_from_string(rrule);
   const int rc = expand_parsed(rrule, recur, dtstart, tzid, all_day, start_date, duration,
                                range_start, range_end, emit, ctx, count_out);
   /* libical copies an RSCALE value into the rule and leaves it to the caller. */
   free(recur.rscale);
   return rc;
}
