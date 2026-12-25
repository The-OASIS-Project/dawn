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
 * config_write_toml() <-> config_parse_file() round-trip guard.
 *
 * WHY THIS EXISTS: the WebUI settings save rewrites the WHOLE dawn.toml from
 * the in-memory config (webui_config.c -> config_write_toml).  Any section the
 * parser reads but the writer does not emit is therefore SILENTLY DELETED from
 * the user's dawn.toml on the next settings save, reverting those settings to
 * defaults.  Adding a config section touches several files, and the writer is
 * the easy one to forget precisely because nothing fails loudly when you do.
 *
 * That bug has now shipped three times: the messaging bot tokens (secrets
 * writer, fixed in messaging Phase 6.5), then [jobs] and [scheduler] (both
 * found by the audit that added this test).  These cases pin the round-trip so
 * a fourth is caught in CI instead of by a user losing their settings.
 */

#include <locale.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include "config/config_env.h"
#include "config/config_parser.h"
#include "config/dawn_config.h"
#include "test_config_roundtrip_stub.h"
#include "test_tmp.h"
#include "ui/tui.h"
#include "unity.h"
#include "utils/string_utils.h"

static char RT_PATH[TEST_TMP_PATH_MAX];

/* sizeof(dawn_config_t) is ~47 KB, so two is ~92 KB — survivable on the
 * main stack, but static keeps this independent of the test runner's limits. */
static dawn_config_t g_written;
static dawn_config_t g_read;

void setUp(void) {
   config_set_defaults(&g_written);
   config_set_defaults(&g_read);
}

void tearDown(void) {
   remove(RT_PATH);
   unsetenv("LC_ALL");
   setlocale(LC_ALL, "C");
}

/* Write g_written, parse it back into g_read.
 *
 * Also asserts the re-parse logged nothing at WARNING+. That is a free
 * FIELD-level guard the section-header check can't provide: config_parse_file()
 * warns on any key in the file that the section's known_keys[] doesn't list, so
 * a writer emitting a key the parser never reads fails here — for every section,
 * present and future, with no list to maintain. */
static void round_trip(void) {
   TEST_ASSERT_EQUAL_INT_MESSAGE(0, config_write_toml(&g_written, RT_PATH),
                                 "config_write_toml failed");
   test_stub_reset_warnings();
   TEST_ASSERT_EQUAL_INT_MESSAGE(0, config_parse_file(RT_PATH, &g_read),
                                 "config_parse_file failed");
   TEST_ASSERT_EQUAL_INT_MESSAGE(0, test_stub_warning_count(),
                                 "re-parsing the written config logged a warning — the writer "
                                 "emitted a key or section the parser does not accept");
}

/* --- the terminal UI's locale ------------------------------------------------ */

/* The terminal UI takes the user's locale for its characters only.  Under one
 * with a decimal comma, a settings save wrote "speech_threshold = 0,42", which
 * the next start can't parse, and dates (a mail's Date header) took the local
 * month names and order: numbers and dates stay "C".  Skipped where no such
 * locale is installed. */
static void test_numbers_survive_the_terminal_locale(void) {
   static const char *const locales[] = { "de_DE.utf8", "fr_FR.utf8", "en_DK.utf8" };
   const char *found = NULL;
   for (size_t i = 0; i < sizeof(locales) / sizeof(locales[0]) && !found; i++) {
      setenv("LC_ALL", locales[i], 1);
      if (setlocale(LC_ALL, ""))
         found = locales[i];
   }
   if (!found)
      TEST_IGNORE_MESSAGE("no locale with a decimal comma installed");
   setlocale(LC_ALL, "C");
   tui_set_locale();
   TEST_ASSERT_EQUAL_STRING(found, setlocale(LC_CTYPE, NULL));
   const struct tm oct_1 = { .tm_year = 126, .tm_mon = 9, .tm_mday = 1 };
   char date[32];
   TEST_ASSERT_TRUE(strftime(date, sizeof(date), "%b %x", &oct_1) > 0);
   TEST_ASSERT_EQUAL_STRING("Oct 10/01/26", date);
   g_written.vad.speech_threshold = 0.42f;
   round_trip();
   TEST_ASSERT_EQUAL_FLOAT(0.42f, g_read.vad.speech_threshold);
}

/* --- [persona] ------------------------------------------------------------- */

/* Both halves round-trip byte for byte (a blank line, apostrophes); an empty
 * half is never written; description with either half set warns once that it
 * replaces them.  Multi-line text without a final newline gains one (the
 * WebUI trims it off again on save); with one it stays as it is. */
static void test_persona_halves_round_trip(void) {
   static const char values[] = "You're Friday.\n\nYou say what you think, '' and why.\n";
   static const char voice[] = "Dry.\nBrief.\n";
   snprintf(g_written.persona.values, sizeof(g_written.persona.values), "%s", values);
   snprintf(g_written.persona.voice, sizeof(g_written.persona.voice), "%s", voice);
   round_trip();
   TEST_ASSERT_EQUAL_STRING(values, g_read.persona.values);
   TEST_ASSERT_EQUAL_STRING(voice, g_read.persona.voice);
   TEST_ASSERT_EQUAL_STRING("", g_read.persona.description);

   g_written.persona.voice[0] = '\0';
   TEST_ASSERT_EQUAL_INT(0, config_write_toml(&g_written, RT_PATH));
   FILE *fp = fopen(RT_PATH, "rb");
   TEST_ASSERT_NOT_NULL(fp);
   static char buf[512 * 1024];
   size_t n = fread(buf, 1, sizeof(buf) - 1, fp);
   fclose(fp);
   buf[n] = '\0';
   TEST_ASSERT_NOT_NULL(strstr(buf, "\nvalues = "));
   TEST_ASSERT_NULL(strstr(buf, "\nvoice = "));
   TEST_ASSERT_NULL(strstr(buf, "\ndescription = "));

   /* A control character a ''' literal can't hold goes as an escaped string. */
   static const char controlled[] = "Line one.\x01\nLine two.\x7f";
   snprintf(g_written.persona.voice, sizeof(g_written.persona.voice), "%s", controlled);
   round_trip();
   TEST_ASSERT_EQUAL_STRING(controlled, g_read.persona.voice);
   g_written.persona.voice[0] = '\0';

   snprintf(g_written.persona.description, sizeof(g_written.persona.description), "%s", "Old.");
   TEST_ASSERT_EQUAL_INT(0, config_write_toml(&g_written, RT_PATH));
   test_stub_reset_warnings();
   TEST_ASSERT_EQUAL_INT(0, config_parse_file(RT_PATH, &g_read));
   TEST_ASSERT_EQUAL_INT(1, test_stub_warning_count());
}

/* Three or more apostrophes in a row survive, on one line and across lines
 * (neither a ''' literal nor a raw basic string can hold them). */
static void test_persona_apostrophe_runs_round_trip(void) {
   static const char values[] = "Use ''' for Python docstrings.";
   static const char voice[] = "'''Quoted''' and '''' four.\nJon's second line.";
   snprintf(g_written.persona.values, sizeof(g_written.persona.values), "%s", values);
   snprintf(g_written.persona.voice, sizeof(g_written.persona.voice), "%s", voice);
   round_trip();
   TEST_ASSERT_EQUAL_STRING(values, g_read.persona.values);
   TEST_ASSERT_EQUAL_STRING(voice, g_read.persona.voice);
}

/* Text longer than the field is cut at a whole character: 683 three-byte
 * characters (2049 bytes) keep 682 of them, not 682 and a third. */
static void test_persona_cut_keeps_whole_characters(void) {
   FILE *fp = fopen(RT_PATH, "w");
   TEST_ASSERT_NOT_NULL(fp);
   fputs("[persona]\nvalues = \"", fp);
   for (int i = 0; i < 683; i++) {
      fputs("\xe8\xaa\x9e", fp); /* U+8A9E */
   }
   fputs("\"\n", fp);
   fclose(fp);
   TEST_ASSERT_EQUAL_INT(0, config_parse_file(RT_PATH, &g_read));
   TEST_ASSERT_EQUAL_size_t(682 * 3, strlen(g_read.persona.values));
}

/* --- [jobs] ---------------------------------------------------------------- */

static void test_jobs_roundtrip(void) {
   /* Every value stays inside config_clamp_jobs()'s bounds so a mismatch means
    * "the writer dropped it", never "the clamp rewrote it". */
   g_written.jobs.enabled = false;
   g_written.jobs.max_concurrent_local = 3;
   g_written.jobs.max_concurrent_cloud = 9;
   g_written.jobs.max_active_jobs = 7;
   g_written.jobs.max_jobs_per_user = 5;
   g_written.jobs.max_queued_per_user = 11;
   g_written.jobs.monitor_followups_per_tick = 6;
   g_written.jobs.max_spawn_depth = 2;
   g_written.jobs.max_children_per_tree = 6;
   g_written.jobs.max_reinvokes_per_tree = 12;
   g_written.jobs.max_concurrent_reinvokes = 5;
   g_written.jobs.max_runtime_sec = 999;
   g_written.jobs.event_chunk_cap = 4242;
   g_written.jobs.event_retention_days = 17;

   round_trip();

   TEST_ASSERT_FALSE(g_read.jobs.enabled);
   TEST_ASSERT_EQUAL_INT(3, g_read.jobs.max_concurrent_local);
   TEST_ASSERT_EQUAL_INT(9, g_read.jobs.max_concurrent_cloud);
   TEST_ASSERT_EQUAL_INT(7, g_read.jobs.max_active_jobs);
   TEST_ASSERT_EQUAL_INT(5, g_read.jobs.max_jobs_per_user);
   TEST_ASSERT_EQUAL_INT(11, g_read.jobs.max_queued_per_user);
   TEST_ASSERT_EQUAL_INT(6, g_read.jobs.monitor_followups_per_tick);
   TEST_ASSERT_EQUAL_INT(2, g_read.jobs.max_spawn_depth);
   TEST_ASSERT_EQUAL_INT(6, g_read.jobs.max_children_per_tree);
   TEST_ASSERT_EQUAL_INT(12, g_read.jobs.max_reinvokes_per_tree);
   TEST_ASSERT_EQUAL_INT(5, g_read.jobs.max_concurrent_reinvokes);
   TEST_ASSERT_EQUAL_INT(999, g_read.jobs.max_runtime_sec);
   TEST_ASSERT_EQUAL_INT(4242, g_read.jobs.event_chunk_cap);
   TEST_ASSERT_EQUAL_INT(17, g_read.jobs.event_retention_days);
}

/* --- [[mcp.server]] -------------------------------------------------------- */

static void test_mcp_server_roundtrip(void) {
   g_written.mcp.server_count = 2;
   mcp_server_config_t *gw = &g_written.mcp.servers[0];
   memset(gw, 0, sizeof(*gw));
   safe_strscpy(gw->alias, "agents");
   safe_strscpy(gw->url, "http://127.0.0.1:9760/mcp");
   safe_strscpy(gw->transport, "http");
   safe_strscpy(gw->capabilities, "read_only");
   safe_strscpy(gw->auth_bearer_token_secret, "agents");
   safe_strscpy(gw->role, "agent_gateway");
   gw->enabled = true;
   gw->tls_verify = true;
   gw->request_timeout_seconds = 60;
   mcp_server_config_t *cbm = &g_written.mcp.servers[1];
   memset(cbm, 0, sizeof(*cbm));
   safe_strscpy(cbm->alias, "cbm");
   safe_strscpy(cbm->url, "http://127.0.0.1:9750/sse");
   safe_strscpy(cbm->transport, "http+sse");
   safe_strscpy(cbm->capabilities, "read_only");
   cbm->enabled = true;
   cbm->tls_verify = true;

   round_trip();

   TEST_ASSERT_EQUAL_INT(2, g_read.mcp.server_count);
   TEST_ASSERT_EQUAL_STRING("agents", g_read.mcp.servers[0].alias);
   TEST_ASSERT_EQUAL_STRING("http", g_read.mcp.servers[0].transport);
   TEST_ASSERT_EQUAL_STRING("agents", g_read.mcp.servers[0].auth_bearer_token_secret);
   TEST_ASSERT_EQUAL_STRING("agent_gateway", g_read.mcp.servers[0].role);
   TEST_ASSERT_EQUAL_INT(60, g_read.mcp.servers[0].request_timeout_seconds);
   TEST_ASSERT_EQUAL_STRING("cbm", g_read.mcp.servers[1].alias);
   TEST_ASSERT_EQUAL_STRING("", g_read.mcp.servers[1].role);
   g_written.mcp.server_count = 0;
}

/* --- [asr] ----------------------------------------------------------------- */

static void test_asr_roundtrip(void) {
   /* audio_ctx_floor is the E1 knob; a non-default in-range value must survive
    * the write/re-parse (the silent-deletion guard for this field). */
   g_written.asr.audio_ctx_floor = 512;
   g_written.asr.dedup_window_sec = 7;

   round_trip();

   TEST_ASSERT_EQUAL_INT(512, g_read.asr.audio_ctx_floor);
   TEST_ASSERT_EQUAL_INT(7, g_read.asr.dedup_window_sec);
}

/* --- [vad] ----------------------------------------------------------------- */

static void test_vad_roundtrip(void) {
   /* adaptive_endpoint is a string enum; a non-default valid value must survive
    * the write/re-parse (the silent-deletion guard for this field). */
   strncpy(g_written.vad.adaptive_endpoint, "shadow", sizeof(g_written.vad.adaptive_endpoint) - 1);

   round_trip();

   TEST_ASSERT_EQUAL_STRING("shadow", g_read.vad.adaptive_endpoint);
}

/* --- [research] ------------------------------------------------------------ */

static void test_research_roundtrip(void) {
   /* Values inside config_clamp_research()'s bounds so a mismatch means "the
    * writer dropped it", not "the clamp rewrote it".  Includes the parsed-but-
    * not-yet-enforced fields, which must still round-trip. */
   g_written.research.enabled = true;
   g_written.research.max_rounds = 9;
   g_written.research.max_tool_calls = 55;
   g_written.research.max_input_tokens = 333000;
   g_written.research.round_digest_max_chars = 4096;
   g_written.research.min_sources = 3;
   g_written.research.saturation_rounds = 4;
   g_written.research.plan_freeze_round = 3;
   g_written.research.stale_rounds = 3;
   g_written.research.critic_max_rearm = 5;
   g_written.research.completion_commentary = false; /* non-default (default true) */
   g_written.research.capture_revisions = true;

   round_trip();

   TEST_ASSERT_TRUE(g_read.research.enabled);
   TEST_ASSERT_EQUAL_INT(9, g_read.research.max_rounds);
   TEST_ASSERT_EQUAL_INT(55, g_read.research.max_tool_calls);
   TEST_ASSERT_EQUAL_INT(333000, g_read.research.max_input_tokens);
   TEST_ASSERT_EQUAL_INT(4096, g_read.research.round_digest_max_chars);
   TEST_ASSERT_EQUAL_INT(3, g_read.research.min_sources);
   TEST_ASSERT_EQUAL_INT(4, g_read.research.saturation_rounds);
   TEST_ASSERT_EQUAL_INT(3, g_read.research.plan_freeze_round);
   TEST_ASSERT_EQUAL_INT(3, g_read.research.stale_rounds);
   TEST_ASSERT_EQUAL_INT(5, g_read.research.critic_max_rearm);
   TEST_ASSERT_FALSE(g_read.research.completion_commentary);
   TEST_ASSERT_TRUE(g_read.research.capture_revisions);
}

/* A small positive event_chunk_cap must be floored, or the head+tail truncator
 * underflows its tail-length subtraction (size_t) into an out-of-bounds read.
 * 0 ("unset" -> runtime default) and large values pass through unchanged. */
static void test_event_chunk_cap_has_a_floor(void) {
   jobs_config_t j = { 0 };
   j.max_active_jobs = 8;
   j.max_jobs_per_user = 2;
   j.monitor_followups_per_tick = 2;
   j.max_reinvokes_per_tree = 4;
   j.max_concurrent_reinvokes = 2;

   j.event_chunk_cap = 20; /* below the floor */
   config_clamp_jobs(&j);
   TEST_ASSERT_EQUAL_INT(JOBS_EVENT_CHUNK_CAP_MIN, j.event_chunk_cap);

   j.event_chunk_cap = 0; /* unset — must stay 0 */
   config_clamp_jobs(&j);
   TEST_ASSERT_EQUAL_INT(0, j.event_chunk_cap);

   j.event_chunk_cap = 65536; /* comfortably above the floor — unchanged */
   config_clamp_jobs(&j);
   TEST_ASSERT_EQUAL_INT(65536, j.event_chunk_cap);
}

/* --- [scheduler] ----------------------------------------------------------- */

static void test_scheduler_roundtrip(void) {
   g_written.scheduler.enabled = false;
   g_written.scheduler.default_snooze_minutes = 17;
   g_written.scheduler.max_snooze_count = 9;
   g_written.scheduler.max_events_per_user = 123;
   g_written.scheduler.max_events_total = 456;
   g_written.scheduler.missed_event_recovery = false;
   snprintf(g_written.scheduler.missed_task_policy, sizeof(g_written.scheduler.missed_task_policy),
            "%s", "skip");
   g_written.scheduler.missed_task_max_age_sec = 4321;
   g_written.scheduler.alarm_timeout_sec = 77;
   g_written.scheduler.alarm_volume = 33;
   g_written.scheduler.event_retention_days = 21;
   g_written.scheduler.briefing_speak_aloud_on_webui_source = true;

   round_trip();

   TEST_ASSERT_FALSE(g_read.scheduler.enabled);
   TEST_ASSERT_EQUAL_INT(17, g_read.scheduler.default_snooze_minutes);
   TEST_ASSERT_EQUAL_INT(9, g_read.scheduler.max_snooze_count);
   TEST_ASSERT_EQUAL_INT(123, g_read.scheduler.max_events_per_user);
   TEST_ASSERT_EQUAL_INT(456, g_read.scheduler.max_events_total);
   TEST_ASSERT_FALSE(g_read.scheduler.missed_event_recovery);
   TEST_ASSERT_EQUAL_STRING("skip", g_read.scheduler.missed_task_policy);
   TEST_ASSERT_EQUAL_INT(4321, g_read.scheduler.missed_task_max_age_sec);
   TEST_ASSERT_EQUAL_INT(77, g_read.scheduler.alarm_timeout_sec);
   TEST_ASSERT_EQUAL_INT(33, g_read.scheduler.alarm_volume);
   TEST_ASSERT_EQUAL_INT(21, g_read.scheduler.event_retention_days);
   TEST_ASSERT_TRUE(g_read.scheduler.briefing_speak_aloud_on_webui_source);
}

/* --- [llm.tools] ----------------------------------------------------------- */

static void test_llm_tools_roundtrip(void) {
   /* Default is enabled=true, so writing false and reading it back proves the
    * writer emits the key (a dropped key would revert to the true default). */
   g_written.llm.tools.enabled = false;

   round_trip();

   TEST_ASSERT_FALSE(g_read.llm.tools.enabled);
}

/* --- [llm] local_fallback -------------------------------------------------- */

static void test_llm_local_fallback_roundtrip(void) {
   /* Default is false: writing true and reading it back proves the writer emits it. */
   g_written.llm.local_fallback = true;

   round_trip();

   TEST_ASSERT_TRUE(g_read.llm.local_fallback);
}

/* --- [memory.decay] citation_enabled --------------------------------------- */

static void test_memory_citation_roundtrip(void) {
   /* Default is false; writing true and reading it back proves the writer emits
    * the key (a dropped key would revert to the false default and be lost on the
    * next WebUI settings save). */
   g_written.memory.citation_enabled = true;
   /* Phase 2: a non-default boost must survive the round-trip.  Default is 0.0
    * (inert); a dropped key would silently revert to 0.0 and disable reinforcement
    * on the next WebUI settings save.  0.05 survives the writer's %.2f precision. */
   g_written.memory.citation_reinforcement_boost = 0.05f;

   round_trip();

   TEST_ASSERT_TRUE(g_read.memory.citation_enabled);
   TEST_ASSERT_FLOAT_WITHIN(0.001f, 0.05f, g_read.memory.citation_reinforcement_boost);
}

/* --- [memory] extraction_effort ------------------------------------------- */

static void test_memory_extraction_effort_roundtrip(void) {
   /* Default is "off"; a dropped key would silently turn extraction reasoning
    * back off on the next WebUI settings save. */
   snprintf(g_written.memory.extraction_effort, sizeof(g_written.memory.extraction_effort),
            "medium");

   round_trip();

   TEST_ASSERT_EQUAL_STRING("medium", g_read.memory.extraction_effort);
}

/* An unknown value falls back to "off" (the file and the WebUI share the clamp). */
static void test_memory_extraction_effort_clamps(void) {
   snprintf(g_written.memory.extraction_effort, sizeof(g_written.memory.extraction_effort), "max");
   config_clamp_memory(&g_written.memory);
   TEST_ASSERT_EQUAL_STRING("off", g_written.memory.extraction_effort);
}

/* --- [memory] consolidator, paraphrase_dedup_enabled (retired) ------------ */

/* Never written, and a file that still sets them parses with one note per
 * key, not a typo warning. */
static void test_memory_consolidator_keys_retired(void) {
   static const char *const retired[] = { "consolidator", "paraphrase_dedup_enabled" };
   const int n_retired = (int)(sizeof(retired) / sizeof(retired[0]));
   TEST_ASSERT_EQUAL_INT(0, config_write_toml(&g_written, RT_PATH));
   FILE *fp = fopen(RT_PATH, "r");
   TEST_ASSERT_NOT_NULL(fp);
   char line[512];
   while (fgets(line, sizeof(line), fp)) {
      for (int i = 0; i < n_retired; i++)
         TEST_ASSERT_NULL_MESSAGE(strstr(line, retired[i]), "a retired key was written");
   }
   fclose(fp);

   fp = fopen(RT_PATH, "w");
   TEST_ASSERT_NOT_NULL(fp);
   fputs("[memory]\nconsolidator = \"prompt\"\nparaphrase_dedup_enabled = false\n"
         "paraphrase_dedup_threshold = 0.95\n",
         fp);
   fclose(fp);
   test_stub_reset_warnings();
   TEST_ASSERT_EQUAL_INT(0, config_parse_file(RT_PATH, &g_read));
   TEST_ASSERT_FLOAT_WITHIN(0.001f, 0.95f, g_read.memory.paraphrase_dedup_threshold);
   TEST_ASSERT_EQUAL_INT(n_retired, test_stub_warning_count());
}

static void test_focus_document_min_relevance_roundtrip(void) {
   /* A non-default value must survive: a dropped key would silently revert to the
    * default on the next WebUI settings save. */
   g_written.memory.focus_injection.document_min_relevance = 0.62f;
   g_written.memory.focus_injection.fact_min_relevance = 0.26f;
   g_written.memory.focus_injection.named_fact_min_relevance = 0.14f;
   g_written.memory.focus_injection.entity_min_relevance = 0.52f;
   g_written.memory.focus_injection.summary_min_relevance = 0.18f;

   round_trip();

   TEST_ASSERT_FLOAT_WITHIN(0.001f, 0.62f, g_read.memory.focus_injection.document_min_relevance);
   TEST_ASSERT_FLOAT_WITHIN(0.001f, 0.26f, g_read.memory.focus_injection.fact_min_relevance);
   TEST_ASSERT_FLOAT_WITHIN(0.001f, 0.14f, g_read.memory.focus_injection.named_fact_min_relevance);
   TEST_ASSERT_FLOAT_WITHIN(0.001f, 0.52f, g_read.memory.focus_injection.entity_min_relevance);
   TEST_ASSERT_FLOAT_WITHIN(0.001f, 0.18f, g_read.memory.focus_injection.summary_min_relevance);
}

static void test_memory_fact_cache_mb_roundtrip(void) {
   g_written.memory.fact_cache_mb = 123;
   round_trip();
   TEST_ASSERT_EQUAL_INT(123, g_read.memory.fact_cache_mb);
}

static void test_memory_fact_cache_mb_is_clamped(void) {
   g_written.memory.fact_cache_mb = 1; /* below the floor */
   round_trip();
   TEST_ASSERT_EQUAL_INT(MEMORY_FACT_CACHE_MB_MIN, g_read.memory.fact_cache_mb);
}

/* The voice idle timeout: 0 is off, 5 is allowed, 1-4 rises to 5, and the
 * settings POST shares these bounds (config_clamp_memory). */
static void test_memory_idle_timeout_bounds(void) {
   g_written.memory.conversation_idle_timeout_min = 5;
   round_trip();
   TEST_ASSERT_EQUAL_INT(5, g_read.memory.conversation_idle_timeout_min);

   memory_config_t m = g_written.memory;
   m.conversation_idle_timeout_min = 0;
   config_clamp_memory(&m);
   TEST_ASSERT_EQUAL_INT(0, m.conversation_idle_timeout_min);
   m.conversation_idle_timeout_min = 3;
   config_clamp_memory(&m);
   TEST_ASSERT_EQUAL_INT(5, m.conversation_idle_timeout_min);
   m.conversation_idle_timeout_min = 90;
   m.context_budget_tokens = 99999;
   config_clamp_memory(&m);
   TEST_ASSERT_EQUAL_INT(60, m.conversation_idle_timeout_min);
   TEST_ASSERT_EQUAL_INT(2000, m.context_budget_tokens);
}

/* --- section coverage ------------------------------------------------------
 * The generic half: every section config_write_toml is responsible for must
 * appear in its output.  A new section wired into the parser but not the writer
 * fails HERE with its own name, rather than silently eating user settings.
 *
 * Tool-owned sections ([home_assistant], [phone], ...) are excluded — they
 * are emitted via tool_registry_write_configs(), which this test stubs out.
 * [api_keys] is excluded too: it is the legacy secrets spelling, superseded by
 * [secrets], and deliberately never written back. */

/* --- [llm.cloud] use_openrouter retirement (2a) --------------------------- */

/* config_migrate folds a legacy use_openrouter=true into provider="openrouter" and
 * clears the bool, so an existing gateway install upgrades transparently. Idempotent. */
static void test_use_openrouter_migrates_to_provider(void) {
   g_written.llm.cloud.use_openrouter = true;
   strncpy(g_written.llm.cloud.provider, "claude", sizeof(g_written.llm.cloud.provider) - 1);

   config_migrate(&g_written);
   TEST_ASSERT_EQUAL_STRING("openrouter", g_written.llm.cloud.provider);
   TEST_ASSERT_FALSE(g_written.llm.cloud.use_openrouter);

   /* Idempotent: a second pass changes nothing. */
   config_migrate(&g_written);
   TEST_ASSERT_EQUAL_STRING("openrouter", g_written.llm.cloud.provider);
   TEST_ASSERT_FALSE(g_written.llm.cloud.use_openrouter);
}

/* The retired use_openrouter key is NEVER written back — a stale in-memory true value
 * must not reappear in the emitted TOML (it is silently dropped, then migrated away on
 * the next load). This is the inverse of the silent-data-loss guard above. */
static void test_use_openrouter_not_written(void) {
   g_written.llm.cloud.use_openrouter = true;
   TEST_ASSERT_EQUAL_INT(0, config_write_toml(&g_written, RT_PATH));

   FILE *fp = fopen(RT_PATH, "r");
   TEST_ASSERT_NOT_NULL(fp);
   char line[512];
   bool found = false;
   while (fgets(line, sizeof(line), fp)) {
      if (strstr(line, "use_openrouter")) {
         found = true;
         break;
      }
   }
   fclose(fp);
   TEST_ASSERT_FALSE_MESSAGE(found, "retired use_openrouter must not be written to dawn.toml");
}

/* --- [vision] capture_history_count retirement ---------------------------- */

/* Retired: never written back, and an older dawn.toml that still sets it
 * parses (one "retired, ignored" warning, not a typo warning). */
static void test_capture_history_count_retired(void) {
   TEST_ASSERT_EQUAL_INT(0, config_write_toml(&g_written, RT_PATH));
   FILE *fp = fopen(RT_PATH, "r");
   TEST_ASSERT_NOT_NULL(fp);
   char line[512];
   bool found = false;
   while (fgets(line, sizeof(line), fp)) {
      found = found || strstr(line, "capture_history_count") != NULL;
   }
   fclose(fp);
   TEST_ASSERT_FALSE_MESSAGE(found, "retired capture_history_count must not be written");

   fp = fopen(RT_PATH, "w");
   TEST_ASSERT_NOT_NULL(fp);
   fputs("[vision]\nmax_images = 3\ncapture_history_count = 4\n", fp);
   fclose(fp);
   test_stub_reset_warnings();
   TEST_ASSERT_EQUAL_INT(0, config_parse_file(RT_PATH, &g_read));
   TEST_ASSERT_EQUAL_INT(3, g_read.vision.max_images);
   TEST_ASSERT_EQUAL_INT(1, test_stub_warning_count());
}

/* --- [shutdown] ---------------------------------------------------------- */

/* The settings panel edits [shutdown] and the tool reads it from the global
 * config, so the writer must keep it; the passphrase is free text. */
static void test_shutdown_roundtrip(void) {
   g_written.shutdown.enabled = true;
   snprintf(g_written.shutdown.passphrase, sizeof(g_written.shutdown.passphrase),
            "open \"sesame\"");
   round_trip();
   TEST_ASSERT_TRUE(g_read.shutdown.enabled);
   TEST_ASSERT_EQUAL_STRING("open \"sesame\"", g_read.shutdown.passphrase);
}

/* --- memory search settings retired with their experiments ---------------- */

static void test_memory_search_keys_retired(void) {
   static const char *const retired[] = { "rrf_enabled",         "bm25_enabled",
                                          "memory_text_minimal", "entity_grounding_bonus",
                                          "use_query_scoring",   "entity_bonus",
                                          "classifier_enabled",  "category_threshold" };
   const int n_retired = (int)(sizeof(retired) / sizeof(retired[0]));
   TEST_ASSERT_EQUAL_INT(0, config_write_toml(&g_written, RT_PATH));
   FILE *fp = fopen(RT_PATH, "r");
   TEST_ASSERT_NOT_NULL(fp);
   char line[512];
   while (fgets(line, sizeof(line), fp)) {
      for (int i = 0; i < n_retired; i++)
         TEST_ASSERT_NULL_MESSAGE(strstr(line, retired[i]), "a retired key was written");
   }
   fclose(fp);

   /* An older file that still sets them parses: one note per key, no typo
    * warnings. */
   fp = fopen(RT_PATH, "w");
   TEST_ASSERT_NOT_NULL(fp);
   fputs("[memory.embeddings]\nrrf_enabled = false\nbm25_enabled = true\n"
         "memory_text_minimal = true\ncategory_threshold = 0.25\n"
         "[memory.graph_retrieval]\nmax_facts_per_query = 25\n"
         "entity_grounding_bonus = 0.40\nuse_query_scoring = true\nentity_bonus = 0.00\n"
         "[memory.focus_injection]\nclassifier_enabled = false\n",
         fp);
   fclose(fp);
   test_stub_reset_warnings();
   TEST_ASSERT_EQUAL_INT(0, config_parse_file(RT_PATH, &g_read));
   TEST_ASSERT_EQUAL_INT(25, g_read.memory.graph_retrieval.max_facts_per_query);
   TEST_ASSERT_EQUAL_INT(n_retired, test_stub_warning_count());
}

static void test_all_writer_owned_sections_present(void) {
   /* Every section config_write_toml() emits, INCLUDING sub-tables. Parent-only
    * coverage would let an entire [llm.tools] or [memory.embeddings] writer block
    * be deleted while this test stayed green — each sub-table is separately
    * parsed and is exactly as losable as [jobs] was. */
   static const char *const required[] = {
      "[general]",
      "[persona]",
      "[localization]",
      "[audio]",
      "[audio.bargein]",
      "[vad]",
      "[vad.chunking]",
      "[asr]",
      "[tts]",
      "[commands]",
      "[llm]",
      "[llm.cloud]",
      "[llm.local]",
      "[llm.thinking]",
      "[llm.tools]",
      "[llm.silent_observe]",
      "[memory]",
      "[memory.decay]",
      "[memory.embeddings]",
      "[memory.entity_merge]",
      "[memory.focus_injection]",
      "[memory.focus_injection.dominant_token_heuristic]",
      "[memory.focus_injection.source_weights]",
      "[memory.graph_retrieval]",
      "[memory.recovery]",
      "[webui]",
      "[network]",
      "[mqtt]",
      "[music]",
      "[music.plex]",
      "[music.streaming]",
      "[messaging.sms]",
      "[search]",
      "[search.summarizer]",
      "[documents]",
      "[images]",
      "[vision]",
      "[shutdown]",
      "[debug]",
      "[paths]",
      "[url_fetcher]",
      "[url_fetcher.flaresolverr]",
      "[url_fetcher.tavily]",
      "[calendar]",
      "[tui]",
      "[ota]",
      "[attention]",
      "[scheduler]",
      "[jobs]",
      "[research]",
      "[mcp]",
      "[code_projects]",
   };

   /* Two sections are legitimately CONDITIONAL — [persona] is emitted only when
    * a description, values or voice exists, [url_fetcher] only when it holds non-default content.
    * That is safe (the emit condition is derived from the parsed content, so
    * anything a user actually set round-trips); it just means the section is
    * absent at defaults.  Give both a triggering value so this test exercises
    * their real write path instead of asserting on an omission the writer is
    * correct to make. */
   snprintf(g_written.persona.description, sizeof(g_written.persona.description), "%s",
            "test persona");
   snprintf(g_written.url_fetcher.fallback, sizeof(g_written.url_fetcher.fallback), "%s", "tavily");

   TEST_ASSERT_EQUAL_INT(0, config_write_toml(&g_written, RT_PATH));

   FILE *fp = fopen(RT_PATH, "rb");
   TEST_ASSERT_NOT_NULL(fp);
   static char buf[512 * 1024];
   size_t n = fread(buf, 1, sizeof(buf) - 1, fp);
   fclose(fp);
   buf[n] = '\0';
   TEST_ASSERT_GREATER_THAN_UINT(0, (unsigned)n);
   /* A truncated read would report every trailing section as "never emitted" —
    * the most misleading possible failure from the one test whose message is
    * engineered to be self-explanatory. Fail loudly on the real cause instead. */
   TEST_ASSERT_LESS_THAN_MESSAGE(sizeof(buf) - 1, n,
                                 "config output exceeded the read buffer; "
                                 "grow buf[] — section results are unreliable");

   /* Collect every miss before failing, so one run names all of them. */
   char missing[512] = { 0 };
   size_t used = 0;
   for (size_t i = 0; i < sizeof(required) / sizeof(required[0]); i++) {
      if (strstr(buf, required[i]) == NULL) {
         int w = snprintf(missing + used, sizeof(missing) - used, "%s%s", used ? " " : "",
                          required[i]);
         if (w > 0 && (size_t)w < sizeof(missing) - used) {
            used += (size_t)w;
         }
      }
   }
   if (missing[0] != '\0') {
      char msg[768];
      snprintf(msg, sizeof(msg),
               "config_write_toml() never emits: %s — a WebUI settings save will DELETE "
               "these from dawn.toml and revert those settings to defaults",
               missing);
      TEST_FAIL_MESSAGE(msg);
   }
}

/* A written file must re-parse cleanly — a malformed emit (bad quoting, stray
 * newline) would otherwise surface only as mysterious settings loss at runtime. */
static void test_written_file_reparses(void) {
   /* Guard the [webui] allowed_origins round-trip (silent-deletion hazard). */
   snprintf(g_written.webui.allowed_origins, sizeof(g_written.webui.allowed_origins), "%s",
            "https://localhost:5273,https://hud.example.com");
   /* Guard the [webui] aurora_path round-trip (conditional-emit silent-deletion hazard). */
   snprintf(g_written.webui.aurora_path, sizeof(g_written.webui.aurora_path), "%s",
            "/opt/aurora/dist");
   round_trip();
   TEST_ASSERT_EQUAL_STRING(g_written.general.ai_name, g_read.general.ai_name);
   TEST_ASSERT_EQUAL_STRING(g_written.webui.allowed_origins, g_read.webui.allowed_origins);
   TEST_ASSERT_EQUAL_STRING(g_written.webui.aurora_path, g_read.webui.aurora_path);
}

/* String values must be ESCAPED, never fprintf'd raw.  A raw "%s" write lets a
 * value close its own quote and forge TOML keys — an admin could then set
 * options the settings POST handler deliberately refuses to accept — and a raw
 * control character emits a dawn.toml the parser rejects on the next boot,
 * wedging the config from one bad value. */
static void test_string_values_cannot_forge_toml(void) {
   /* Closes the quote, then tries to flip an unrelated setting and open a new
    * table — the classic breakout. */
   snprintf(g_written.webui.www_path, sizeof(g_written.webui.www_path), "%s",
            "/var/www\"\nrequire_tls = true\n\n[bogus]\nx = \"y");
   g_written.ota.require_tls = false;

   round_trip();

   /* Survives as DATA, byte-identical — not as structure. */
   TEST_ASSERT_EQUAL_STRING(g_written.webui.www_path, g_read.webui.www_path);
   /* And the smuggled assignment did NOT take effect. */
   TEST_ASSERT_FALSE(g_read.ota.require_tls);
}

static void test_control_characters_survive_the_round_trip(void) {
   /* Raw C0 controls are illegal in a TOML basic string; they must go out as
    * \uXXXX or the next boot cannot parse the file at all. */
   snprintf(g_written.general.room, sizeof(g_written.general.room), "%s", "lab\x01\x1f\x7f end");

   round_trip(); /* asserts a clean re-parse with zero warnings */

   TEST_ASSERT_EQUAL_STRING(g_written.general.room, g_read.general.room);
}

/* secrets.toml is rewritten from the struct by a WebUI settings save too: an
 * entry the writer leaves out is deleted from the user's file.  [secrets.mcp]
 * holds the tokens the MCP bridge sends, so it must survive the round trip,
 * and the file stays private even if it was looser before. */
static void test_mcp_secrets_survive_and_file_stays_private(void) {
   static secrets_config_t w, r;
   memset(&w, 0, sizeof(w));
   memset(&r, 0, sizeof(r));
   safe_strscpy(w.claude_api_key, "sk-ant-x");
   safe_strscpy(w.youtube_api_key, "AIza-yt-key");
   w.mcp_count = 2;
   safe_strscpy(w.mcp[0].name, "agents");
   safe_strscpy(w.mcp[0].token, "tok-\"quoted\"-1");
   safe_strscpy(w.mcp[1].name, "agents-lab");
   safe_strscpy(w.mcp[1].token, "tok2");

   char path[TEST_TMP_PATH_MAX];
   test_tmp_path(path, sizeof(path), "secrets_rt.toml");
   FILE *f = fopen(path, "w");
   fclose(f);
   chmod(path, 0644);
   TEST_ASSERT_EQUAL_INT(0, secrets_write_toml(&w, path));
   struct stat st;
   TEST_ASSERT_EQUAL_INT(0, stat(path, &st));
   TEST_ASSERT_EQUAL_INT(0600, st.st_mode & 0777);

   TEST_ASSERT_EQUAL_INT(0, config_parse_secrets(path, &r));
   TEST_ASSERT_EQUAL_STRING("sk-ant-x", r.claude_api_key);
   TEST_ASSERT_EQUAL_STRING("AIza-yt-key", r.youtube_api_key);
   TEST_ASSERT_EQUAL_INT(2, r.mcp_count);
   TEST_ASSERT_EQUAL_STRING("agents", r.mcp[0].name);
   TEST_ASSERT_EQUAL_STRING("tok-\"quoted\"-1", r.mcp[0].token);
   TEST_ASSERT_EQUAL_STRING("agents-lab", r.mcp[1].name);
   TEST_ASSERT_EQUAL_STRING("tok2", r.mcp[1].token);
   remove(path);
}

/* A name that isn't a bare key would be written back as a broken line, and
 * secrets.toml (every key in it) would then fail to load: such names are
 * dropped when read. */
static void test_mcp_secret_names_that_cannot_be_written_are_dropped(void) {
   static secrets_config_t r;
   memset(&r, 0, sizeof(r));
   char path[TEST_TMP_PATH_MAX];
   test_tmp_path(path, sizeof(path), "secrets_names.toml");
   FILE *f = fopen(path, "w");
   fprintf(f, "[secrets.mcp]\n\"\" = \"a\"\n\"x y\" = \"b\"\nok = \"c\"\nn = 3\n");
   fclose(f);
   TEST_ASSERT_EQUAL_INT(0, config_parse_secrets(path, &r));
   TEST_ASSERT_EQUAL_INT(1, r.mcp_count);
   TEST_ASSERT_EQUAL_STRING("ok", r.mcp[0].name);
   remove(path);
}

int main(void) {
   test_tmp_path(RT_PATH, sizeof(RT_PATH), "test_config_roundtrip.toml");
   UNITY_BEGIN();
   RUN_TEST(test_persona_halves_round_trip);
   RUN_TEST(test_persona_apostrophe_runs_round_trip);
   RUN_TEST(test_persona_cut_keeps_whole_characters);
   RUN_TEST(test_jobs_roundtrip);
   RUN_TEST(test_mcp_server_roundtrip);
   RUN_TEST(test_memory_extraction_effort_roundtrip);
   RUN_TEST(test_memory_extraction_effort_clamps);
   RUN_TEST(test_memory_consolidator_keys_retired);
   RUN_TEST(test_asr_roundtrip);
   RUN_TEST(test_vad_roundtrip);
   RUN_TEST(test_research_roundtrip);
   RUN_TEST(test_event_chunk_cap_has_a_floor);
   RUN_TEST(test_scheduler_roundtrip);
   RUN_TEST(test_llm_tools_roundtrip);
   RUN_TEST(test_llm_local_fallback_roundtrip);
   RUN_TEST(test_memory_citation_roundtrip);
   RUN_TEST(test_focus_document_min_relevance_roundtrip);
   RUN_TEST(test_memory_fact_cache_mb_roundtrip);
   RUN_TEST(test_memory_fact_cache_mb_is_clamped);
   RUN_TEST(test_memory_idle_timeout_bounds);
   RUN_TEST(test_use_openrouter_migrates_to_provider);
   RUN_TEST(test_capture_history_count_retired);
   RUN_TEST(test_memory_search_keys_retired);
   RUN_TEST(test_use_openrouter_not_written);
   RUN_TEST(test_shutdown_roundtrip);
   RUN_TEST(test_all_writer_owned_sections_present);
   RUN_TEST(test_written_file_reparses);
   RUN_TEST(test_string_values_cannot_forge_toml);
   RUN_TEST(test_control_characters_survive_the_round_trip);
   RUN_TEST(test_mcp_secrets_survive_and_file_stays_private);
   RUN_TEST(test_mcp_secret_names_that_cannot_be_written_are_dropped);
   RUN_TEST(test_numbers_survive_the_terminal_locale);
   return UNITY_END();
}
