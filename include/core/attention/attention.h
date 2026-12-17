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
 * SAGE proactive-attention subsystem — public API.  P0: conversationally-managed
 * "watches" (per-user DB rows, created/muted by the `attention` LLM tool and a
 * WebUI panel) are evaluated on the main-loop heartbeat against the live STAT /
 * suit / component telemetry snapshots; a deterministic gate (threshold /
 * slope / absence + hysteresis + backoff + TTL) decides what fires, a trivial
 * policy maps the watch's notify level to a delivery mode, and delivery reuses
 * the scheduler alert path (spoken + banner).  Every processed event is written
 * to attention_log.  The judge (P2) and urgency tiers/budgets (P1) slot into the
 * existing seams without restructuring ingest, gate, or log.  See
 * docs/PROACTIVE_ATTENTION_DESIGN.md (Track A / P0).
 */

#ifndef ATTENTION_H
#define ATTENTION_H

#include <stdbool.h>
#include <stdint.h>
#include <time.h>

#ifdef __cplusplus
extern "C" {
#endif

/* --- field sizes (design §5; static allocation, fixed-size strings) --- */
#define SAGE_EVENT_KEY_LEN 64
#define SAGE_SOURCE_LEN 16
#define SAGE_TYPE_LEN 32
#define SAGE_SUMMARY_LEN 256
#define SAGE_ENTITY_LEN 64
#define SAGE_ENTITY_COUNT 3
/* P0 never populates raw_json (it's the P2-judge context seam); keep it small
 * for now — P2 can enlarge it or move it to a heap/side table when the judge
 * lands.  Carrying 1 KB by value through the event queue/batch is dead weight. */
#define SAGE_RAW_JSON_LEN 256
#define SAGE_GATE_RULE_LEN \
   64 /* >= SAGE_WATCH_NAME_LEN so a watch name isn't truncated in the log */
#define SAGE_PRIVACY_LEN 8
#define SAGE_DELIVER_TO_LEN 64

#define SAGE_WATCH_NAME_LEN 64
#define SAGE_METRIC_LEN 48
#define SAGE_DIRECTION_LEN 8
#define SAGE_SOURCE_TAG_LEN 16

/* Owner user for seeded safety watches + un-attributed telemetry alerts in the
 * single-owner deployment.  Watches are per-user from day one; multi-user
 * routing folds in with the presence/speaker-ID work. */
#define ATTENTION_OWNER_USER_ID 1

/* Per-user watch cap (also the list-buffer bound for callers). */
#define SAGE_MAX_WATCHES_PER_USER 64

/** What a watch REQUESTS when it fires (persisted on the watch). */
typedef enum {
   SAGE_NOTIFY_DIGEST = 0,  /* log only in P0 (P1 folds into briefings) */
   SAGE_NOTIFY_AMBIENT = 1, /* WebUI/HUD banner, no voice */
   SAGE_NOTIFY_ALERT = 2    /* spoken + banner */
} sage_notify_t;

/** What policy DECIDES (distinct from notify so P1 can demote under budget). */
typedef enum {
   SAGE_MODE_DROP = 0,
   SAGE_MODE_DIGEST = 1,
   SAGE_MODE_AMBIENT = 2,
   SAGE_MODE_ALERT = 3
} sage_delivery_mode_t;

/** Gate rule family. */
typedef enum {
   SAGE_RULE_THRESHOLD = 0, /* value crosses below/above a band edge */
   SAGE_RULE_SLOPE = 1,     /* rate-of-change over a window */
   SAGE_RULE_ABSENCE = 2,   /* a feed went silent (age > threshold) */
   SAGE_RULE_MATCH = 3      /* discrete event pattern (P1 push sources) */
} sage_rule_type_t;

/** Rule direction.  Threshold rules use BELOW/ABOVE (a level); slope rules use
 * RISING/FALLING (a rate of change).  The two vocabularies don't mix on the wire:
 * a threshold watch speaks above/below, a slope watch speaks rising/falling. */
typedef enum {
   SAGE_DIR_BELOW = 0,
   SAGE_DIR_ABOVE = 1,
   SAGE_DIR_RISING = 2, /* slope only: rate climbing >= slope_per_min */
   SAGE_DIR_FALLING = 3 /* slope only: rate dropping <= -slope_per_min */
} sage_direction_t;

/**
 * One normalized attention event (design §5).  Produced by the gate when a
 * watch fires, carried through policy to delivery + attention_log.  The
 * raw_json / entities / privacy / deliver_to fields are present-but-unused
 * seams so P1/P2 add no fields.
 */
typedef struct {
   char event_key[SAGE_EVENT_KEY_LEN];                /* stable dedup/backoff key */
   char source[SAGE_SOURCE_LEN];                      /* "stat"|"suit"|"component"|"sched" */
   char type[SAGE_TYPE_LEN];                          /* "threshold"|"slope"|"absence" */
   char summary[SAGE_SUMMARY_LEN];                    /* one-line, ready to speak/display */
   char entities[SAGE_ENTITY_COUNT][SAGE_ENTITY_LEN]; /* memory-graph names (P2) */
   double magnitude;                                  /* source-normalized 0.0-1.0 */
   int64_t observed_at;                               /* epoch ms */
   int64_t ttl_ms;                                    /* opportunity window; expired => DROP */
   char raw_json[SAGE_RAW_JSON_LEN];                  /* compact context slice (P2 judge) */
   /* gate output, carried to policy/log */
   char gate_rule[SAGE_GATE_RULE_LEN];
   sage_notify_t notify;
   char privacy[SAGE_PRIVACY_LEN];       /* P0 always "public" */
   char deliver_to[SAGE_DELIVER_TO_LEN]; /* empty in P0 */
   int64_t rule_id;                      /* originating watch id (0 if none) */
   int user_id;                          /* owner of the watch */
} sage_event_t;

/**
 * A watch — the runtime form of an attention_rules row.  Created/edited/muted
 * conversationally (the `attention` LLM tool) or via the WebUI Watches panel.
 * NAN threshold/hysteresis means "use the catalog default for this metric".
 */
typedef struct {
   int64_t id;
   int user_id;
   char name[SAGE_WATCH_NAME_LEN];
   char metric[SAGE_METRIC_LEN]; /* catalog key */
   sage_rule_type_t rule_type;
   sage_direction_t direction;
   double threshold;  /* NAN => catalog default */
   double hysteresis; /* NAN => catalog default */
   double slope_per_min;
   int slope_window_sec;
   int absence_after_sec;
   sage_notify_t notify;
   int ttl_min;
   bool enabled;
   bool named;          /* true => name is user-chosen (spoken in alerts + system won't
                         * regenerate it); false => system-owned auto-name */
   int64_t muted_until; /* 0 = not muted (P1 timed-snooze) */
   char source_tag[SAGE_SOURCE_TAG_LEN]; /* voice|webui|seed */
} sage_watch_t;

/**
 * One watch's live reading — the volatile half of a watch, streamed at ~1 Hz to
 * a subscribed Watches panel so its gauges tick live (see
 * attention_readings_snapshot / the WebUI watch_readings push).  Carries only the
 * moving number keyed by watch id; the rule structure travels once via watch_list.
 */
typedef struct {
   int64_t id;       /* watch id (the client indexes readings by this) */
   bool has_current; /* false => the metric source hasn't reported */
   double value;     /* live value; meaningful iff has_current && isfinite(value) */
   bool breaching;   /* authoritative hysteresis-aware breach state (see
                      * attention_watch_breaching) — powers the live panel tint */
} sage_reading_t;

/**
 * Cumulative self-monitoring counters (never reset; a consumer computes deltas).
 * `evaluations` counts watch evaluations (one per enabled watch per tick), not
 * distinct ingested events.  The §9.9 per-source liveness check is a P0 deferral.
 */
typedef struct {
   uint64_t evaluations; /* watch evaluations performed */
   uint64_t gate_passed; /* watches that fired an event */
   uint64_t delivered;
   uint64_t expired;
   uint64_t dropped;
} attention_metrics_t;

/* =============================================================================
 * Lifecycle + heartbeat
 * ============================================================================= */

/** Initialize: load watches from the DB, seed safety watches on first run. */
int attention_init(void);

/** Free state (cache + queue). */
void attention_shutdown(void);

/** True when [attention] enabled (delivery + evaluation active). */
bool attention_is_enabled(void);

/** Advance one heartbeat step: poll → gate → policy → deliver → log. */
void attention_tick(time_t now);

/**
 * @brief Push a proactive-attention banner to a user's WebUI/HUD sessions.
 *
 * SAGE's own notification channel (distinct from the scheduler's) so alerts show
 * an "ATTENTION" badge and never inherit the scheduler's chime.  @level is
 * "alert" (accompanied by voice) or "ambient" (silent banner).  Weak default
 * stub when built without the WebUI; strong override in webui_broadcasts.c.
 * @return the number of the user's clients it was sent to (0 when none is open).
 */
int webui_broadcast_attention_alert(int user_id, const char *summary, const char *level);

/** Reload the in-memory watch cache from the DB (after any mutation). */
int attention_reload(void);

/** Copy out the current self-monitoring counters. */
void attention_get_metrics(attention_metrics_t *out);

/* =============================================================================
 * Metric catalog (the NL <-> metric bridge; used by the tool + WebUI)
 * ============================================================================= */

/** Number of catalog metrics. */
int attention_catalog_count(void);

/** Catalog key at index i (stable enum for the tool schema), or NULL. */
const char *attention_catalog_key(int i);

/** Human label for a catalog key (e.g. "CO2"), or NULL if unknown. */
const char *attention_catalog_label(const char *key);

/** Unit string for a catalog key (e.g. "ppm"), or "" if none/unknown. */
const char *attention_catalog_unit(const char *key);

/** True if @key is a known catalog metric. */
bool attention_catalog_has(const char *key);

/** Default rule-kind for @key ("threshold"/"slope"/"absence"/"match"), or NULL.
 * Lets the panel gate its condition editor (e.g. offer rising/falling only on a
 * numeric level metric, not an absence feed). */
const char *attention_catalog_rule_type(const char *key);

/** Default direction wire-string for @key ("above"/"below"/…), or NULL. */
const char *attention_catalog_default_direction(const char *key);

/** Default threshold for @key (0.0 if unknown). */
double attention_catalog_default_threshold(const char *key);

/**
 * Current live value for a catalog metric (snapshots its source, runs the
 * reader).  For absence metrics @value is the feed age in seconds.
 * @return true if the value is present, false if the source hasn't reported.
 */
bool attention_metric_current(const char *key, double *value);

/**
 * Snapshot the live reading of every watch owned by @user_id.  Samples all metric
 * sources ONCE, then reads each of the user's watches from the in-memory cache —
 * so N watches cost one ingest, unlike N separate attention_metric_current calls.
 * Fills up to @max entries into @out and returns the count via @out_count.  A user
 * with no watches yields count 0 (still SUCCESS).  This is the per-tick source for
 * the WebUI watch_readings gauge stream.
 *
 * Unlike attention_tick (which skips disabled/muted watches from evaluation), this
 * reports ALL of the user's watches regardless of enabled/muted state — the panel
 * gauge shows the live value even for a paused watch, so the reading set matches
 * the watch_list set the client already renders.
 * @return SUCCESS (even for 0 watches); FAILURE only on a bad argument.
 */
int attention_readings_snapshot(int user_id, sage_reading_t *out, int max, int *out_count);

/**
 * Authoritative "is this watch currently in breach" — the same hysteresis-aware
 * latch that gates whether an alert fires (the gate's per-watch `armed` state), NOT
 * a raw current-vs-threshold compare (which flickers in the hysteresis band).  True
 * only for an enabled watch the heartbeat has actually evaluated and that is
 * currently latched in-breach; disabled / never-evaluated / recovered => false.
 * Reads the live in-memory cache by (@user_id, @id) — user-scoped like the rest of
 * the SAGE surface, so a mismatched owner returns false and it can't become a
 * cross-user breach oracle.  The value is up to one tick / ~1s stale, and for a
 * threshold watch whose source went silent it reflects the last known state (pair
 * with the reading's has_current if that matters).  Returns false for an unknown or
 * non-owned id.
 */
bool attention_watch_breaching(int user_id, int64_t id);

/* =============================================================================
 * Enum <-> wire-string serialization
 *
 * The `attention` LLM tool and the WebUI Watches panel both read and write the
 * same attention_rules rows, so the string forms of these enums are a wire
 * contract — a watch created by voice must render identically in the panel.
 * These are the canonical serializers (kept beside the enums they mirror) so the
 * two surfaces can't drift.  *_from_str return @fallback for NULL/empty/unknown.
 * ============================================================================= */

const char *sage_notify_to_str(sage_notify_t n);
sage_notify_t sage_notify_from_str(const char *s, sage_notify_t fallback);
const char *sage_direction_to_str(sage_direction_t d);
sage_direction_t sage_direction_from_str(const char *s, sage_direction_t fallback);
const char *sage_rule_type_to_str(sage_rule_type_t r);

/** Clamp a seconds value (e.g. an absence window) to a sane [0, 604800] range. */
int attention_clamp_seconds(double v);

/* =============================================================================
 * Watch management (tool + WebUI CRUD; each mutation reloads the cache)
 * ============================================================================= */

/* attention_watch_add/update return this (in addition to SUCCESS/FAILURE) when a
 * user-supplied name collides with another of the user's watches. */
#define ATTENTION_NAME_TAKEN 2

/** Strip C0 control chars + DEL from a user-supplied watch @name, in place (the
 * name is spoken + broadcast verbatim).  Shared by the tool + WebUI ingest paths. */
void attention_sanitize_name(char *name);

/**
 * Resolve a rule-KIND override ("slope"/"threshold"; NULL/empty/other = no change)
 * onto @w, seeding sane direction defaults for the new kind.  Shared by the WebUI
 * panel and the `attention` tool so kind-switch rules can't drift.  Absence/match
 * kinds are not switchable.  @return SUCCESS, or FAILURE with *err_out set to a
 * static message on an illegal switch.
 */
int attention_resolve_rule_kind(sage_watch_t *w, const char *rule_type_str, const char **err_out);

/**
 * Validate a watch's trigger/direction after overrides: a slope watch needs a
 * positive rate + a rising/falling direction; a threshold watch needs above/below.
 * Shared validator (WS-agnostic).  @return SUCCESS, or FAILURE with *err_out set.
 */
int attention_validate_watch_trigger(const sage_watch_t *w, const char **err_out);

/**
 * Populate @out with the catalog defaults for @metric (rule type, direction,
 * threshold, hysteresis, absence window, notify level) for @user_id — the
 * starting point the tool/WebUI override before attention_watch_add.  Returns
 * FAILURE if @metric is not a known catalog key.
 */
int attention_watch_template(const char *metric, int user_id, sage_watch_t *out);

/** Create/enable a watch. @out_id optional. NAN threshold => catalog default. */
int attention_watch_add(const sage_watch_t *watch, int64_t *out_id);

/** Update threshold/notify/direction on an existing watch (by id, user-scoped). */
int attention_watch_update(int user_id, int64_t id, const sage_watch_t *watch);

/** Enable/disable a watch by id (user-scoped). */
int attention_watch_set_enabled(int user_id, int64_t id, bool enabled);

/** Delete a watch by id (user-scoped). */
int attention_watch_remove(int user_id, int64_t id);

/** Copy up to @max watches for @user_id into @out; returns count via @out_count. */
int attention_watch_list(int user_id, sage_watch_t *out, int max, int *out_count);

/**
 * Find an existing watch with the SAME metric AND identical firing config as @w
 * (compared post-default-resolution) — the identical-condition dedup target for an
 * additive `watch` create, so a repeated identical request updates rather than
 * duplicates.  @return SUCCESS + @out on a match; FAILURE otherwise.
 */
int attention_watch_find_identical(int user_id, const sage_watch_t *w, sage_watch_t *out);

/** Find a watch by its (case-insensitive, per-user-unique) @name.  DB-backed. */
int attention_watch_find_by_name(int user_id, const char *name, sage_watch_t *out);

/** Find a watch by @id (user-scoped).  DB-backed. */
int attention_watch_find_by_id(int user_id, int64_t id, sage_watch_t *out);

/**
 * List all of @user_id's watches whose metric is @prefix exactly or lives under it
 * as a component (e.g. "stat.cpu" matches "stat.cpu.temp"; "stat" matches all
 * "stat.*").  Fills up to @max into @out; count via @out_count.  DB-backed.
 */
int attention_watch_list_by_metric_prefix(int user_id,
                                          const char *prefix,
                                          sage_watch_t *out,
                                          int max,
                                          int *out_count);

/**
 * Generate a readable, per-user-unique auto-name for @w from its condition
 * (e.g. "CO2 above 1200", "temp rising", "helmet link silent"), excluding @w's own
 * row so a regenerated name doesn't collide with itself.  Writes into @out.
 */
int attention_watch_auto_name(const sage_watch_t *w, char *out, size_t out_sz);

#ifdef __cplusplus
}
#endif

#endif /* ATTENTION_H */
