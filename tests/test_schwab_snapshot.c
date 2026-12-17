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
 * Portfolio value history: the snapshot store (save, replace, skips), the
 * 'portfolio_history' answer (series, skipped and unrecorded days), the daily
 * job (run time, trading days, retry, the double-run guard) against a stubbed
 * Schwab service, and the [stocks] settings.
 */

#define AUTH_DB_INTERNAL_ALLOWED

#include <sqlite3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "auth/auth_db.h"
#include "auth/auth_db_internal.h"
#include "dawn_error.h"
#include "toml.h"
#include "tools/schwab_service.h"
#include "tools/schwab_snapshot.h"
#include "tools/schwab_snapshot_job.h"
#include "unity.h"

/* ===== stubs: the Schwab service, the banner, the TOML string writer ===== */

static schwab_rc_t s_fetch_rc;
static int s_fetch_calls;
static double s_fetch_value;
static schwab_rc_t s_flows_rc;
static int s_alerts;
static int s_alert_clients; /* the open tabs a banner reaches */
static int s_missed;        /* notices queued for the next connect */
static char s_alert_text[512];
static int64_t s_flows_from, s_flows_to;

/* Two accounts: …1111 holds AAPL and a short TSLA, …2222 only cash. */
static int fill_portfolio(schwab_portfolio_t *out, double value) {
   memset(out, 0, sizeof(*out));
   out->accounts = calloc(2, sizeof(schwab_account_t));
   if (!out->accounts) {
      return FAILURE;
   }
   out->account_count = 2;
   schwab_account_t *a = &out->accounts[0];
   snprintf(a->label, sizeof(a->label),
            "\xe2\x80\xa6"
            "1111");
   a->value = value;
   a->cash = 100.0;
   a->positions = calloc(2, sizeof(schwab_position_t));
   a->position_count = 2;
   snprintf(a->positions[0].symbol, SCHWAB_SYMBOL_MAX, "AAPL");
   a->positions[0].qty = 10;
   a->positions[0].price = 200;
   a->positions[0].market_value = 2000;
   a->positions[0].cost_basis = 1500;
   snprintf(a->positions[1].symbol, SCHWAB_SYMBOL_MAX, "TSLA");
   a->positions[1].qty = -2;
   a->positions[1].price = 300;
   a->positions[1].market_value = -600;
   a->positions[1].cost_basis = -700;
   schwab_account_t *b = &out->accounts[1];
   snprintf(b->label, sizeof(b->label),
            "\xe2\x80\xa6"
            "2222");
   b->value = 500.0;
   b->cash = 500.0;
   out->total_value = value + 500.0;
   return SUCCESS;
}

schwab_rc_t schwab_service_portfolio_snapshot(int user_id,
                                              bool ext_hours,
                                              schwab_portfolio_t *out) {
   (void)user_id;
   (void)ext_hours;
   s_fetch_calls++;
   memset(out, 0, sizeof(*out));
   if (s_fetch_rc != SCHWAB_RC_OK) {
      return s_fetch_rc;
   }
   return fill_portfolio(out, s_fetch_value) == SUCCESS ? SCHWAB_RC_OK : SCHWAB_RC_ERROR;
}

/* …1111 deposited 50 and withdrew 20; …2222's transactions are unreadable. */
schwab_rc_t schwab_service_external_flows(int user_id,
                                          int64_t from_utc,
                                          int64_t to_utc,
                                          schwab_flow_t *out,
                                          int max,
                                          int *n_out) {
   (void)user_id;
   s_flows_from = from_utc;
   s_flows_to = to_utc;
   *n_out = 0;
   if (s_flows_rc != SCHWAB_RC_OK || max < 1) {
      return s_flows_rc;
   }
   snprintf(out[0].label, sizeof(out[0].label),
            "\xe2\x80\xa6"
            "1111");
   out[0].deposits = 50.0;
   out[0].withdrawals = -20.0;
   *n_out = 1;
   return SCHWAB_RC_OK;
}

int webui_broadcast_attention_alert(int user_id, const char *summary, const char *level) {
   (void)user_id;
   (void)level;
   s_alerts++;
   snprintf(s_alert_text, sizeof(s_alert_text), "%s", summary);
   return s_alert_clients;
}

int missed_notif_insert(int user_id,
                        int64_t event_id,
                        const char *event_type,
                        const char *status,
                        const char *name,
                        const char *message,
                        time_t fire_at,
                        int64_t conversation_id) {
   (void)user_id;
   (void)event_id;
   (void)event_type;
   (void)status;
   (void)name;
   (void)message;
   (void)fire_at;
   (void)conversation_id;
   s_missed++;
   return SUCCESS;
}

void config_write_toml_string(void *fp, const char *key, const char *value) {
   fprintf((FILE *)fp, "%s = \"%s\"\n", key, value);
}

/* ===== fixtures ===== */

static int g_uid;

static int64_t query_int(const char *sql) {
   sqlite3_stmt *st = NULL;
   int64_t v = -1;
   if (sqlite3_prepare_v2(s_db.db, sql, -1, &st, NULL) == SQLITE_OK &&
       sqlite3_step(st) == SQLITE_ROW) {
      v = sqlite3_column_int64(st, 0);
   }
   sqlite3_finalize(st);
   return v;
}

static void link_schwab(int user_id) {
   char sql[256];
   snprintf(sql, sizeof(sql),
            "INSERT INTO oauth_tokens (user_id, provider, account_key, encrypted_data, "
            "encrypted_data_len, created_at, updated_at) VALUES (%d, 'schwab', 'default', x'00', "
            "1, 0, 0)",
            user_id);
   TEST_ASSERT_EQUAL_INT(SQLITE_OK, sqlite3_exec(s_db.db, sql, NULL, NULL, NULL));
}

static void save_day(const char *date, double value) {
   schwab_portfolio_t p;
   TEST_ASSERT_EQUAL_INT(SUCCESS, fill_portfolio(&p, value));
   schwab_flow_t f[2] = { { "\xe2\x80\xa6"
                            "1111",
                            0.0, 0.0 },
                          { "\xe2\x80\xa6"
                            "2222",
                            0.0, 0.0 } };
   TEST_ASSERT_EQUAL_INT(SUCCESS, schwab_snapshot_save(g_uid, date, &p, f, 2, 1000));
   schwab_portfolio_free(&p);
}

void setUp(void) {
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_init(":memory:"));
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_create_user("tester", "hash", true));
   auth_user_t u;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_get_user("tester", &u));
   g_uid = u.id;
   s_fetch_rc = SCHWAB_RC_OK;
   s_fetch_calls = 0;
   s_fetch_value = 2000.0;
   s_flows_rc = SCHWAB_RC_OK;
   s_alerts = 0;
   s_alert_clients = 1;
   s_missed = 0;
   s_alert_text[0] = '\0';
   g_schwab_snapshot_config.snapshot_enabled = true;
   g_schwab_snapshot_config.snapshot_minute = 16 * 60 + 30;
}

void tearDown(void) {
   auth_db_shutdown();
}

/* ===== store ===== */

/* Each account gets a row with value, cash and flows; each holding its own. */
static void test_save_stores_accounts_and_holdings(void) {
   schwab_portfolio_t p;
   TEST_ASSERT_EQUAL_INT(SUCCESS, fill_portfolio(&p, 2000.0));
   schwab_flow_t f = { "\xe2\x80\xa6"
                       "1111",
                       50.0, -20.0 };
   TEST_ASSERT_EQUAL_INT(SUCCESS, schwab_snapshot_save(g_uid, "2026-12-15", &p, &f, 1, 1000));
   schwab_portfolio_free(&p);

   TEST_ASSERT_TRUE(schwab_snapshot_exists(g_uid, "2026-12-15"));
   TEST_ASSERT_FALSE(schwab_snapshot_exists(g_uid, "2026-12-16"));
   TEST_ASSERT_EQUAL_INT64(2, query_int("SELECT COUNT(*) FROM stocks_snapshots"));
   TEST_ASSERT_EQUAL_INT64(2500, query_int("SELECT SUM(total_value) FROM stocks_snapshots"));
   TEST_ASSERT_EQUAL_INT64(600, query_int("SELECT SUM(cash) FROM stocks_snapshots"));
   TEST_ASSERT_EQUAL_INT64(50, query_int("SELECT deposits FROM stocks_snapshots WHERE account "
                                         "LIKE '%1111'"));
   TEST_ASSERT_EQUAL_INT64(-20, query_int("SELECT withdrawals FROM stocks_snapshots WHERE "
                                          "account LIKE '%1111'"));
   /* …2222's flows weren't read: unknown, not zero. */
   TEST_ASSERT_EQUAL_INT64(1, query_int("SELECT deposits IS NULL AND withdrawals IS NULL FROM "
                                        "stocks_snapshots WHERE account LIKE '%2222'"));
   TEST_ASSERT_EQUAL_INT64(2, query_int("SELECT COUNT(*) FROM stocks_snapshot_holdings"));
   TEST_ASSERT_EQUAL_INT64(1, query_int("SELECT quantity = 10 AND price = 200 AND market_value = "
                                        "2000 AND cost_basis = 1500 FROM stocks_snapshot_holdings "
                                        "WHERE symbol = 'AAPL'"));
   TEST_ASSERT_EQUAL_INT64(1, query_int("SELECT quantity = -2 AND cost_basis = -700 FROM "
                                        "stocks_snapshot_holdings WHERE symbol = 'TSLA'"));
}

/* Saving a date again replaces it: one set of rows, the latest values. */
static void test_save_same_date_replaces(void) {
   save_day("2026-12-15", 2000.0);
   save_day("2026-12-15", 3000.0);
   TEST_ASSERT_EQUAL_INT64(2, query_int("SELECT COUNT(*) FROM stocks_snapshots"));
   TEST_ASSERT_EQUAL_INT64(3500, query_int("SELECT SUM(total_value) FROM stocks_snapshots"));
   TEST_ASSERT_EQUAL_INT64(2, query_int("SELECT COUNT(*) FROM stocks_snapshot_holdings"));
}

/* A skip reports whether it is the date's first; a snapshot then clears it. */
static void test_skip_then_snapshot(void) {
   bool first = false;
   TEST_ASSERT_EQUAL_INT(SUCCESS, schwab_snapshot_record_skip(g_uid, "2026-12-15", "a", 1, &first));
   TEST_ASSERT_TRUE(first);
   TEST_ASSERT_EQUAL_INT(SUCCESS, schwab_snapshot_record_skip(g_uid, "2026-12-15", "b", 2, &first));
   TEST_ASSERT_FALSE(first);
   TEST_ASSERT_EQUAL_INT64(1, query_int("SELECT COUNT(*) FROM stocks_snapshot_skips WHERE reason "
                                        "= 'b'"));
   save_day("2026-12-15", 2000.0);
   TEST_ASSERT_EQUAL_INT64(0, query_int("SELECT COUNT(*) FROM stocks_snapshot_skips"));
}

/* Deleting the user deletes their history. */
static void test_user_delete_cascades(void) {
   save_day("2026-12-15", 2000.0);
   TEST_ASSERT_EQUAL_INT(SUCCESS, schwab_snapshot_record_skip(g_uid, "2026-12-16", "x", 1, NULL));
   TEST_ASSERT_EQUAL_INT(SQLITE_OK, sqlite3_exec(s_db.db, "DELETE FROM users", NULL, NULL, NULL));
   TEST_ASSERT_EQUAL_INT64(0, query_int("SELECT COUNT(*) FROM stocks_snapshots"));
   TEST_ASSERT_EQUAL_INT64(0, query_int("SELECT COUNT(*) FROM stocks_snapshot_holdings"));
   TEST_ASSERT_EQUAL_INT64(0, query_int("SELECT COUNT(*) FROM stocks_snapshot_skips"));
}

/* ===== read side ===== */

/* A chartable series of the day totals, oldest first, and the change. */
static void test_history_series(void) {
   save_day("2026-12-14", 2000.0);
   save_day("2026-12-15", 2100.0);
   save_day("2026-12-16", 1900.0);
   char *r = schwab_snapshot_history(g_uid, "", "", "", "2026-12-17");
   TEST_ASSERT_NOT_NULL(r);
   TEST_ASSERT_NOT_EQUAL('\x01', r[0]);
   TEST_ASSERT_NOT_NULL(strstr(r, "labels=[\"2026-12-14\",\"2026-12-15\",\"2026-12-16\"]"));
   TEST_ASSERT_NOT_NULL(strstr(r, "value=[2500.00,2600.00,2400.00]"));
   TEST_ASSERT_NOT_NULL(strstr(r, "change -100.00 (-4.00%)"));
   TEST_ASSERT_NOT_NULL(strstr(r, "High $2600.00 on 2026-12-15; low $2400.00 on 2026-12-16"));
   TEST_ASSERT_NOT_NULL(strstr(r, "No trading day in this window is missing"));
   free(r);
}

/* A skipped day is listed with why; a trading day with no record is listed as
 * not recorded; the weekend and a holiday are neither. */
static void test_history_reports_skips_and_gaps(void) {
   save_day("2026-12-18", 2000.0); /* Fri */
   TEST_ASSERT_EQUAL_INT(SUCCESS, schwab_snapshot_record_skip(g_uid, "2026-12-21",
                                                              "Schwab couldn't be reached", 1,
                                                              NULL)); /* Mon */
   /* Tue 22 and Wed 23: nothing.  Fri 25 is Christmas. */
   save_day("2026-12-24", 2100.0); /* Thu, a half-day */
   save_day("2026-12-28", 2200.0); /* Mon */
   char *r = schwab_snapshot_history(g_uid, "", "", "", "2026-12-29");
   TEST_ASSERT_NOT_NULL(r);
   TEST_ASSERT_NOT_NULL(strstr(r, "2026-12-21: Schwab couldn't be reached"));
   TEST_ASSERT_NOT_NULL(strstr(r, "(2 trading days): 2026-12-22, 2026-12-23."));
   TEST_ASSERT_NULL(strstr(r, "2026-12-19"));
   TEST_ASSERT_NULL(strstr(r, "2026-12-25"));
   TEST_ASSERT_NOT_NULL(strstr(r, "3 days recorded"));
   free(r);
}

/* Today isn't missing before its recording runs; days before the first record
 * aren't missing either. */
static void test_history_today_and_before_first_not_missing(void) {
   save_day("2026-12-16", 2000.0);
   char *r = schwab_snapshot_history(g_uid, "1y", "", "", "2026-12-17");
   TEST_ASSERT_NOT_NULL(r);
   TEST_ASSERT_NOT_NULL(strstr(r, "2026-12-16 to 2026-12-17"));
   TEST_ASSERT_NULL(strstr(r, "Not recorded"));
   free(r);
}

/* Flows after the first day are named so the change isn't read as a return;
 * unread flows are counted. */
static void test_history_flows(void) {
   save_day("2026-12-15", 2000.0);
   schwab_portfolio_t p;
   TEST_ASSERT_EQUAL_INT(SUCCESS, fill_portfolio(&p, 2100.0));
   schwab_flow_t f = { "\xe2\x80\xa6"
                       "1111",
                       50.0, -20.0 };
   TEST_ASSERT_EQUAL_INT(SUCCESS, schwab_snapshot_save(g_uid, "2026-12-16", &p, &f, 1, 1000));
   schwab_portfolio_free(&p);
   char *r = schwab_snapshot_history(g_uid, "", "", "", "2026-12-17");
   TEST_ASSERT_NOT_NULL(r);
   TEST_ASSERT_NOT_NULL(strstr(r, "deposits of $50.00 and withdrawals of $20.00"));
   TEST_ASSERT_NOT_NULL(strstr(r, "on 1 of these day,"));
   free(r);
}

/* A window narrows the days; no history and bad dates answer plainly. */
static void test_history_window_and_errors(void) {
   char *r = schwab_snapshot_history(g_uid, "", "", "", "2026-12-17");
   TEST_ASSERT_NOT_NULL(strstr(r, "No portfolio history has been recorded yet"));
   free(r);

   save_day("2026-12-14", 2000.0);
   save_day("2026-12-15", 2100.0);
   save_day("2026-12-16", 2200.0);
   r = schwab_snapshot_history(g_uid, "", "2026-12-15", "2026-12-15", "2026-12-17");
   TEST_ASSERT_NOT_NULL(strstr(r, "1 day recorded"));
   TEST_ASSERT_NOT_NULL(strstr(r, "labels=[\"2026-12-15\"]"));
   free(r);

   r = schwab_snapshot_history(g_uid, "", "2026-02-30", "", "2026-12-17");
   TEST_ASSERT_EQUAL_CHAR('\x01', r[0]);
   free(r);
   r = schwab_snapshot_history(g_uid, "", "2026-12-16", "2026-12-14", "2026-12-17");
   TEST_ASSERT_EQUAL_CHAR('\x01', r[0]);
   free(r);
   r = schwab_snapshot_history(g_uid, "", "", "2026-12-14", "2026-12-17");
   TEST_ASSERT_EQUAL_CHAR('\x01', r[0]);
   free(r);
   r = schwab_snapshot_history(g_uid, "2w", "", "", "2026-12-17");
   TEST_ASSERT_EQUAL_CHAR('\x01', r[0]);
   free(r);
}

/* Over 60 days, the series is strided and keeps the last day. */
static void test_history_series_is_bounded(void) {
   char date[16];
   int saved = 0;
   for (int m = 1; m <= 6; m++) {
      for (int d = 1; d <= 28; d++) {
         snprintf(date, sizeof(date), "2026-%02d-%02d", m, d);
         save_day(date, 1000.0 + saved++);
      }
   }
   char *r = schwab_snapshot_history(g_uid, "", "", "", "2026-12-17");
   TEST_ASSERT_NOT_NULL(r);
   const char *labels = strstr(r, "labels=[");
   TEST_ASSERT_NOT_NULL(labels);
   int points = 0;
   for (const char *c = labels; *c && *c != ']'; c++) {
      points += *c == ',' ? 1 : 0;
   }
   TEST_ASSERT_LESS_OR_EQUAL_INT(60, points + 1);
   TEST_ASSERT_NOT_NULL(strstr(r, "\"2026-06-28\"]"));
   free(r);
}

/* 1mo back from Mar 31 is Feb 28, not Mar 3. */
static void test_history_month_end_range(void) {
   save_day("2026-01-15", 2000.0);
   char *r = schwab_snapshot_history(g_uid, "1mo", "", "", "2026-03-31");
   TEST_ASSERT_NOT_NULL(strstr(r, "history, 2026-02-28 to 2026-03-31"));
   free(r);
}

/* Sixty days fit the series whole. */
static void test_history_sixty_days_unstrided(void) {
   char date[16];
   for (int i = 0; i < 60; i++) {
      snprintf(date, sizeof(date), "2026-%02d-%02d", 1 + i / 28, 1 + i % 28);
      save_day(date, 1000.0 + i);
   }
   char *r = schwab_snapshot_history(g_uid, "", "", "", "2026-12-17");
   TEST_ASSERT_NULL(strstr(r, "every few"));
   TEST_ASSERT_NOT_NULL(strstr(r, "value=[1500.00,1501.00,"));
   TEST_ASSERT_NOT_NULL(strstr(r, "1559.00]"));
   free(r);
}

/* A window wholly before the record says where it starts; a start in the
 * future says so. */
static void test_history_window_before_record(void) {
   save_day("2026-06-01", 2000.0);
   char *r = schwab_snapshot_history(g_uid, "", "2025-01-01", "2025-02-01", "2026-12-17");
   TEST_ASSERT_NOT_NULL(strstr(r, "record starts on 2026-06-01"));
   free(r);
   r = schwab_snapshot_history(g_uid, "", "2027-01-01", "", "2026-12-17");
   TEST_ASSERT_EQUAL_CHAR('\x01', r[0]);
   TEST_ASSERT_NOT_NULL(strstr(r, "future"));
   free(r);
}

/* ===== the daily job ===== */

/* 2026-12-15 is a Tuesday; EST is UTC-5. */
#define TUE_1645_ET ((time_t)1797371100) /* 2026-12-15 21:45 UTC */
#define MIN 60

static void test_job_waits_for_run_time_and_trading_day(void) {
   link_schwab(g_uid);
   schwab_snapshot_run_daily(TUE_1645_ET - 30 * MIN); /* 16:15 ET */
   TEST_ASSERT_EQUAL_INT(0, s_fetch_calls);
   schwab_snapshot_run_daily(TUE_1645_ET + 4 * 86400); /* Saturday */
   TEST_ASSERT_EQUAL_INT(0, s_fetch_calls);
   g_schwab_snapshot_config.snapshot_enabled = false;
   schwab_snapshot_run_daily(TUE_1645_ET + 86400);
   TEST_ASSERT_EQUAL_INT(0, s_fetch_calls);
}

/* A run records each linked user once; later ticks that day fetch nothing. */
static void test_job_records_once(void) {
   link_schwab(g_uid);
   const time_t wed = TUE_1645_ET + 86400;
   schwab_snapshot_run_daily(wed);
   TEST_ASSERT_EQUAL_INT(1, s_fetch_calls);
   TEST_ASSERT_TRUE(schwab_snapshot_exists(g_uid, "2026-12-16"));
   /* A first snapshot's flows run from that date's Eastern midnight to now. */
   TEST_ASSERT_EQUAL_INT64(wed - (16 * 3600 + 45 * 60), s_flows_from);
   TEST_ASSERT_EQUAL_INT64(wed, s_flows_to);
   /* Flows: …1111 read, …2222 unknown. */
   TEST_ASSERT_EQUAL_INT64(1, query_int("SELECT COUNT(*) FROM stocks_snapshots WHERE deposits IS "
                                        "NULL"));
   schwab_snapshot_run_daily(wed + 15 * MIN);
   schwab_snapshot_run_daily(wed + 3 * 3600);
   TEST_ASSERT_EQUAL_INT(1, s_fetch_calls);
   TEST_ASSERT_EQUAL_INT(0, s_alerts);
}

/* A stored snapshot is the guard across a restart (the in-memory guard is
 * empty then): a user who has today's snapshot is not fetched again. */
static void test_job_skips_user_with_snapshot(void) {
   link_schwab(g_uid);
   save_day("2026-12-17", 2000.0);
   schwab_snapshot_run_daily(TUE_1645_ET + 2 * 86400);
   TEST_ASSERT_EQUAL_INT(0, s_fetch_calls);
}

/* A refused token records the day as skipped, alerts once, retries hourly, and
 * a later success replaces the skip.  Nothing is invented meanwhile. */
static void test_job_failure_skip_retry(void) {
   link_schwab(g_uid);
   const time_t fri = TUE_1645_ET + 3 * 86400; /* 2026-12-18 */
   s_fetch_rc = SCHWAB_RC_AUTH;
   schwab_snapshot_run_daily(fri);
   TEST_ASSERT_EQUAL_INT(1, s_fetch_calls);
   TEST_ASSERT_FALSE(schwab_snapshot_exists(g_uid, "2026-12-18"));
   TEST_ASSERT_EQUAL_INT64(1, query_int("SELECT COUNT(*) FROM stocks_snapshot_skips WHERE "
                                        "snap_date = '2026-12-18' AND reason LIKE '%re-link%'"));
   TEST_ASSERT_EQUAL_INT64(0, query_int("SELECT COUNT(*) FROM stocks_snapshots"));
   TEST_ASSERT_EQUAL_INT(1, s_alerts);
   TEST_ASSERT_NOT_NULL(strstr(s_alert_text, "2026-12-18"));
   TEST_ASSERT_EQUAL_INT(0, s_missed); /* a tab was open */

   schwab_snapshot_run_daily(fri + 15 * MIN); /* inside the retry gap */
   TEST_ASSERT_EQUAL_INT(1, s_fetch_calls);
   schwab_snapshot_run_daily(fri + 61 * MIN); /* retried, still failing: no new banner */
   TEST_ASSERT_EQUAL_INT(2, s_fetch_calls);
   TEST_ASSERT_EQUAL_INT(1, s_alerts);

   char *r = schwab_snapshot_history(g_uid, "", "", "", "2026-12-19");
   TEST_ASSERT_NOT_NULL(strstr(r, "2026-12-18: Schwab refused the login"));
   TEST_ASSERT_NOT_NULL(strstr(r, "No value was recorded in this window"));
   free(r);

   s_fetch_rc = SCHWAB_RC_OK;
   schwab_snapshot_run_daily(fri + 122 * MIN);
   TEST_ASSERT_EQUAL_INT(3, s_fetch_calls);
   TEST_ASSERT_TRUE(schwab_snapshot_exists(g_uid, "2026-12-18"));
   TEST_ASSERT_EQUAL_INT64(0, query_int("SELECT COUNT(*) FROM stocks_snapshot_skips"));
   schwab_snapshot_run_daily(fri + 183 * MIN);
   TEST_ASSERT_EQUAL_INT(3, s_fetch_calls);
}

/* Flows start after the previous snapshot, so one made on a skipped day or a
 * weekend still lands before the value it moved.  With no tab open, the
 * failure notice is queued for the next connect. */
static void test_job_flow_window_and_queued_notice(void) {
   link_schwab(g_uid);
   save_day("2026-12-17", 2000.0);             /* taken_at 1000 */
   const time_t tue = TUE_1645_ET + 7 * 86400; /* 2026-12-22 */
   schwab_snapshot_run_daily(tue);
   TEST_ASSERT_EQUAL_INT64(1001, s_flows_from);
   TEST_ASSERT_EQUAL_INT64(tue, s_flows_to);

   s_alert_clients = 0;
   s_fetch_rc = SCHWAB_RC_HTTP;
   schwab_snapshot_run_daily(tue + 86400);
   TEST_ASSERT_EQUAL_INT(1, s_alerts);
   TEST_ASSERT_EQUAL_INT(1, s_missed);
}

/* An unlinked user is never fetched or marked skipped. */
static void test_job_ignores_unlinked_users(void) {
   schwab_snapshot_run_daily(TUE_1645_ET + 6 * 86400); /* Mon 2026-12-21 */
   TEST_ASSERT_EQUAL_INT(0, s_fetch_calls);
   TEST_ASSERT_EQUAL_INT64(0, query_int("SELECT COUNT(*) FROM stocks_snapshot_skips"));
}

/* ===== [stocks] settings ===== */

static void parse_stocks(const char *text) {
   char buf[256];
   snprintf(buf, sizeof(buf), "%s", text);
   toml_table_t *root = toml_parse(buf, NULL, 0);
   TEST_ASSERT_NOT_NULL(root);
   schwab_snapshot_config_parse(toml_table_in(root, "stocks"), &g_schwab_snapshot_config);
   toml_free(root);
}

static void test_config_parse_and_write(void) {
   parse_stocks("[stocks]\nsnapshot_enabled = false\nsnapshot_time = \"17:05\"\n");
   TEST_ASSERT_FALSE(g_schwab_snapshot_config.snapshot_enabled);
   TEST_ASSERT_EQUAL_INT(17 * 60 + 5, g_schwab_snapshot_config.snapshot_minute);

   parse_stocks("[stocks]\nsnapshot_time = \"25:00\"\n"); /* not a time: kept */
   TEST_ASSERT_EQUAL_INT(17 * 60 + 5, g_schwab_snapshot_config.snapshot_minute);
   parse_stocks("[stocks]\nsnapshot_time = \"13:30\"\n"); /* before the close */
   TEST_ASSERT_EQUAL_INT(16 * 60, g_schwab_snapshot_config.snapshot_minute);

   g_schwab_snapshot_config.snapshot_minute = 18 * 60 + 7;
   char out[256] = "[stocks]\n";
   FILE *fp = fmemopen(out + strlen(out), sizeof(out) - strlen(out), "w");
   TEST_ASSERT_NOT_NULL(fp);
   schwab_snapshot_config_write(fp, &g_schwab_snapshot_config);
   fclose(fp);
   TEST_ASSERT_NOT_NULL(strstr(out, "snapshot_enabled = false"));
   TEST_ASSERT_NOT_NULL(strstr(out, "snapshot_time = \"18:07\""));
   g_schwab_snapshot_config.snapshot_enabled = true;
   g_schwab_snapshot_config.snapshot_minute = 0;
   parse_stocks(out);
   TEST_ASSERT_FALSE(g_schwab_snapshot_config.snapshot_enabled);
   TEST_ASSERT_EQUAL_INT(18 * 60 + 7, g_schwab_snapshot_config.snapshot_minute);
}

int main(void) {
   UNITY_BEGIN();
   RUN_TEST(test_save_stores_accounts_and_holdings);
   RUN_TEST(test_save_same_date_replaces);
   RUN_TEST(test_skip_then_snapshot);
   RUN_TEST(test_user_delete_cascades);
   RUN_TEST(test_history_series);
   RUN_TEST(test_history_reports_skips_and_gaps);
   RUN_TEST(test_history_today_and_before_first_not_missing);
   RUN_TEST(test_history_flows);
   RUN_TEST(test_history_window_and_errors);
   RUN_TEST(test_history_series_is_bounded);
   RUN_TEST(test_job_waits_for_run_time_and_trading_day);
   RUN_TEST(test_job_records_once);
   RUN_TEST(test_job_skips_user_with_snapshot);
   RUN_TEST(test_job_failure_skip_retry);
   RUN_TEST(test_job_flow_window_and_queued_notice);
   RUN_TEST(test_job_ignores_unlinked_users);
   RUN_TEST(test_history_month_end_range);
   RUN_TEST(test_history_sixty_days_unstrided);
   RUN_TEST(test_history_window_before_record);
   RUN_TEST(test_config_parse_and_write);
   return UNITY_END();
}
