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
 * The [phone] rate limits and log retention: their parse, clamp and write as
 * one unit (so a settings save writes back every key the parser reads), and
 * the sliding-window check that enforces a limit.  Dependency-light (toml
 * only) so the round trip is testable without the phone service.
 */

#ifndef PHONE_LIMITS_H
#define PHONE_LIMITS_H

#include <stdbool.h>
#include <stdio.h>
#include <time.h>

#include "toml.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The per-minute limits' window: rate_limit_*_per_min count the last minute. */
#define PHONE_RATE_MINUTE_SEC 60
/* The daily SMS limit's window: rate_limit_sms_per_day counts the last 24 hours. */
#define PHONE_RATE_DAY_SEC (24 * 60 * 60)

/* Window capacities: a limit can't exceed the timestamps its window keeps. */
#define PHONE_CALLS_PER_MIN_MAX 16
#define PHONE_SMS_PER_MIN_MAX 64
#define PHONE_SMS_PER_DAY_MAX 256

#define PHONE_CALLS_PER_MIN_DEFAULT 3
#define PHONE_SMS_PER_MIN_DEFAULT 10
#define PHONE_SMS_PER_DAY_DEFAULT 30

/* 0 keeps logs forever: call and SMS history is deleted only when the owner sets
 * a retention. */
#define PHONE_RETENTION_DAYS_DEFAULT 0

typedef struct {
   int sms_per_min;             /* rate_limit_sms_per_min */
   int calls_per_min;           /* rate_limit_calls_per_min */
   int sms_per_day;             /* rate_limit_sms_per_day */
   int sms_retention_days;      /* 0 = keep */
   int call_log_retention_days; /* 0 = keep */
} phone_limits_t;

/**
 * @brief The built-in limits.
 * @return The defaults.
 */
phone_limits_t phone_limits_default(void);

/**
 * @brief Bring each value into range (a limit 1..its window capacity, a retention
 *        0 or more).
 * @param limits Limits to clamp in place (NULL: nothing).
 */
void phone_limits_clamp(phone_limits_t *limits);

/**
 * @brief Overlay the keys present in @p table onto @p out, then clamp.
 * @param table The [phone] table (NULL: nothing changes).
 * @param out   Limits to overlay (start from phone_limits_default()).
 */
void phone_limits_parse(const toml_table_t *table, phone_limits_t *out);

/**
 * @brief Write every key phone_limits_parse() reads, inside an already-emitted
 *        [phone] section.
 * @param fp     Open dawn.toml being written.
 * @param limits Limits to write.
 */
void phone_limits_write(FILE *fp, const phone_limits_t *limits);

/**
 * @brief Sliding-window rate check: allow and record an action at @p now when
 *        fewer than @p max_count were recorded in the last @p window_sec.
 *
 * @param timestamps Ring of @p capacity recorded times.
 * @param count      Actions recorded so far (the ring's write position).
 * @param capacity   Slots in @p timestamps.
 * @param max_count  Actions allowed per window.
 * @param window_sec Window length in seconds.
 * @param now        Time of this action.
 * @return true when allowed (and recorded); false when over the limit, or on a
 *         NULL @p timestamps / @p count or a zero @p capacity.
 */
bool phone_rate_allow(time_t *timestamps,
                      unsigned int *count,
                      unsigned int capacity,
                      int max_count,
                      int window_sec,
                      time_t now);

/* An answer that never connects or ends is given up after this: DAWN waits 5 s
 * for the modem daemon's ack, and a real answer connects seconds after it. */
#define PHONE_ANSWER_TIMEOUT_SEC 30

/**
 * @brief Whether an answer has waited too long to connect
 *
 * @param answering Whether the call is still waiting to connect
 * @param since     Monotonic second the answer was sent; 0 once call audio has
 *                  started, which proves it connected
 * @param now       Monotonic second now
 * @return true when the answer should be given up
 */
bool phone_answer_timed_out(bool answering, time_t since, time_t now);

#ifdef __cplusplus
}
#endif

#endif /* PHONE_LIMITS_H */
