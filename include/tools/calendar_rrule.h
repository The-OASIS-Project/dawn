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

#ifndef CALENDAR_RRULE_H
#define CALENDAR_RRULE_H

#include <stdbool.h>
#include <time.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Most occurrences one event yields. */
#define CALENDAR_RRULE_MAX_OCCURRENCES 500

struct icaltimetype;

/**
 * @brief @p t's local date and time as seconds (its fields read as UTC): the
 *        clock reading tz_from_wall() converts, and an hourly rule steps on.
 */
time_t calendar_rrule_wall(const struct icaltimetype *t);

/** Receives one occurrence's start (UTC) and the caller's @p ctx. */
typedef void (*calendar_rrule_emit_fn)(time_t start, void *ctx);

/**
 * @brief Call @p emit for each occurrence of @p rrule that overlaps
 *        [@p range_start, @p range_end], in order, at most
 *        CALENDAR_RRULE_MAX_OCCURRENCES
 *
 * A timed event repeats in its own zone (@p tzid), so a weekly 10:00 stays at
 * 10:00 across a daylight-saving change; a zone libical doesn't have built in
 * repeats in UTC.
 *
 * The rule comes from the calendar's server (and a shared calendar from its
 * owner), so the work is bounded whatever it says: a rule with no COUNT
 * starts at the window, every rule ends at it, a COUNT rule starting too long
 * before it is refused, and rules libical can search for seconds or forever
 * are refused: every second or minute, a non-Gregorian RSCALE, a BY list
 * filled to libical's limit, filters that
 * can never match (a sixth Monday, February 30th), an all-day event repeating
 * hourly, a monthly or yearly rule picking by position among several listed
 * times, a rule with limited dates and more listed hours, minutes and
 * seconds than can be tried quickly in the window, and a weekly rule
 * repeating every few weeks with more listed days and times since its start
 * than can be tried quickly.  RFC 5545 allows those,
 * but no calendar app makes them.  Times of day listed on an all-day event
 * are ignored.
 *
 * @param rrule       RFC 5545 RRULE value
 * @param dtstart     First start (UTC); ignored for an all-day event
 * @param tzid        The event's IANA zone, or NULL/empty for UTC
 * @param all_day     Whether the event is all-day
 * @param start_date  The all-day event's first date, YYYY-MM-DD
 * @param duration    Each occurrence's length, seconds (> 0)
 * @param range_start Window start (UTC)
 * @param range_end   Window end (UTC)
 * @param emit        Called with each occurrence's start
 * @param ctx         Passed to @p emit
 * @param count_out   Receives the occurrences emitted
 * @return SUCCESS, or FAILURE for a rule libical can't read or that is
 *         refused (nothing is emitted)
 */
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
                          int *count_out);

#ifdef __cplusplus
}
#endif

#endif /* CALENDAR_RRULE_H */
