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
 * Schema migration v120: the portfolio value history the stocks tool records
 * once per trading day after the close (Schwab serves no past account values).
 * stocks_snapshots holds one row per account per date, stocks_snapshot_holdings
 * its positions, and stocks_snapshot_skips the dates a recording failed.
 */

#define AUTH_DB_INTERNAL_ALLOWED

#include <sqlite3.h>

#include "auth/auth_db.h"
#include "auth/auth_db_internal.h"
#include "logging.h"

/* snap_date is the US/Eastern trading date, YYYY-MM-DD.  account is the masked
 * label ("…1234"): DAWN never stores more of an account number than that.
 * deposits (>= 0) and withdrawals (<= 0) are the external cash flows since the
 * account's previous snapshot (from that date's midnight for a first one), so
 * every flow falls between the two values it moved; NULL when Schwab's
 * transactions couldn't be read, so a later return calculation knows the
 * flows are unknown rather than zero. */
#define V120_SQL                                                                      \
   "CREATE TABLE IF NOT EXISTS stocks_snapshots ("                                    \
   "  user_id INTEGER NOT NULL REFERENCES users(id) ON DELETE CASCADE,"               \
   "  snap_date TEXT NOT NULL,"                                                       \
   "  account TEXT NOT NULL,"                                                         \
   "  total_value REAL NOT NULL,"                                                     \
   "  cash REAL NOT NULL,"                                                            \
   "  deposits REAL,"                                                                 \
   "  withdrawals REAL,"                                                              \
   "  taken_at INTEGER NOT NULL,"                                                     \
   "  PRIMARY KEY(user_id, snap_date, account));"                                     \
   "CREATE TABLE IF NOT EXISTS stocks_snapshot_holdings ("                            \
   "  user_id INTEGER NOT NULL,"                                                      \
   "  snap_date TEXT NOT NULL,"                                                       \
   "  account TEXT NOT NULL,"                                                         \
   "  symbol TEXT NOT NULL,"                                                          \
   "  quantity REAL NOT NULL,"                                                        \
   "  price REAL NOT NULL,"                                                           \
   "  market_value REAL NOT NULL,"                                                    \
   "  cost_basis REAL NOT NULL,"                                                      \
   "  FOREIGN KEY(user_id, snap_date, account)"                                       \
   "    REFERENCES stocks_snapshots(user_id, snap_date, account) ON DELETE CASCADE);" \
   "CREATE INDEX IF NOT EXISTS idx_stocks_snapshot_holdings"                          \
   "  ON stocks_snapshot_holdings(user_id, snap_date, account);"                      \
   "CREATE TABLE IF NOT EXISTS stocks_snapshot_skips ("                               \
   "  user_id INTEGER NOT NULL REFERENCES users(id) ON DELETE CASCADE,"               \
   "  snap_date TEXT NOT NULL,"                                                       \
   "  reason TEXT NOT NULL,"                                                          \
   "  recorded_at INTEGER NOT NULL,"                                                  \
   "  PRIMARY KEY(user_id, snap_date));"

int auth_db_migrations_v120(sqlite3 *db) {
   char *errmsg = NULL;
   if (sqlite3_exec(db, V120_SQL, NULL, NULL, &errmsg) != SQLITE_OK) {
      OLOG_ERROR("auth_db: v120 portfolio history tables failed: %s", errmsg ? errmsg : "unknown");
      sqlite3_free(errmsg);
      return AUTH_DB_FAILURE;
   }
   return AUTH_DB_SUCCESS;
}
