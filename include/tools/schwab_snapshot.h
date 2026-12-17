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
 * Portfolio value history store.  Schwab serves only the current account
 * values, so DAWN records them itself once per trading day (schwab_snapshot_job.c)
 * in auth.db: stocks_snapshots (one row per account per date), its holdings, and
 * stocks_snapshot_skips (the dates a recording failed, with why).  This module
 * writes those rows and renders the stocks tool's 'portfolio_history' answer.
 */

#ifndef SCHWAB_SNAPSHOT_H
#define SCHWAB_SNAPSHOT_H

#include <stdbool.h>
#include <stdint.h>

#include "tools/schwab_portfolio.h"

#define SCHWAB_SNAP_DATE_LEN 11    /* "YYYY-MM-DD" + NUL */
#define SCHWAB_SNAP_REASON_MAX 160 /* a skip's reason, as stored and shown */
#define SCHWAB_SNAP_MAX_USERS 64   /* linked users one daily run records */

/**
 * Store @p p as @p user_id's snapshot for @p date (YYYY-MM-DD, US/Eastern),
 * replacing any earlier one for that date and clearing a skip recorded for it,
 * in one transaction.  @p flows holds the external cash flows since the
 * previous snapshot of the accounts whose transactions were read; an account
 * not in it is stored with unknown (NULL) flows.  @return SUCCESS or FAILURE
 * (nothing changed).
 */
int schwab_snapshot_save(int user_id,
                         const char *date,
                         const schwab_portfolio_t *p,
                         const schwab_flow_t *flows,
                         int n_flows,
                         int64_t taken_at);

/**
 * Record that @p user_id's snapshot for @p date failed, with @p reason.  A
 * repeat for the same date updates the reason.  @p first_out (optional) is set
 * true when the date had no skip recorded before.  @return SUCCESS or FAILURE.
 */
int schwab_snapshot_record_skip(int user_id,
                                const char *date,
                                const char *reason,
                                int64_t at,
                                bool *first_out);

/** When @p user_id's latest snapshot before @p before_date was taken (epoch
 *  seconds), or 0 when there is none: where the next one's cash flows start. */
int64_t schwab_snapshot_last_taken(int user_id, const char *before_date);

/** True when @p user_id has a snapshot stored for @p date. */
bool schwab_snapshot_exists(int user_id, const char *date);

/**
 * The users with a Schwab link (an oauth_tokens row for provider "schwab"), up
 * to @p max, into @p ids; @p n_out receives the count.  @return SUCCESS or FAILURE.
 */
int schwab_snapshot_linked_users(int *ids, int max, int *n_out);

/**
 * The stocks tool's 'portfolio_history' answer for @p user_id: total value per
 * recorded date as a chartable series, the change over the window, the days a
 * recording was skipped (with why), and the trading days nothing was recorded.
 * @p start / @p end are optional YYYY-MM-DD bounds; without @p start, @p range
 * (1mo/3mo/6mo/1y/5y/ytd) sets the window, and without either all history is
 * used.  @p today is the current US/Eastern date (YYYY-MM-DD): a window ends
 * there, and only days before it can be missing.  Returns an owned string;
 * failures are prefixed with TOOL_RESULT_ERROR_MARK.  NULL only on OOM.
 */
char *schwab_snapshot_history(int user_id,
                              const char *range,
                              const char *start,
                              const char *end,
                              const char *today);

#endif /* SCHWAB_SNAPSHOT_H */
