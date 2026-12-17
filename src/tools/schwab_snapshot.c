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
 * Portfolio value history store — see schwab_snapshot.h.
 */

#define AUTH_DB_INTERNAL_ALLOWED

#include "tools/schwab_snapshot.h"

#include <sqlite3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "auth/auth_db.h"
#include "auth/auth_db_internal.h"
#include "core/market_hours.h"
#include "core/strbuf.h"
#include "dawn_error.h"
#include "logging.h"
#include "tools/schwab_client.h" /* SCHWAB_ACCOUNT_KEY */
#include "tools/tool_registry.h" /* TOOL_RESULT_ERROR_MARK */

/* Points in the chart series: the price history's contract (schwab_service.c). */
#define SERIES_MAX_POINTS 60
/* Dates listed by name per kind of gap; the rest are counted. */
#define LIST_MAX_DATES 20

/* ===== dates (YYYY-MM-DD, compared as strings) ===== */

/* Noon UTC of a YYYY-MM-DD date — morning of the same date in US/Eastern — or
 * -1 when @p s isn't a real date in that form. */
static time_t date_noon_utc(const char *s) {
   int y = 0, m = 0, d = 0;
   char tail = 0;
   if (!s || strlen(s) != 10 || sscanf(s, "%4d-%2d-%2d%c", &y, &m, &d, &tail) != 3 || s[4] != '-' ||
       s[7] != '-' || y < 1970 || m < 1 || m > 12 || d < 1 || d > 31) {
      return (time_t)-1;
   }
   struct tm t = { 0 };
   t.tm_year = y - 1900;
   t.tm_mon = m - 1;
   t.tm_mday = d;
   t.tm_hour = 12;
   time_t at = timegm(&t);
   struct tm back;
   gmtime_r(&at, &back);
   if (back.tm_mday != d) {
      return (time_t)-1; /* e.g. 2026-02-30 */
   }
   return at;
}

static void fmt_date(time_t noon_utc, char *out) {
   struct tm g;
   gmtime_r(&noon_utc, &g);
   strftime(out, SCHWAB_SNAP_DATE_LEN, "%Y-%m-%d", &g);
}

/* The start of a named range ending at @p today, into @p out.  FAILURE for an
 * unknown range. */
static int range_start(const char *range, time_t today, char *out) {
   static const struct {
      const char *name;
      int months;
   } ranges[] = { { "1mo", 1 }, { "3mo", 3 }, { "6mo", 6 }, { "1y", 12 }, { "5y", 60 } };
   struct tm t;
   gmtime_r(&today, &t);
   if (strcmp(range, "ytd") == 0) {
      t.tm_mon = 0;
      t.tm_mday = 1;
      fmt_date(timegm(&t), out);
      return SUCCESS;
   }
   for (size_t i = 0; i < sizeof(ranges) / sizeof(ranges[0]); i++) {
      if (strcmp(range, ranges[i].name) == 0) {
         /* Back whole months, clamped to the target month's last day (Mar 31
          * less a month is Feb 28, not Mar 3). */
         const int mday = t.tm_mday;
         t.tm_mon -= ranges[i].months - 1;
         t.tm_mday = 0; /* day 0 of the month after: the target month's last day */
         time_t last = timegm(&t);
         gmtime_r(&last, &t);
         if (mday < t.tm_mday) {
            t.tm_mday = mday;
         }
         fmt_date(timegm(&t), out);
         return SUCCESS;
      }
   }
   return FAILURE;
}

/* ===== write side ===== */

static const schwab_flow_t *find_flow(const schwab_flow_t *flows, int n, const char *label) {
   for (int i = 0; i < n; i++) {
      if (strcmp(flows[i].label, label) == 0) {
         return &flows[i];
      }
   }
   return NULL;
}

/* One step of a prepared statement bound with (user_id, date) as ?1, ?2. */
static int exec_user_date(const char *sql, int user_id, const char *date) {
   sqlite3_stmt *st = NULL;
   int rc = sqlite3_prepare_v2(s_db.db, sql, -1, &st, NULL);
   if (rc == SQLITE_OK) {
      sqlite3_bind_int(st, 1, user_id);
      sqlite3_bind_text(st, 2, date, -1, SQLITE_STATIC);
      rc = sqlite3_step(st);
   }
   sqlite3_finalize(st);
   return rc == SQLITE_DONE ? SUCCESS : FAILURE;
}

static int insert_account(sqlite3_stmt *acct,
                          sqlite3_stmt *hold,
                          int user_id,
                          const char *date,
                          const schwab_account_t *a,
                          const schwab_flow_t *flow,
                          int64_t taken_at) {
   sqlite3_reset(acct);
   sqlite3_bind_int(acct, 1, user_id);
   sqlite3_bind_text(acct, 2, date, -1, SQLITE_STATIC);
   sqlite3_bind_text(acct, 3, a->label, -1, SQLITE_STATIC);
   sqlite3_bind_double(acct, 4, a->value);
   sqlite3_bind_double(acct, 5, a->cash);
   if (flow) {
      sqlite3_bind_double(acct, 6, flow->deposits);
      sqlite3_bind_double(acct, 7, flow->withdrawals);
   } else {
      sqlite3_bind_null(acct, 6);
      sqlite3_bind_null(acct, 7);
   }
   sqlite3_bind_int64(acct, 8, taken_at);
   if (sqlite3_step(acct) != SQLITE_DONE) {
      return FAILURE;
   }
   for (int j = 0; j < a->position_count; j++) {
      const schwab_position_t *p = &a->positions[j];
      sqlite3_reset(hold);
      sqlite3_bind_int(hold, 1, user_id);
      sqlite3_bind_text(hold, 2, date, -1, SQLITE_STATIC);
      sqlite3_bind_text(hold, 3, a->label, -1, SQLITE_STATIC);
      sqlite3_bind_text(hold, 4, p->symbol, -1, SQLITE_STATIC);
      sqlite3_bind_double(hold, 5, p->qty);
      sqlite3_bind_double(hold, 6, p->price);
      sqlite3_bind_double(hold, 7, p->market_value);
      sqlite3_bind_double(hold, 8, p->cost_basis);
      if (sqlite3_step(hold) != SQLITE_DONE) {
         return FAILURE;
      }
   }
   return SUCCESS;
}

int schwab_snapshot_save(int user_id,
                         const char *date,
                         const schwab_portfolio_t *p,
                         const schwab_flow_t *flows,
                         int n_flows,
                         int64_t taken_at) {
   if (!p || date_noon_utc(date) == (time_t)-1) {
      return FAILURE;
   }
   AUTH_DB_LOCK_OR_RETURN(FAILURE);
   int rc = sqlite3_exec(s_db.db, "BEGIN IMMEDIATE", NULL, NULL, NULL) == SQLITE_OK ? SUCCESS
                                                                                    : FAILURE;
   const bool began = (rc == SUCCESS);
   /* Holdings go with their account row (ON DELETE CASCADE). */
   if (rc == SUCCESS) {
      rc = exec_user_date("DELETE FROM stocks_snapshots WHERE user_id = ?1 AND snap_date = ?2",
                          user_id, date);
   }
   if (rc == SUCCESS) {
      rc = exec_user_date("DELETE FROM stocks_snapshot_skips WHERE user_id = ?1 AND snap_date = ?2",
                          user_id, date);
   }
   sqlite3_stmt *acct = NULL, *hold = NULL;
   if (rc == SUCCESS &&
       (sqlite3_prepare_v2(
            s_db.db,
            "INSERT INTO stocks_snapshots (user_id, snap_date, account, total_value, "
            "cash, deposits, withdrawals, taken_at) VALUES (?1, ?2, ?3, ?4, ?5, ?6, "
            "?7, ?8)",
            -1, &acct, NULL) != SQLITE_OK ||
        sqlite3_prepare_v2(s_db.db,
                           "INSERT INTO stocks_snapshot_holdings (user_id, snap_date, account, "
                           "symbol, quantity, price, market_value, cost_basis) VALUES (?1, ?2, "
                           "?3, ?4, ?5, ?6, ?7, ?8)",
                           -1, &hold, NULL) != SQLITE_OK)) {
      rc = FAILURE;
   }
   for (int i = 0; rc == SUCCESS && i < p->account_count; i++) {
      const schwab_account_t *a = &p->accounts[i];
      rc = insert_account(acct, hold, user_id, date, a, find_flow(flows, n_flows, a->label),
                          taken_at);
   }
   sqlite3_finalize(acct);
   sqlite3_finalize(hold);
   if (rc == SUCCESS && sqlite3_exec(s_db.db, "COMMIT", NULL, NULL, NULL) != SQLITE_OK) {
      rc = FAILURE;
   }
   if (rc != SUCCESS) {
      OLOG_ERROR("stocks history: saving user %d's snapshot for %s failed: %s", user_id, date,
                 sqlite3_errmsg(s_db.db));
      if (began) {
         sqlite3_exec(s_db.db, "ROLLBACK", NULL, NULL, NULL);
      }
   }
   AUTH_DB_UNLOCK();
   return rc;
}

int schwab_snapshot_record_skip(int user_id,
                                const char *date,
                                const char *reason,
                                int64_t at,
                                bool *first_out) {
   if (first_out) {
      *first_out = false;
   }
   if (!reason || date_noon_utc(date) == (time_t)-1) {
      return FAILURE;
   }
   AUTH_DB_LOCK_OR_RETURN(FAILURE);
   sqlite3_stmt *st = NULL;
   bool had = false;
   if (sqlite3_prepare_v2(s_db.db,
                          "SELECT 1 FROM stocks_snapshot_skips WHERE user_id = ?1 AND snap_date = "
                          "?2",
                          -1, &st, NULL) == SQLITE_OK) {
      sqlite3_bind_int(st, 1, user_id);
      sqlite3_bind_text(st, 2, date, -1, SQLITE_STATIC);
      had = sqlite3_step(st) == SQLITE_ROW;
   }
   sqlite3_finalize(st);
   st = NULL;
   /* A first skip inserts; a repeat (a retry the same evening) updates the reason. */
   int rc = FAILURE;
   if (sqlite3_prepare_v2(s_db.db,
                          "INSERT INTO stocks_snapshot_skips (user_id, snap_date, reason, "
                          "recorded_at) VALUES (?1, ?2, ?3, ?4) ON CONFLICT(user_id, snap_date) "
                          "DO UPDATE SET reason = excluded.reason, recorded_at = "
                          "excluded.recorded_at",
                          -1, &st, NULL) == SQLITE_OK) {
      sqlite3_bind_int(st, 1, user_id);
      sqlite3_bind_text(st, 2, date, -1, SQLITE_STATIC);
      sqlite3_bind_text(st, 3, reason, -1, SQLITE_STATIC);
      sqlite3_bind_int64(st, 4, at);
      rc = sqlite3_step(st) == SQLITE_DONE ? SUCCESS : FAILURE;
   }
   sqlite3_finalize(st);
   AUTH_DB_UNLOCK();
   if (rc == SUCCESS && first_out) {
      *first_out = !had;
   }
   return rc;
}

bool schwab_snapshot_exists(int user_id, const char *date) {
   AUTH_DB_LOCK_OR_RETURN(false);
   bool found = false;
   sqlite3_stmt *st = NULL;
   if (sqlite3_prepare_v2(s_db.db,
                          "SELECT 1 FROM stocks_snapshots WHERE user_id = ?1 AND snap_date = ?2 "
                          "LIMIT 1",
                          -1, &st, NULL) == SQLITE_OK) {
      sqlite3_bind_int(st, 1, user_id);
      sqlite3_bind_text(st, 2, date, -1, SQLITE_STATIC);
      found = sqlite3_step(st) == SQLITE_ROW;
   }
   sqlite3_finalize(st);
   AUTH_DB_UNLOCK();
   return found;
}

int64_t schwab_snapshot_last_taken(int user_id, const char *before_date) {
   AUTH_DB_LOCK_OR_RETURN(0);
   int64_t taken = 0;
   sqlite3_stmt *st = NULL;
   if (sqlite3_prepare_v2(s_db.db,
                          "SELECT MAX(taken_at) FROM stocks_snapshots WHERE user_id = ?1 AND "
                          "snap_date < ?2",
                          -1, &st, NULL) == SQLITE_OK) {
      sqlite3_bind_int(st, 1, user_id);
      sqlite3_bind_text(st, 2, before_date, -1, SQLITE_STATIC);
      if (sqlite3_step(st) == SQLITE_ROW) {
         taken = sqlite3_column_int64(st, 0);
      }
   }
   sqlite3_finalize(st);
   AUTH_DB_UNLOCK();
   return taken;
}

int schwab_snapshot_linked_users(int *ids, int max, int *n_out) {
   *n_out = 0;
   AUTH_DB_LOCK_OR_RETURN(FAILURE);
   int rc = FAILURE;
   sqlite3_stmt *st = NULL;
   if (sqlite3_prepare_v2(s_db.db,
                          "SELECT DISTINCT user_id FROM oauth_tokens WHERE provider = 'schwab' "
                          "AND account_key = ?1 ORDER BY user_id",
                          -1, &st, NULL) == SQLITE_OK) {
      sqlite3_bind_text(st, 1, SCHWAB_ACCOUNT_KEY, -1, SQLITE_STATIC);
      while (*n_out < max && sqlite3_step(st) == SQLITE_ROW) {
         ids[(*n_out)++] = sqlite3_column_int(st, 0);
      }
      rc = SUCCESS;
   }
   sqlite3_finalize(st);
   AUTH_DB_UNLOCK();
   return rc;
}

/* ===== read side ===== */

typedef struct {
   char date[SCHWAB_SNAP_DATE_LEN];
   double value;       /* Σ account totals */
   double deposits;    /* Σ known deposits */
   double withdrawals; /* Σ known withdrawals */
   bool flows_unknown; /* some account's flows weren't read that day */
} hist_day_t;

typedef struct {
   char date[SCHWAB_SNAP_DATE_LEN];
   char reason[SCHWAB_SNAP_REASON_MAX];
} hist_skip_t;

typedef struct {
   hist_day_t *days;
   int n_days;
   hist_skip_t *skips;
   int n_skips;
   char first[SCHWAB_SNAP_DATE_LEN]; /* the user's earliest record of either kind; "" if none */
} hist_t;

static char *result_err(const char *msg) {
   size_t n = strlen(msg) + sizeof(TOOL_RESULT_ERROR_MARK);
   char *s = malloc(n);
   if (s) {
      snprintf(s, n, "%s%s", TOOL_RESULT_ERROR_MARK, msg);
   }
   return s;
}

/* Room for one more element in a growing array. */
static int grow(void **arr, int n, int *cap, size_t elem) {
   if (n < *cap) {
      return SUCCESS;
   }
   int next = *cap ? *cap * 2 : 64;
   void *more = realloc(*arr, (size_t)next * elem);
   if (!more) {
      return FAILURE;
   }
   *arr = more;
   *cap = next;
   return SUCCESS;
}

static sqlite3_stmt *prepare_range(const char *sql, int user_id, const char *lo, const char *hi) {
   sqlite3_stmt *st = NULL;
   if (sqlite3_prepare_v2(s_db.db, sql, -1, &st, NULL) != SQLITE_OK) {
      sqlite3_finalize(st);
      return NULL;
   }
   sqlite3_bind_int(st, 1, user_id);
   sqlite3_bind_text(st, 2, lo, -1, SQLITE_STATIC);
   sqlite3_bind_text(st, 3, hi, -1, SQLITE_STATIC);
   return st;
}

static void copy_text(sqlite3_stmt *st, int col, char *out, size_t n) {
   const unsigned char *t = sqlite3_column_text(st, col);
   snprintf(out, n, "%s", t ? (const char *)t : "");
}

/* The user's records between @p lo and @p hi (inclusive), oldest first. */
static int load_history(int user_id, const char *lo, const char *hi, hist_t *h) {
   memset(h, 0, sizeof(*h));
   int cap_days = 0, cap_skips = 0;
   int rc = SUCCESS;
   AUTH_DB_LOCK_OR_RETURN(FAILURE);
   sqlite3_stmt *st = NULL;
   if (sqlite3_prepare_v2(s_db.db,
                          "SELECT MIN(d) FROM (SELECT MIN(snap_date) AS d FROM stocks_snapshots "
                          "WHERE user_id = ?1 UNION ALL SELECT MIN(snap_date) FROM "
                          "stocks_snapshot_skips WHERE user_id = ?1)",
                          -1, &st, NULL) != SQLITE_OK) {
      rc = FAILURE;
   } else {
      sqlite3_bind_int(st, 1, user_id);
      if (sqlite3_step(st) == SQLITE_ROW) {
         copy_text(st, 0, h->first, sizeof(h->first));
      }
   }
   sqlite3_finalize(st);

   st = rc == SUCCESS ? prepare_range("SELECT snap_date, SUM(total_value), TOTAL(deposits), "
                                      "TOTAL(withdrawals), SUM(deposits IS NULL) FROM "
                                      "stocks_snapshots WHERE user_id = ?1 AND snap_date BETWEEN "
                                      "?2 AND ?3 GROUP BY snap_date ORDER BY snap_date",
                                      user_id, lo, hi)
                      : NULL;
   while (st && sqlite3_step(st) == SQLITE_ROW) {
      if (grow((void **)&h->days, h->n_days, &cap_days, sizeof(*h->days)) != SUCCESS) {
         rc = FAILURE;
         break;
      }
      hist_day_t *d = &h->days[h->n_days++];
      copy_text(st, 0, d->date, sizeof(d->date));
      d->value = sqlite3_column_double(st, 1);
      d->deposits = sqlite3_column_double(st, 2);
      d->withdrawals = sqlite3_column_double(st, 3);
      d->flows_unknown = sqlite3_column_int(st, 4) > 0;
   }
   sqlite3_finalize(st);

   st = rc == SUCCESS ? prepare_range("SELECT snap_date, reason FROM stocks_snapshot_skips WHERE "
                                      "user_id = ?1 AND snap_date BETWEEN ?2 AND ?3 ORDER BY "
                                      "snap_date",
                                      user_id, lo, hi)
                      : NULL;
   while (st && sqlite3_step(st) == SQLITE_ROW) {
      if (grow((void **)&h->skips, h->n_skips, &cap_skips, sizeof(*h->skips)) != SUCCESS) {
         rc = FAILURE;
         break;
      }
      hist_skip_t *s = &h->skips[h->n_skips++];
      copy_text(st, 0, s->date, sizeof(s->date));
      copy_text(st, 1, s->reason, sizeof(s->reason));
   }
   sqlite3_finalize(st);
   AUTH_DB_UNLOCK();
   return rc;
}

static void free_history(hist_t *h) {
   free(h->days);
   free(h->skips);
   memset(h, 0, sizeof(*h));
}

/* Value, change, flows and range over the recorded days. */
static void fmt_summary(strbuf_t *sb, const hist_t *h) {
   const hist_day_t *a = &h->days[0];
   const hist_day_t *z = &h->days[h->n_days - 1];
   strbuf_appendf(sb, "%d day%s recorded. %s: $%.2f; %s: $%.2f", h->n_days,
                  h->n_days == 1 ? "" : "s", a->date, a->value, z->date, z->value);
   if (h->n_days > 1) {
      strbuf_appendf(sb, "; change %+.2f", z->value - a->value);
      if (a->value > 0.0) {
         strbuf_appendf(sb, " (%+.2f%%)", (z->value - a->value) / a->value * 100.0);
      }
   }
   strbuf_append(sb, ".\n");

   int hi = 0, lo = 0, unknown = 0;
   double dep = 0.0, wd = 0.0;
   for (int i = 0; i < h->n_days; i++) {
      if (h->days[i].value > h->days[hi].value) {
         hi = i;
      }
      if (h->days[i].value < h->days[lo].value) {
         lo = i;
      }
      /* The first day's flows are already in its value. */
      if (i > 0) {
         dep += h->days[i].deposits;
         wd += h->days[i].withdrawals;
         unknown += h->days[i].flows_unknown ? 1 : 0;
      }
   }
   if (h->n_days > 1) {
      strbuf_appendf(sb, "High $%.2f on %s; low $%.2f on %s.\n", h->days[hi].value,
                     h->days[hi].date, h->days[lo].value, h->days[lo].date);
   }
   if (dep != 0.0 || wd != 0.0) {
      strbuf_appendf(sb,
                     "The change includes deposits of $%.2f and withdrawals of $%.2f made after "
                     "%s, so it is not an investment return.\n",
                     dep, -wd, a->date);
   }
   if (unknown > 0) {
      strbuf_appendf(sb,
                     "Deposits and withdrawals couldn't be read from Schwab on %d of these "
                     "day%s, so any made then aren't counted.\n",
                     unknown, unknown == 1 ? "" : "s");
   }
}

/* At most SERIES_MAX_POINTS points (strided, the last always kept). */
static void fmt_series(strbuf_t *sb, const hist_t *h) {
   /* ceil((n - 1) / (max - 1)): n strided points from day 0, plus the last. */
   int stride = (h->n_days + SERIES_MAX_POINTS - 3) / (SERIES_MAX_POINTS - 1);
   if (stride < 1) {
      stride = 1;
   }
   int idx[SERIES_MAX_POINTS + 1];
   int np = 0;
   for (int i = 0; i < h->n_days && np < SERIES_MAX_POINTS - 1; i += stride) {
      idx[np++] = i;
   }
   if (np == 0 || idx[np - 1] != h->n_days - 1) {
      idx[np++] = h->n_days - 1;
   }
   strbuf_appendf(sb,
                  "\nSeries%s (copy these arrays verbatim into a render_visual Chart.js line "
                  "chart — do not recompute):\nlabels=[",
                  stride > 1 ? " (every few recorded days)" : "");
   for (int j = 0; j < np; j++) {
      strbuf_appendf(sb, "%s\"%s\"", j ? "," : "", h->days[idx[j]].date);
   }
   strbuf_append(sb, "]\nvalue=[");
   for (int j = 0; j < np; j++) {
      strbuf_appendf(sb, "%s%.2f", j ? "," : "", h->days[idx[j]].value);
   }
   strbuf_append(sb, "]\n");
}

/* The skipped days, then the trading days in [lo, hi] with no record at all. */
static void fmt_missing(strbuf_t *sb, const hist_t *h, const char *lo, const char *hi) {
   if (h->n_skips > 0) {
      strbuf_appendf(sb, "\nSkipped — the recording failed, so there is no value (%d day%s):\n",
                     h->n_skips, h->n_skips == 1 ? "" : "s");
      for (int i = 0; i < h->n_skips && i < LIST_MAX_DATES; i++) {
         strbuf_appendf(sb, "  %s: %s\n", h->skips[i].date, h->skips[i].reason);
      }
      if (h->n_skips > LIST_MAX_DATES) {
         strbuf_appendf(sb, "  (and %d more)\n", h->n_skips - LIST_MAX_DATES);
      }
   }

   int gaps = 0, di = 0, si = 0;
   char listed[LIST_MAX_DATES][SCHWAB_SNAP_DATE_LEN];
   time_t end = date_noon_utc(hi);
   for (time_t t = date_noon_utc(lo); t != (time_t)-1 && t <= end; t += 86400) {
      struct tm et;
      if (!market_hours_us_eastern(t, &et)) {
         continue;
      }
      char d[SCHWAB_SNAP_DATE_LEN];
      fmt_date(t, d);
      while (di < h->n_days && strcmp(h->days[di].date, d) < 0) {
         di++;
      }
      while (si < h->n_skips && strcmp(h->skips[si].date, d) < 0) {
         si++;
      }
      if ((di < h->n_days && strcmp(h->days[di].date, d) == 0) ||
          (si < h->n_skips && strcmp(h->skips[si].date, d) == 0)) {
         continue;
      }
      if (gaps < LIST_MAX_DATES) {
         memcpy(listed[gaps], d, sizeof(d));
      }
      gaps++;
   }
   if (gaps > 0) {
      strbuf_appendf(sb,
                     "\nNot recorded — DAWN wasn't running after the close, or recording was off "
                     "(%d trading day%s): ",
                     gaps, gaps == 1 ? "" : "s");
      for (int i = 0; i < gaps && i < LIST_MAX_DATES; i++) {
         strbuf_appendf(sb, "%s%s", i ? ", " : "", listed[i]);
      }
      if (gaps > LIST_MAX_DATES) {
         strbuf_appendf(sb, " (and %d more)", gaps - LIST_MAX_DATES);
      }
      strbuf_append(sb, ".\n");
   }
   if (h->n_skips == 0 && gaps == 0) {
      strbuf_append(sb, "\nNo trading day in this window is missing.\n");
   }
}

/* The window [lo, hi] asked for, into @p lo / @p hi.  NULL, or an error result. */
static char *resolve_window(const char *range,
                            const char *start,
                            const char *end,
                            const char *today,
                            char *lo,
                            char *hi) {
   time_t today_t = date_noon_utc(today);
   if (today_t == (time_t)-1) {
      return result_err("Portfolio history: couldn't tell today's date.");
   }
   snprintf(lo, SCHWAB_SNAP_DATE_LEN, "0000-00-00");
   snprintf(hi, SCHWAB_SNAP_DATE_LEN, "%s", today);
   if (start && start[0]) {
      if (date_noon_utc(start) == (time_t)-1 ||
          (end && end[0] && date_noon_utc(end) == (time_t)-1)) {
         return result_err("Dates must be YYYY-MM-DD (e.g. 2025-03-01).");
      }
      if (strcmp(start, today) > 0) {
         return result_err("The start date is in the future.");
      }
      snprintf(lo, SCHWAB_SNAP_DATE_LEN, "%s", start);
      if (end && end[0] && strcmp(end, today) < 0) {
         snprintf(hi, SCHWAB_SNAP_DATE_LEN, "%s", end);
      }
      if (strcmp(hi, lo) < 0) {
         return result_err("The end date is before the start date.");
      }
   } else if (end && end[0]) {
      return result_err("An end date needs a start date too.");
   } else if (range && range[0] && range_start(range, today_t, lo) != SUCCESS) {
      return result_err("Unknown range. Use 1mo, 3mo, 6mo, 1y, 5y, or ytd.");
   }
   return NULL;
}

char *schwab_snapshot_history(int user_id,
                              const char *range,
                              const char *start,
                              const char *end,
                              const char *today) {
   char lo[SCHWAB_SNAP_DATE_LEN], hi[SCHWAB_SNAP_DATE_LEN];
   char *err = resolve_window(range, start, end, today, lo, hi);
   if (err) {
      return err;
   }
   hist_t h;
   if (load_history(user_id, lo, hi, &h) != SUCCESS) {
      free_history(&h);
      return result_err("Portfolio history: reading the stored history failed.");
   }
   if (!h.first[0]) {
      free_history(&h);
      return strdup("No portfolio history has been recorded yet. Schwab keeps no past account "
                    "values, so DAWN records the portfolio's value itself once each trading day "
                    "after the close; the first point appears after the next close.");
   }
   /* History starts at the first record: before it, nothing is missing. */
   if (strcmp(lo, h.first) < 0) {
      snprintf(lo, sizeof(lo), "%s", h.first);
   }
   if (strcmp(lo, hi) > 0) {
      char msg[128];
      snprintf(msg, sizeof(msg), "No portfolio history in that window: DAWN's record starts on %s.",
               h.first);
      free_history(&h);
      return strdup(msg);
   }

   strbuf_t sb;
   strbuf_init(&sb, 1024);
   strbuf_appendf(&sb,
                  "Portfolio value history, %s to %s (recorded by DAWN after each trading day's "
                  "close; Schwab keeps no past account values):\n",
                  lo, hi);
   if (h.n_days > 0) {
      fmt_summary(&sb, &h);
      fmt_series(&sb, &h);
   } else {
      strbuf_append(&sb, "No value was recorded in this window.\n");
   }
   /* Today can't be missing yet: its recording runs after the close. */
   char last[SCHWAB_SNAP_DATE_LEN];
   fmt_date(date_noon_utc(today) - 86400, last);
   fmt_missing(&sb, &h, lo, strcmp(hi, last) < 0 ? hi : last);
   free_history(&h);
   char *out = strbuf_steal(&sb);
   return out;
}
