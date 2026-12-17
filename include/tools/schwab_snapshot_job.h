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
 * The daily portfolio snapshot: once each trading day after the close, every
 * Schwab-linked user's account values and holdings are recorded (schwab_snapshot.h).
 * Driven from the auth maintenance thread, like the nightly memory decay; its
 * settings are the stocks tool's [stocks] section.
 */

#ifndef SCHWAB_SNAPSHOT_JOB_H
#define SCHWAB_SNAPSHOT_JOB_H

#include <stdbool.h>
#include <time.h>

#include "toml.h"

/** [stocks] settings. */
typedef struct {
   bool snapshot_enabled; /* record the daily snapshot (default true) */
   int snapshot_minute;   /* US/Eastern minute of day it runs from (default 16:30) */
} schwab_snapshot_config_t;

/** The live [stocks] settings (the stocks tool's config). */
extern schwab_snapshot_config_t g_schwab_snapshot_config;

/** Parse [stocks] into @p config (a schwab_snapshot_config_t). */
void schwab_snapshot_config_parse(toml_table_t *table, void *config);

/** Write [stocks]'s keys from @p config to @p fp (a FILE *). */
void schwab_snapshot_config_write(void *fp, const void *config);

/**
 * Record today's snapshot for every Schwab-linked user once @p now is past the
 * run time on a US trading day.  Called every maintenance tick; returns at once
 * when there is nothing to do.  A user whose snapshot fails gets the date
 * recorded as skipped (and a banner the first time) and is retried hourly until
 * midnight US/Eastern.  Single caller: the auth maintenance thread.
 */
void schwab_snapshot_run_daily(time_t now);

#endif /* SCHWAB_SNAPSHOT_JOB_H */
