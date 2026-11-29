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
 * The [phone] rate limits and log retention (see phone_limits.h).
 */

#include "tools/phone_limits.h"

#include <stdint.h>

phone_limits_t phone_limits_default(void) {
   phone_limits_t l = {
      .sms_per_min = PHONE_SMS_PER_MIN_DEFAULT,
      .calls_per_min = PHONE_CALLS_PER_MIN_DEFAULT,
      .sms_per_day = PHONE_SMS_PER_DAY_DEFAULT,
      .sms_retention_days = PHONE_RETENTION_DAYS_DEFAULT,
      .call_log_retention_days = PHONE_RETENTION_DAYS_DEFAULT,
   };
   return l;
}

static int clamp_int(int v, int lo, int hi) {
   return v < lo ? lo : (v > hi ? hi : v);
}

void phone_limits_clamp(phone_limits_t *limits) {
   if (!limits) {
      return;
   }
   limits->sms_per_min = clamp_int(limits->sms_per_min, 1, PHONE_SMS_PER_MIN_MAX);
   limits->calls_per_min = clamp_int(limits->calls_per_min, 1, PHONE_CALLS_PER_MIN_MAX);
   limits->sms_per_day = clamp_int(limits->sms_per_day, 1, PHONE_SMS_PER_DAY_MAX);
   if (limits->sms_retention_days < 0) {
      limits->sms_retention_days = 0;
   }
   if (limits->call_log_retention_days < 0) {
      limits->call_log_retention_days = 0;
   }
}

/* An int key, bounded to int before the clamp sees it. */
static void parse_int(const toml_table_t *table, const char *key, int *out) {
   toml_datum_t d = toml_int_in(table, key);
   if (!d.ok) {
      return;
   }
   if (d.u.i < INT32_MIN) {
      *out = INT32_MIN;
   } else if (d.u.i > INT32_MAX) {
      *out = INT32_MAX;
   } else {
      *out = (int)d.u.i;
   }
}

void phone_limits_parse(const toml_table_t *table, phone_limits_t *out) {
   if (!table || !out) {
      return;
   }
   parse_int(table, "rate_limit_sms_per_min", &out->sms_per_min);
   parse_int(table, "rate_limit_calls_per_min", &out->calls_per_min);
   parse_int(table, "rate_limit_sms_per_day", &out->sms_per_day);
   parse_int(table, "sms_retention_days", &out->sms_retention_days);
   parse_int(table, "call_log_retention_days", &out->call_log_retention_days);
   phone_limits_clamp(out);
}

void phone_limits_write(FILE *fp, const phone_limits_t *limits) {
   if (!fp || !limits) {
      return;
   }
   fprintf(fp, "rate_limit_sms_per_min = %d\n", limits->sms_per_min);
   fprintf(fp, "rate_limit_calls_per_min = %d\n", limits->calls_per_min);
   fprintf(fp, "rate_limit_sms_per_day = %d\n", limits->sms_per_day);
   fprintf(fp, "sms_retention_days = %d\n", limits->sms_retention_days);
   fprintf(fp, "call_log_retention_days = %d\n", limits->call_log_retention_days);
}

bool phone_answer_timed_out(bool answering, time_t since, time_t now) {
   return answering && since != 0 && now - since >= PHONE_ANSWER_TIMEOUT_SEC;
}

bool phone_rate_allow(time_t *timestamps,
                      unsigned int *count,
                      unsigned int capacity,
                      int max_count,
                      int window_sec,
                      time_t now) {
   if (!timestamps || !count || capacity == 0) {
      return false;
   }
   time_t cutoff = now - window_sec;

   unsigned int scan = (*count < capacity) ? *count : capacity;
   int active = 0;
   for (unsigned int i = 0; i < scan; i++) {
      if (timestamps[i] >= cutoff) {
         active++;
      }
   }
   if (active >= max_count) {
      return false;
   }

   timestamps[*count % capacity] = now;
   (*count)++;
   return true;
}
