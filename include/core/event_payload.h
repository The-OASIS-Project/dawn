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
 * Conversation-event payload construction (background jobs Phase 2).  Layer-1 leaf.
 *
 * ONE module owns the three things that must agree about an event payload: its
 * JSON shape, its redaction policy (§8.6), and its size cap (`[jobs]
 * event_chunk_cap`).  The DB layer (auth_db_events.c) deliberately stores what
 * it is given and inspects nothing, so if these three lived at the call sites
 * they would drift per-site — which is exactly how a secret eventually gets
 * persisted.
 *
 * REDACTION POLICY — CONTENT-based, deliberately NOT a name-allowlist and NOT
 * keyed on the tool's TOOL_CAP_SECRETS capability.  An allowlist would render
 * most args "<redacted>", gutting the observe surface Phase 2 exists to build;
 * a capability whole-redact erased benign device/event state (home_assistant,
 * calendar) whose secret lives in secrets.toml and never appears in the args or
 * results.  This is a personal assistant — "the state of my HA" is not a secret.
 * Two cheap rules catch a real credential wherever it appears:
 *
 *   1. key-name pattern  (pass/secret/token/key/credential/auth/bearer)
 *   2. value shape       ("sk-…", "Bearer …", long unbroken base64/hex runs)
 *
 * Applied per-arg on tool_call; tool_result bodies are stored readable (a tool
 * does not echo its own config credential).  Residual: a secret embedded in
 * freeform result text is not scrubbed — close it with a substring scrubber only
 * if a real case appears.  Recorded in docs/BACKGROUND_JOBS_DESIGN.md §8.6.
 */

#ifndef EVENT_PAYLOAD_H
#define EVENT_PAYLOAD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Placeholder substituted for a redacted value. */
#define EVENT_REDACTED_MARKER "<redacted>"

/**
 * @brief Truncate @p len to a UTF-8 code-point boundary at or below itself.
 *
 * Inspects the FIRST EXCLUDED byte and walks back, so the kept prefix
 * [0, result) never ends mid-sequence.  Checking the last *included* byte
 * instead stops on a lead byte and keeps an unterminated code point — a real
 * bug that a PR review on this program proposed as a "fix"; verified across
 * every truncation offset of mixed ASCII/2-byte/3-byte input.
 *
 * @param s   Buffer whose byte at @p len (the first EXCLUDED byte) is READ — so
 *            it must be accessible, i.e. the buffer is at least @p len + 1 bytes
 *            (a NUL-terminated C string of length >= @p len satisfies this).
 * @param len Desired cut point.
 * @return Adjusted length, <= @p len.
 */
size_t event_payload_utf8_floor(const char *s, size_t len);

/**
 * @brief Build a redacted, capped `tool_call` payload.
 *
 * @param tool_name Tool being invoked (recorded in the payload for display).
 * @param args_json Raw arguments JSON (LLM-generated); may be NULL.
 * @param tool_call_id Provider correlation id (emitted as `tool_call_id` when non-empty) so a
 *        consumer can pair a later tool_result to this call; may be NULL.
 * @param iteration Tool-loop iteration index (0-based) this step belongs to, emitted as `iter`
 *        so a live consumer seals its pill group per iteration — matching reload's
 *        per-assistant-message grouping even when an iteration streams no text. Negative to omit.
 * @return malloc'd JSON, or NULL on OOM. Caller frees.
 */
char *event_payload_tool_call(const char *tool_name,
                              const char *args_json,
                              const char *tool_call_id,
                              int iteration);

/**
 * @brief Build a redacted, capped `tool_result` payload.
 *
 * Results are attacker-influenced (web fetches, repo/tool output), so they are
 * capped and stored as an opaque string — never parsed here, and rendered as
 * text only at every consumer (§8.7).
 *
 * @param tool_call_id Provider correlation id back to the originating tool_call (emitted as
 *        `tool_call_id` when non-empty); may be NULL.
 * @param iteration Tool-loop iteration index (0-based) this step belongs to, emitted as `iter`
 *        (see event_payload_tool_call). Negative to omit.
 * @param is_error true if this tool step was a CONFIRMED failure — emitted as `"error": true` so a
 *        consumer can red the pill; OMITTED when false (a red-only signal: neutral = success or
 *        unknown). Set at execute time from tool_result_t.is_error, never parsed from @p
 * result_text.
 * @return malloc'd JSON, or NULL on OOM. Caller frees.
 */
char *event_payload_tool_result(const char *tool_name,
                                const char *result_text,
                                const char *tool_call_id,
                                int iteration,
                                bool is_error);

/**
 * @brief Build a `status` payload: {"state":"generating"|"idle"}.
 * @return malloc'd JSON, or NULL on OOM. Caller frees.
 */
char *event_payload_status(bool generating);

/**
 * @brief Build a `complete` payload carrying the terminal disposition (§6.2).
 *
 * @param disposition      done|failed|interrupted|cancelled.
 * @param error_or_null    Failure reason; redacted before persisting (§8.6).
 * @param final_message_id `messages.id` of the final answer, or 0 if none.
 * @return malloc'd JSON, or NULL on OOM. Caller frees.
 */
char *event_payload_complete(const char *disposition,
                             const char *error_or_null,
                             int64_t final_message_id);

struct json_object;

/** An agent event's longest kept string, in bytes. */
#define EVENT_AGENT_TEXT_CAP 4096

/** The agent's report at a job's end: the one field a person reads in full in
 *  the job's view, so it is kept up to EVENT_AGENT_REPORT_CAP instead.  No model
 *  reads it from the stored event (the end's report-back and the coding tool's
 *  status read the gateway's copy, under their own bounds). */
#define EVENT_AGENT_REPORT_FIELD "summary"

/** The gateway keeps a report up to a pull request body's 65,536 characters
 *  (less its footer, plus its own cut mark), so a report it kept arrives whole
 *  unless it is that long in mostly non-ASCII text. */
#define EVENT_AGENT_REPORT_CAP (64 * 1024)

/** An agent-gateway event's payload key for its kind, and the kind saying its
 *  task was closed: read back in SQL (conv_db_job_holds_agent_work), so one
 *  definition. */
#define EVENT_PAYLOAD_GW_KEY "gw"
#define EVENT_GW_CLOSED "closed"

/**
 * @brief Build a payload from one agent-gateway event:
 *        {"gw": <its kind>, "gw_seq": <its number>, "gw_ts": <when, epoch s>,
 *         <the named fields>}.
 *
 * Copies only @p fields (NULL-terminated) from @p data: numbers and lists of
 * numbers as they are, strings cut at EVENT_AGENT_TEXT_CAP bytes on a whole
 * character (EVENT_AGENT_REPORT_FIELD at EVENT_AGENT_REPORT_CAP), lists of
 * strings one per line (a {path, why} object as its path, then a tab and its
 * why when it has one).  In @p scrubbed fields (may be NULL), runs that look
 * like credentials become EVENT_REDACTED_MARKER.  The text is the agent's
 * (outside text): consumers render it as text, never markup or instructions.
 * @return malloc'd JSON, or NULL on OOM. Caller frees.
 */
char *event_payload_agent(const char *gw_kind,
                          int64_t gw_seq,
                          int64_t gw_ts,
                          struct json_object *data,
                          const char *const *fields,
                          const char *const *scrubbed);

/**
 * @brief Build a `spawn` payload: {"conv_id":N,"title":"…"}.
 * @return malloc'd JSON, or NULL on OOM. Caller frees.
 */
char *event_payload_spawn(int64_t child_conv_id, const char *title);

/**
 * @brief Build a deep-research `research_round` progress payload:
 *        {"round":N,"questions_closed":C,"questions_total":T,"tool_calls":K,"input_tokens":I}.
 *        All integers, no untrusted content. Caller frees.
 */
char *event_payload_research_round(int round,
                                   int questions_closed,
                                   int questions_total,
                                   int tool_calls,
                                   int64_t input_tokens);

/**
 * @brief Build a deep-research `research_claim` payload:
 *        {"round":N,"question_id":Q,"source_url":"…","source_kind":"…","claim":"…"}.
 *
 * claim/source_url/source_kind are web-derived; the output is UTF-8-sanitized so a
 * non-UTF-8 byte can't wedge the WS event frame (the claim is already injection-
 * command-gated at ingest by research_record). Caller frees.
 */
char *event_payload_research_claim(int round,
                                   int64_t question_id,
                                   const char *source_url,
                                   const char *source_kind,
                                   const char *claim);

/**
 * @brief Build a deep-research `research_stop` terminal payload:
 *        {"stop_reason":"…","rounds":N,"claims_total":C}. Caller frees.
 */
char *event_payload_research_stop(const char *stop_reason, int rounds, int claims_total);

/** @brief Build a `research_conclude` payload: {"round":N}. Caller frees. */
char *event_payload_research_conclude(int round);

/**
 * @brief Build a `research_unanswerable` payload:
 *        {"question_id":Q,"question":"…","reason":"agent|stale"}. Caller frees.
 *
 * @p reason distinguishes an agent-declared dead end ("agent",
 * research_mark_unanswerable) from a controller auto-retirement ("stale", no new
 * source for N rounds — P1 Phase 2); NULL/"" is treated as "agent".  A controlled
 * literal, not model text.
 */
char *event_payload_research_unanswerable(int64_t question_id,
                                          const char *question,
                                          const char *reason);

/**
 * @brief Build a `research_critic` payload:
 *        {"decision":"stop|continue","gaps_added":N,"rearm":R}. Caller frees.
 *        @p decision is a controlled literal; @p gaps_added is how many gap
 *        sub-questions the critic opened; @p rearm is which re-arm this was (1-based).
 */
char *event_payload_research_critic(const char *decision, int gaps_added, int rearm);

/**
 * @brief True if @p key names a field whose value must never be persisted.
 *
 * Exposed for unit tests and for any future consumer that redacts a structure
 * this module doesn't build.
 */
bool event_payload_key_is_sensitive(const char *key);

#ifdef __cplusplus
}
#endif

#endif /* EVENT_PAYLOAD_H */
