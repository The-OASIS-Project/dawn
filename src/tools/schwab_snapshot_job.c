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
 * The daily portfolio snapshot — see schwab_snapshot_job.h.  Native, not an
 * LLM-scheduled task: a scheduled task's tool output is discarded, and the
 * write must not depend on a model.
 */

#include "tools/schwab_snapshot_job.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "config/config_env.h" /* config_write_toml_string */
#include "core/attention/attention.h"
#include "core/market_hours.h"
#include "core/missed_notifications_db.h"
#include "dawn_error.h"
#include "logging.h"
#include "toml.h"
#include "tools/schwab_service.h"
#include "tools/schwab_snapshot.h"

/* The earliest run time: the regular session's 16:00 ET close.  An earlier
 * time (often a local time mistaken for Eastern) would record mid-session
 * values as the day's close. */
#define SNAPSHOT_EARLIEST_MINUTE (16 * 60)
#define SNAPSHOT_DEFAULT_MINUTE (16 * 60 + 30)

/* A user whose snapshot failed is tried again this long after. */
#define SNAPSHOT_RETRY_GAP_SEC 3600

/* Accounts whose cash flows one snapshot reads. */
#define SNAPSHOT_MAX_FLOWS 16

schwab_snapshot_config_t g_schwab_snapshot_config = {
   .snapshot_enabled = true,
   .snapshot_minute = SNAPSHOT_DEFAULT_MINUTE,
};

/* ===== [stocks] config ===== */

void schwab_snapshot_config_parse(toml_table_t *table, void *config) {
   schwab_snapshot_config_t *cfg = config;
   if (!table) {
      return;
   }
   toml_datum_t enabled = toml_bool_in(table, "snapshot_enabled");
   if (enabled.ok) {
      cfg->snapshot_enabled = enabled.u.b != 0;
   }
   toml_datum_t time_str = toml_string_in(table, "snapshot_time");
   if (!time_str.ok) {
      return;
   }
   char *val = time_str.u.s;
   int h = -1, m = -1;
   char tail = 0;
   if (sscanf(val, "%d:%d%c", &h, &m, &tail) != 2 || h < 0 || h > 23 || m < 0 || m > 59) {
      OLOG_WARNING("[stocks] snapshot_time \"%s\" isn't HH:MM; keeping %02d:%02d", val,
                   cfg->snapshot_minute / 60, cfg->snapshot_minute % 60);
   } else if (h * 60 + m < SNAPSHOT_EARLIEST_MINUTE) {
      OLOG_WARNING("[stocks] snapshot_time %s is before the 16:00 US/Eastern close; using 16:00",
                   val);
      cfg->snapshot_minute = SNAPSHOT_EARLIEST_MINUTE;
   } else {
      cfg->snapshot_minute = h * 60 + m;
   }
   free(val);
}

void schwab_snapshot_config_write(void *fp, const void *config) {
   const schwab_snapshot_config_t *cfg = config;
   char hhmm[8];
   snprintf(hhmm, sizeof(hhmm), "%02d:%02d", cfg->snapshot_minute / 60, cfg->snapshot_minute % 60);
   fprintf(fp, "snapshot_enabled = %s\n", cfg->snapshot_enabled ? "true" : "false");
   config_write_toml_string(fp, "snapshot_time", hhmm);
}

/* ===== the daily run ===== */

static const char *rc_reason(schwab_rc_t rc) {
   switch (rc) {
      case SCHWAB_RC_AUTH:
         return "Schwab refused the login or the link expired; re-link with 'dawn-admin schwab "
                "auth'";
      case SCHWAB_RC_NOT_LINKED:
         return "the Schwab account isn't linked";
      case SCHWAB_RC_RATE_LIMITED:
         return "Schwab's rate limit was reached";
      case SCHWAB_RC_HTTP:
         return "Schwab couldn't be reached";
      case SCHWAB_RC_TOO_LARGE:
      case SCHWAB_RC_ERROR:
      case SCHWAB_RC_OK:
         break;
   }
   return "the Schwab request failed (or Schwab isn't configured)";
}

/* Record @p date as skipped for @p user_id, loudly: an error log every time,
 * and a notice the first time that date fails — a banner, or, with no WebUI
 * tab open (the usual case at the close), a missed notification shown on the
 * user's next connect. */
static void skip(int user_id, const char *date, const char *why, time_t now) {
   OLOG_ERROR("stocks history: user %d's portfolio snapshot for %s was not recorded: %s", user_id,
              date, why);
   bool first = false;
   if (schwab_snapshot_record_skip(user_id, date, why, (int64_t)now, &first) != SUCCESS) {
      OLOG_ERROR("stocks history: recording the skip for user %d on %s failed too", user_id, date);
      first = true;
   }
   if (first) {
      char summary[SAGE_SUMMARY_LEN];
      snprintf(summary, sizeof(summary),
               "Portfolio history: today's value (%s) wasn't recorded: %s. DAWN tries again "
               "hourly until midnight ET.",
               date, why);
      if (webui_broadcast_attention_alert(user_id, summary, "ambient") == 0 &&
          missed_notif_insert(user_id, 0, "reminder", "fired", "Portfolio history", summary, now,
                              0) != SUCCESS) {
         OLOG_WARNING("stocks history: couldn't queue the notice for user %d", user_id);
      }
   }
}

/* One user's snapshot for @p date.  Its cash flows are those since the user's
 * previous snapshot (so a deposit on a weekend, a skipped day or after an
 * earlier snapshot's read still lands between the two values it moved), or
 * since @p day_start (that date's US/Eastern midnight) for a first snapshot. */
static int record_one(int user_id, const char *date, time_t now, int64_t day_start) {
   schwab_portfolio_t p;
   schwab_rc_t rc = schwab_service_portfolio_snapshot(user_id, false, &p);
   if (rc != SCHWAB_RC_OK) {
      skip(user_id, date, rc_reason(rc), now);
      return FAILURE;
   }
   if (p.account_count == 0) {
      schwab_portfolio_free(&p);
      skip(user_id, date, "Schwab returned no accounts", now);
      return FAILURE;
   }

   schwab_flow_t flows[SNAPSHOT_MAX_FLOWS];
   int n_flows = 0;
   const int64_t previous = schwab_snapshot_last_taken(user_id, date);
   rc = schwab_service_external_flows(user_id, previous > 0 ? previous + 1 : day_start,
                                      (int64_t)now, flows, SNAPSHOT_MAX_FLOWS, &n_flows);
   if (rc != SCHWAB_RC_OK || n_flows < p.account_count) {
      OLOG_WARNING("stocks history: user %d's deposits/withdrawals for %s couldn't all be read "
                   "(%s); stored as unknown",
                   user_id, date, rc == SCHWAB_RC_OK ? "some accounts" : rc_reason(rc));
   }

   const int saved = schwab_snapshot_save(user_id, date, &p, flows, n_flows, (int64_t)now);
   if (saved == SUCCESS) {
      OLOG_INFO("stocks history: recorded user %d's portfolio for %s (%d account%s)", user_id, date,
                p.account_count, p.account_count == 1 ? "" : "s");
   }
   schwab_portfolio_free(&p);
   if (saved != SUCCESS) {
      skip(user_id, date, "saving the snapshot failed", now);
      return FAILURE;
   }
   return SUCCESS;
}

void schwab_snapshot_run_daily(time_t now) {
   if (!g_schwab_snapshot_config.snapshot_enabled) {
      return;
   }
   struct tm et;
   if (!market_hours_us_eastern(now, &et) ||
       et.tm_hour * 60 + et.tm_min < g_schwab_snapshot_config.snapshot_minute) {
      return;
   }
   char date[SCHWAB_SNAP_DATE_LEN];
   strftime(date, sizeof(date), "%Y-%m-%d", &et);

   /* Double-run guard (single caller: the auth maintenance thread).  Once every
    * user has today's snapshot the day is done; until then, at most one attempt
    * per SNAPSHOT_RETRY_GAP_SEC.  The stored rows are the guard across restarts:
    * a user who already has today's snapshot is never fetched again. */
   static char s_date[SCHWAB_SNAP_DATE_LEN];
   static bool s_done;
   static time_t s_last_attempt;
   if (strcmp(s_date, date) != 0) {
      snprintf(s_date, sizeof(s_date), "%s", date);
      s_done = false;
   } else if (s_done || now - s_last_attempt < SNAPSHOT_RETRY_GAP_SEC) {
      return;
   }
   s_last_attempt = now;

   int ids[SCHWAB_SNAP_MAX_USERS];
   int n = 0;
   if (schwab_snapshot_linked_users(ids, SCHWAB_SNAP_MAX_USERS, &n) != SUCCESS) {
      OLOG_ERROR("stocks history: listing the Schwab-linked users failed; trying again later");
      return;
   }
   const int64_t day_start = (int64_t)now - (et.tm_hour * 3600 + et.tm_min * 60 + et.tm_sec);
   bool all = true;
   for (int i = 0; i < n; i++) {
      if (!schwab_snapshot_exists(ids[i], date) &&
          record_one(ids[i], date, now, day_start) != SUCCESS) {
         all = false;
      }
   }
   s_done = all;
}
