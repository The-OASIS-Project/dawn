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
 * Conversation-event payload construction + redaction.  See event_payload.h for
 * the redaction policy and why it is a denylist rather than an allowlist.
 */

#include "core/event_payload.h"

#include <ctype.h>
#include <json-c/json.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "config/dawn_config.h"
#include "logging.h"
#include "utils/string_utils.h" /* sanitize_utf8_for_json */

/* Substrings that mark a key as credential-bearing.  Matched case-insensitively
 * anywhere in the key, so "api_key", "authToken" and "passphrase" all hit. */
static const char *const SENSITIVE_KEY_PATTERNS[] = {
   "pass", "secret", "token", "credential", "auth", "bearer", "key", NULL,
};

/* Floor below which a long unbroken alphanumeric run is treated as an opaque
 * credential rather than prose.  Real API keys/JWT segments are comfortably
 * above this; ordinary words, IDs and hashes-in-prose are below it. */
#define OPAQUE_RUN_MIN 40

static bool ascii_contains_ci(const char *haystack, const char *needle) {
   size_t nlen = strlen(needle);
   for (const char *p = haystack; *p; p++) {
      size_t i = 0;
      while (i < nlen && p[i] &&
             tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
         i++;
      }
      if (i == nlen) {
         return true;
      }
   }
   return false;
}

bool event_payload_key_is_sensitive(const char *key) {
   if (key == NULL) {
      return false;
   }
   for (int i = 0; SENSITIVE_KEY_PATTERNS[i] != NULL; i++) {
      if (ascii_contains_ci(key, SENSITIVE_KEY_PATTERNS[i])) {
         return true;
      }
   }
   return false;
}

/* Value-shape check: catches a secret pasted into an innocuously-named field. */
static bool value_looks_secret(const char *v) {
   if (v == NULL) {
      return false;
   }
   if (strncmp(v, "sk-", 3) == 0 || strncasecmp(v, "bearer ", 7) == 0) {
      return true;
   }
   size_t run = 0;
   for (const char *p = v; *p; p++) {
      if (isalnum((unsigned char)*p) || *p == '-' || *p == '_' || *p == '+' || *p == '/' ||
          *p == '=') {
         if (++run >= OPAQUE_RUN_MIN) {
            return true;
         }
      } else {
         run = 0;
      }
   }
   return false;
}

size_t event_payload_utf8_floor(const char *s, size_t len) {
   if (s == NULL) {
      return 0;
   }
   /* Inspect the first EXCLUDED byte and walk back — see the header comment for
    * why the last-included-byte variant is wrong. */
   while (len > 0 && ((unsigned char)s[len] & 0xC0) == 0x80) {
      len--;
   }
   return len;
}

/* Cap from config, with a sane floor so a misconfigured value can't erase
 * content or underflow the truncator (0 legitimately means "unset" here).
 * config_clamp_jobs() already enforces JOBS_EVENT_CHUNK_CAP_MIN on positives;
 * this re-floors defensively so a non-config caller can't reach truncate_middle
 * with a value small enough to underflow the tail-length subtraction below. */
static size_t payload_cap(void) {
   int cap = g_config.jobs.event_chunk_cap;
   if (cap <= 0) {
      return JOBS_EVENT_CHUNK_CAP_DEFAULT;
   }
   return (cap < JOBS_EVENT_CHUNK_CAP_MIN) ? JOBS_EVENT_CHUNK_CAP_MIN : (size_t)cap;
}

/* Head+tail truncation: the head says what happened, the tail usually carries
 * the conclusion (an error, a total). Dropping only the middle keeps both. */
static char *truncate_middle(const char *s) {
   size_t cap = payload_cap();
   size_t len = strlen(s);
   if (len <= cap) {
      return strdup(s);
   }
   static const char ELIDED[] = "\n…[truncated]…\n";
   size_t head = event_payload_utf8_floor(s, (cap * 2) / 3);
   size_t tail_want = cap - head - (sizeof(ELIDED) - 1);
   size_t tail_start = event_payload_utf8_floor(s, len - tail_want);

   size_t out_len = head + (sizeof(ELIDED) - 1) + (len - tail_start);
   char *out = malloc(out_len + 1);
   if (out == NULL) {
      return NULL;
   }
   memcpy(out, s, head);
   memcpy(out + head, ELIDED, sizeof(ELIDED) - 1);
   memcpy(out + head + sizeof(ELIDED) - 1, s + tail_start, len - tail_start);
   out[out_len] = '\0';
   return out;
}

/* Walk a parsed args object, replacing sensitive values in place.  Redaction is
 * CONTENT-based (a sensitive key name or a secret-shaped value), deliberately
 * NOT keyed on the tool's TOOL_CAP_SECRETS capability: that flag means "this tool
 * uses a secrets.toml credential" (home_assistant's API token, calendar's OAuth),
 * which lives in config and never appears in the tool's args or results.  Whole-
 * redacting such a tool only erased benign device/event state — this is a personal
 * assistant, and "the state of my HA" is not a secret.  A real credential pasted
 * into an arg is still caught by name or by value shape. */
static void redact_args_arr(struct json_object *arr); /* mutually recursive with redact_args_obj */

static void redact_args_obj(struct json_object *args) {
   if (args == NULL || !json_object_is_type(args, json_type_object)) {
      return;
   }
   json_object_object_foreach(args, key, val) {
      bool sensitive = event_payload_key_is_sensitive(key);
      if (!sensitive && json_object_is_type(val, json_type_string)) {
         sensitive = value_looks_secret(json_object_get_string(val));
      }
      if (sensitive) {
         json_object_object_add(args, key, json_object_new_string(EVENT_REDACTED_MARKER));
      } else if (json_object_is_type(val, json_type_object)) {
         redact_args_obj(val); /* nested arg objects */
      } else if (json_object_is_type(val, json_type_array)) {
         redact_args_arr(val); /* a secret can nest in an array under a benign key */
      }
   }
}

/* Walk a parsed args array, redacting secret-shaped string elements and recursing
 * into nested objects/arrays — the array-typed twin of redact_args_obj.  Without
 * this, a credential in e.g. {"headers":[{"name":"Authorization","value":"Bearer …"}]}
 * under a benign key would pass through unredacted. */
static void redact_args_arr(struct json_object *arr) {
   if (arr == NULL || !json_object_is_type(arr, json_type_array)) {
      return;
   }
   size_t n = json_object_array_length(arr);
   for (size_t i = 0; i < n; i++) {
      struct json_object *el = json_object_array_get_idx(arr, i);
      if (json_object_is_type(el, json_type_string) &&
          value_looks_secret(json_object_get_string(el))) {
         json_object_array_put_idx(arr, i, json_object_new_string(EVENT_REDACTED_MARKER));
      } else if (json_object_is_type(el, json_type_object)) {
         redact_args_obj(el);
      } else if (json_object_is_type(el, json_type_array)) {
         redact_args_arr(el);
      }
   }
}

/* Correlation key (living tool-pill UI): lets a consumer pair a tool_result to its tool_call.
 * Provider-generated handle (OpenAI `call_...`, Anthropic `toolu_...`), both well under the cap;
 * clamped before embedding so a malformed/hostile provider id can't inflate the fanned frame
 * (belt-and-suspenders for the untrusted-provider case — reinvoke/research).  Escaped by json-c
 * and the final UTF-8 sanitize.  Omitted when NULL/empty so the frame stays minimal. */
#define EVENT_TOOL_CALL_ID_MAX 128
static void add_tool_call_id(struct json_object *root, const char *tool_call_id) {
   if (tool_call_id == NULL || tool_call_id[0] == '\0') {
      return;
   }
   char id_buf[EVENT_TOOL_CALL_ID_MAX + 1];
   snprintf(id_buf, sizeof(id_buf), "%s", tool_call_id);
   json_object_object_add(root, "tool_call_id", json_object_new_string(id_buf));
}

/* Per-iteration grouping marker (living tool-pill UI): a live consumer seals its pill group
 * when `iter` changes, so a reasoning-only/tool-only iteration (which streams no text and thus
 * no stream_start boundary) still starts a fresh group — keeping live grouping identical to
 * reload's per-assistant-message grouping.  Omitted when negative so an unmarked step stays
 * minimal and older payloads are unaffected. */
static void add_iter(struct json_object *root, int iteration) {
   if (iteration < 0) {
      return;
   }
   json_object_object_add(root, "iter", json_object_new_int(iteration));
}

char *event_payload_tool_call(const char *tool_name,
                              const char *args_json,
                              const char *tool_call_id,
                              int iteration) {
   struct json_object *root = json_object_new_object();
   if (root == NULL) {
      return NULL;
   }
   json_object_object_add(root, "tool", json_object_new_string(tool_name ? tool_name : "?"));
   add_tool_call_id(root, tool_call_id);
   add_iter(root, iteration);

   struct json_object *args = NULL;
   if (args_json && args_json[0]) {
      args = json_tokener_parse(args_json);
   }
   if (args != NULL && json_object_is_type(args, json_type_object)) {
      redact_args_obj(args);
      json_object_object_add(root, "args", args);
   } else {
      /* Unparseable or non-object args: never persist raw — we can't tell what
       * is in there, and this is the one branch an attacker could aim for. */
      json_object_put(args);
      if (args_json && args_json[0]) {
         json_object_object_add(root, "args", json_object_new_string(EVENT_REDACTED_MARKER));
      }
   }

   const char *rendered = json_object_to_json_string_ext(root, JSON_C_TO_STRING_PLAIN);
   char *out = rendered ? truncate_middle(rendered) : NULL;
   /* json-c passes byte-for-byte; a tool arg with non-UTF-8 bytes would make an
    * invalid WS text frame (RFC 6455 §5.6) and — persisted here — re-wedge every
    * replay.  Sanitize before it reaches a text frame (interior bytes, which the
    * UTF-8-floored truncation does not touch). */
   if (out != NULL) {
      sanitize_utf8_for_json(out);
   }
   json_object_put(root);
   return out;
}

char *event_payload_tool_result(const char *tool_name,
                                const char *result_text,
                                const char *tool_call_id,
                                int iteration,
                                bool is_error) {
   struct json_object *root = json_object_new_object();
   if (root == NULL) {
      return NULL;
   }
   json_object_object_add(root, "tool", json_object_new_string(tool_name ? tool_name : "?"));
   add_tool_call_id(root, tool_call_id);
   add_iter(root, iteration);
   /* Red-only signal: emit `error` only when the step CONFIRMED a failure; omit otherwise so
    * neutral = success-or-unknown (a consumer reds solely on the explicit true). */
   if (is_error) {
      json_object_object_add(root, "error", json_object_new_boolean(1));
   }

   /* Cap the result BEFORE embedding it, so the cap governs the payload the way
    * an operator expects rather than being diluted by JSON escaping.  Results are
    * stored readable: a tool's config credential (the reason it carries
    * TOOL_CAP_SECRETS) is not echoed in its output, and blanket-redacting erased
    * benign state (device readings, calendar events) for no security gain.  A
    * secret genuinely embedded in freeform result text is the documented residual
    * (a smarter substring scrubber can close it if a real case appears). */
   char *body = truncate_middle(result_text ? result_text : "");
   if (body == NULL) {
      json_object_put(root);
      return NULL;
   }
   json_object_object_add(root, "result", json_object_new_string(body));
   free(body);

   const char *rendered = json_object_to_json_string_ext(root, JSON_C_TO_STRING_PLAIN);
   char *out = rendered ? strdup(rendered) : NULL;
   /* Tool output is attacker-influenceable (web/url/search/document tools); a
    * non-UTF-8 byte would make an invalid WS text frame that persists and
    * re-wedges every replay.  Sanitize interior bytes the cap can't reach. */
   if (out != NULL) {
      sanitize_utf8_for_json(out);
   }
   json_object_put(root);
   return out;
}

/* Whether a run of @p len bytes at @p p reads as a credential: an "sk-" key, a
 * JWT ("eyJ..."), or an opaque run of OPAQUE_RUN_MIN or more mixing letters and
 * digits. */
static bool run_is_secret(const char *p, size_t len) {
   if ((len > 3 && strncmp(p, "sk-", 3) == 0) || (len >= 16 && strncmp(p, "eyJ", 3) == 0)) {
      return true;
   }
   bool letter = false, digit = false;
   for (size_t k = 0; k < len; k++) {
      letter = letter || isalpha((unsigned char)p[k]);
      digit = digit || isdigit((unsigned char)p[k]);
   }
   return len >= OPAQUE_RUN_MIN && letter && digit;
}

/* A copy of @p in with each run that looks like a credential (run_is_secret, or
 * the token after "Bearer") replaced by EVENT_REDACTED_MARKER.  A run is
 * letters, digits, '-', '_' and '+': '/', '.', '=' and ':' end it, so a path,
 * a URL or KEY=value is judged part by part. */
static char *redact_runs(const char *in) {
   const size_t len = strlen(in);
   char *out = malloc(len * sizeof(EVENT_REDACTED_MARKER) + 1); /* every run a marker */
   if (out == NULL) {
      return NULL;
   }
   size_t o = 0;
   bool after_bearer = false;
   for (size_t i = 0; i < len;) {
      size_t run = 0;
      while (i + run < len &&
             (isalnum((unsigned char)in[i + run]) || strchr("-_+", in[i + run]) != NULL)) {
         run++;
      }
      if (run == 0) {
         out[o++] = in[i++];
         continue;
      }
      const bool secret = after_bearer || run_is_secret(in + i, run);
      after_bearer = run == 6 && strncasecmp(in + i, "bearer", 6) == 0;
      if (secret) {
         memcpy(out + o, EVENT_REDACTED_MARKER, sizeof(EVENT_REDACTED_MARKER) - 1);
         o += sizeof(EVENT_REDACTED_MARKER) - 1;
      } else {
         memcpy(out + o, in + i, run);
         o += run;
      }
      i += run;
   }
   out[o] = '\0';
   return out;
}

/* @p sep (unless '\0') then @p str onto @p text, cut at @p cap on a whole
 * character; false once the text is full. */
static bool append_cut(char *text, size_t cap, size_t *used, char sep, const char *str) {
   const size_t s = sep != '\0' ? 1 : 0;
   size_t take = strlen(str);
   if (*used + s + take > cap) {
      take = *used + s < cap ? event_payload_utf8_floor(str, cap - *used - s) : 0;
      if (take == 0) {
         return false;
      }
   }
   if (s) {
      text[(*used)++] = sep;
   }
   memcpy(text + *used, str, take);
   *used += take;
   text[*used] = '\0';
   return *used < cap;
}

/* One field's text: a string, or a list one per line of strings or of
 * {path, why} objects (the path, then a tab and the why when there is one);
 * cut at @p cap on a whole character. */
static char *agent_field_text(struct json_object *v, size_t cap) {
   char *text = NULL;
   if (json_object_is_type(v, json_type_array)) {
      text = calloc(1, cap + 1);
      size_t used = 0;
      for (size_t j = 0; text != NULL && j < json_object_array_length(v); j++) {
         struct json_object *el = json_object_array_get_idx(v, j);
         struct json_object *path = NULL, *why = NULL;
         if (json_object_is_type(el, json_type_object)) {
            path = json_object_object_get(el, "path");
            why = json_object_object_get(el, "why");
         } else {
            path = el;
         }
         if (!json_object_is_type(path, json_type_string)) {
            continue;
         }
         if (!append_cut(text, cap, &used, used ? '\n' : '\0', json_object_get_string(path))) {
            break;
         }
         if (json_object_is_type(why, json_type_string) && json_object_get_string_len(why) > 0 &&
             !append_cut(text, cap, &used, '\t', json_object_get_string(why))) {
            break;
         }
      }
   } else if (json_object_is_type(v, json_type_string)) {
      text = strdup(json_object_get_string(v));
      if (text != NULL && strlen(text) > cap) {
         text[event_payload_utf8_floor(text, cap)] = '\0';
      }
   }
   return text;
}

static bool all_ints(struct json_object *arr) {
   for (size_t j = 0; j < json_object_array_length(arr); j++) {
      if (!json_object_is_type(json_object_array_get_idx(arr, j), json_type_int)) {
         return false;
      }
   }
   return true;
}

char *event_payload_agent(const char *gw_kind,
                          int64_t gw_seq,
                          int64_t gw_ts,
                          struct json_object *data,
                          const char *const *fields,
                          const char *const *scrubbed) {
   struct json_object *root = json_object_new_object();
   if (root == NULL) {
      return NULL;
   }
   json_object_object_add(root, EVENT_PAYLOAD_GW_KEY,
                          json_object_new_string(gw_kind ? gw_kind : ""));
   json_object_object_add(root, "gw_seq", json_object_new_int64(gw_seq));
   json_object_object_add(root, "gw_ts", json_object_new_int64(gw_ts));
   for (size_t i = 0; data != NULL && fields != NULL && fields[i] != NULL; i++) {
      struct json_object *v = NULL;
      if (!json_object_object_get_ex(data, fields[i], &v) || v == NULL) {
         continue;
      }
      if (json_object_is_type(v, json_type_int) || json_object_is_type(v, json_type_double) ||
          json_object_is_type(v, json_type_boolean) ||
          (json_object_is_type(v, json_type_array) && all_ints(v))) {
         json_object_object_add(root, fields[i], json_object_get(v));
         continue;
      }
      char *text = agent_field_text(v, strcmp(fields[i], EVENT_AGENT_REPORT_FIELD) == 0
                                           ? EVENT_AGENT_REPORT_CAP
                                           : EVENT_AGENT_TEXT_CAP);
      if (text == NULL) {
         continue;
      }
      for (size_t k = 0; scrubbed != NULL && scrubbed[k] != NULL; k++) {
         if (strcmp(fields[i], scrubbed[k]) == 0) {
            char *clean = redact_runs(text);
            free(text);
            text = clean;
            break;
         }
      }
      if (text != NULL) {
         json_object_object_add(root, fields[i], json_object_new_string(text));
         free(text);
      }
   }
   const char *rendered = json_object_to_json_string_ext(root, JSON_C_TO_STRING_PLAIN);
   char *out = rendered ? strdup(rendered) : NULL;
   json_object_put(root);
   return out;
}

char *event_payload_status(bool generating) {
   struct json_object *root = json_object_new_object();
   if (root == NULL) {
      return NULL;
   }
   json_object_object_add(root, "state",
                          json_object_new_string(generating ? "generating" : "idle"));
   const char *rendered = json_object_to_json_string_ext(root, JSON_C_TO_STRING_PLAIN);
   char *out = rendered ? strdup(rendered) : NULL;
   json_object_put(root);
   return out;
}

char *event_payload_complete(const char *disposition,
                             const char *error_or_null,
                             int64_t final_message_id) {
   struct json_object *root = json_object_new_object();
   if (root == NULL) {
      return NULL;
   }
   json_object_object_add(root, "disposition",
                          json_object_new_string(disposition ? disposition : "failed"));
   if (error_or_null && error_or_null[0]) {
      /* §8.6: job_error is operator-facing text that can quote a failing
       * request — redact by the same value-shape rule as any other value. */
      const char *safe = value_looks_secret(error_or_null) ? EVENT_REDACTED_MARKER : error_or_null;
      char *capped = truncate_middle(safe);
      json_object_object_add(root, "error", json_object_new_string(capped ? capped : safe));
      free(capped);
   }
   if (final_message_id > 0) {
      json_object_object_add(root, "final_message_id", json_object_new_int64(final_message_id));
   }
   const char *rendered = json_object_to_json_string_ext(root, JSON_C_TO_STRING_PLAIN);
   char *out = rendered ? strdup(rendered) : NULL;
   if (out != NULL) {
      sanitize_utf8_for_json(out); /* job_error can quote a failing request's bytes */
   }
   json_object_put(root);
   return out;
}

char *event_payload_spawn(int64_t child_conv_id, const char *title) {
   struct json_object *root = json_object_new_object();
   if (root == NULL) {
      return NULL;
   }
   json_object_object_add(root, "conv_id", json_object_new_int64(child_conv_id));
   json_object_object_add(root, "title", json_object_new_string(title ? title : ""));
   const char *rendered = json_object_to_json_string_ext(root, JSON_C_TO_STRING_PLAIN);
   char *out = rendered ? strdup(rendered) : NULL;
   if (out != NULL) {
      sanitize_utf8_for_json(out); /* title is derived from the (untrusted) job goal */
   }
   json_object_put(root);
   return out;
}

char *event_payload_research_round(int round,
                                   int questions_closed,
                                   int questions_total,
                                   int tool_calls,
                                   int64_t input_tokens) {
   struct json_object *root = json_object_new_object();
   if (root == NULL) {
      return NULL;
   }
   json_object_object_add(root, "round", json_object_new_int(round));
   json_object_object_add(root, "questions_closed", json_object_new_int(questions_closed));
   json_object_object_add(root, "questions_total", json_object_new_int(questions_total));
   json_object_object_add(root, "tool_calls", json_object_new_int(tool_calls));
   json_object_object_add(root, "input_tokens", json_object_new_int64(input_tokens));
   const char *rendered = json_object_to_json_string_ext(root, JSON_C_TO_STRING_PLAIN);
   char *out = rendered ? strdup(rendered) : NULL; /* all-integer: no sanitize needed */
   json_object_put(root);
   return out;
}

char *event_payload_research_claim(int round,
                                   int64_t question_id,
                                   const char *source_url,
                                   const char *source_kind,
                                   const char *claim) {
   struct json_object *root = json_object_new_object();
   if (root == NULL) {
      return NULL;
   }
   json_object_object_add(root, "round", json_object_new_int(round));
   json_object_object_add(root, "question_id", json_object_new_int64(question_id));
   /* Cap source_url/source_kind before embedding (the claim is truncate_middle'd
    * below; these two were previously embedded whole).  A URL over ~1 KB or a
    * multi-KB "kind" is model-output-bounded but has no legitimate size — a mid-
    * codepoint cut is cleaned by the sanitize pass over the rendered output. */
#define EVENT_RESEARCH_URL_CAP 1024
#define EVENT_RESEARCH_KIND_CAP 32
   const char *u = source_url ? source_url : "";
   const char *k = source_kind ? source_kind : "";
   size_t ulen = strlen(u), klen = strlen(k);
   json_object_object_add(root, "source_url",
                          json_object_new_string_len(u, (int)(ulen < EVENT_RESEARCH_URL_CAP
                                                                  ? ulen
                                                                  : EVENT_RESEARCH_URL_CAP)));
   json_object_object_add(root, "source_kind",
                          json_object_new_string_len(k, (int)(klen < EVENT_RESEARCH_KIND_CAP
                                                                  ? klen
                                                                  : EVENT_RESEARCH_KIND_CAP)));
#undef EVENT_RESEARCH_URL_CAP
#undef EVENT_RESEARCH_KIND_CAP
   /* Cap the claim to the payload budget before embedding, like tool_result. */
   char *body = truncate_middle(claim ? claim : "");
   if (body == NULL) {
      json_object_put(root);
      return NULL;
   }
   json_object_object_add(root, "claim", json_object_new_string(body));
   free(body);
   const char *rendered = json_object_to_json_string_ext(root, JSON_C_TO_STRING_PLAIN);
   char *out = rendered ? strdup(rendered) : NULL;
   /* claim/source_url/source_kind are web-derived — a non-UTF-8 byte would wedge
    * the WS event frame on every replay. */
   if (out != NULL) {
      sanitize_utf8_for_json(out);
   }
   json_object_put(root);
   return out;
}

char *event_payload_research_stop(const char *stop_reason, int rounds, int claims_total) {
   struct json_object *root = json_object_new_object();
   if (root == NULL) {
      return NULL;
   }
   json_object_object_add(root, "stop_reason",
                          json_object_new_string(stop_reason ? stop_reason : "?"));
   json_object_object_add(root, "rounds", json_object_new_int(rounds));
   json_object_object_add(root, "claims_total", json_object_new_int(claims_total));
   const char *rendered = json_object_to_json_string_ext(root, JSON_C_TO_STRING_PLAIN);
   /* stop_reason is a controlled literal, but sanitize defensively (cheap). */
   char *out = rendered ? strdup(rendered) : NULL;
   if (out != NULL) {
      sanitize_utf8_for_json(out);
   }
   json_object_put(root);
   return out;
}

char *event_payload_research_conclude(int round) {
   struct json_object *root = json_object_new_object();
   if (root == NULL) {
      return NULL;
   }
   json_object_object_add(root, "round", json_object_new_int(round));
   const char *rendered = json_object_to_json_string_ext(root, JSON_C_TO_STRING_PLAIN);
   char *out = rendered ? strdup(rendered) : NULL;
   json_object_put(root);
   return out;
}

char *event_payload_research_unanswerable(int64_t question_id,
                                          const char *question,
                                          const char *reason) {
   struct json_object *root = json_object_new_object();
   if (root == NULL) {
      return NULL;
   }
   json_object_object_add(root, "question_id", json_object_new_int64(question_id));
   /* question text is model-authored — cap + sanitize before it reaches the WS frame. */
   char *q = truncate_middle(question ? question : "");
   if (q == NULL) {
      json_object_put(root);
      return NULL;
   }
   json_object_object_add(root, "question", json_object_new_string(q));
   free(q);
   /* reason is a controlled literal ("agent" | "stale"); default to "agent". */
   json_object_object_add(root, "reason",
                          json_object_new_string((reason && reason[0]) ? reason : "agent"));
   const char *rendered = json_object_to_json_string_ext(root, JSON_C_TO_STRING_PLAIN);
   char *out = rendered ? strdup(rendered) : NULL;
   if (out != NULL) {
      sanitize_utf8_for_json(out);
   }
   json_object_put(root);
   return out;
}

char *event_payload_research_critic(const char *decision, int gaps_added, int rearm) {
   struct json_object *root = json_object_new_object();
   if (root == NULL) {
      return NULL;
   }
   /* decision is a controlled literal ("stop" | "continue"). */
   json_object_object_add(root, "decision",
                          json_object_new_string((decision && decision[0]) ? decision : "stop"));
   json_object_object_add(root, "gaps_added", json_object_new_int(gaps_added));
   json_object_object_add(root, "rearm", json_object_new_int(rearm));
   const char *rendered = json_object_to_json_string_ext(root, JSON_C_TO_STRING_PLAIN);
   char *out = rendered ? strdup(rendered) : NULL;
   json_object_put(root);
   return out;
}
