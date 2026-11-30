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
 * The Home Assistant service against a fake Home Assistant: libcurl's easy API
 * is replaced (test_ha_fake_curl.c), so every request the service makes is counted and
 * answered here.  Covers when an entity snapshot fetches (not while the
 * realtime cache is live), the board's single-attempt service call, and the
 * tool's [home_assistant] section after the retired `realtime` key.
 */

#include <json-c/json.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "core/scheduled_context.h"
#include "core/session_manager.h"
#include "core/tool_call_policy.h"
#include "core/turn_origin.h"
#include "test_ha_fake_curl.h"
#include "toml.h"
#include "tools/homeassistant_service.h"
#include "tools/homeassistant_tool.h"
#include "tools/homeassistant_ws.h"
#include "tools/tool_registry.h"
#include "unity.h"

/* The clock the service reads (time()), so a test can move past the cache TTL. */
static time_t s_now = 1800000000;

time_t time(time_t *out) {
   if (out)
      *out = s_now;
   return s_now;
}

/* =============================================================================
 * What homeassistant_tool.c and tool_registry.c reach outside this test
 * ============================================================================= */

void llm_tools_invalidate_cache(void) {
}

void invalidate_system_instructions(void) {
}

bool scheduled_context_get(int *user_id_out) {
   (void)user_id_out;
   return false;
}

session_t *session_get_command_context(void) {
   return NULL;
}

int session_effective_user_id(session_t *session) {
   (void)session;
   return 0;
}

int session_default_voice_user_id(void) {
   return 0;
}

bool tool_call_policy_decided(tool_action_kind_t *kind) {
   (void)kind;
   return false;
}

bool turn_origin_capture(turn_origin_t *out) {
   (void)out;
   return false;
}

/* The listener isn't run here; seed_like_the_listener() does its cache work. */
int homeassistant_ws_start(bool insecure_tls) {
   (void)insecure_tls;
   return 0;
}

void homeassistant_ws_stop(void) {
}

/* =============================================================================
 * Helpers
 * ============================================================================= */

/* What the realtime listener does at LIVE: areas from the registries, then the
 * seed, then the cache is marked live. */
static void seed_like_the_listener(void) {
   json_object *areas = json_tokener_parse("[{\"area_id\":\"office\",\"name\":\"Office\"}]");
   json_object *entities = json_tokener_parse(
       "[{\"entity_id\":\"light.office\",\"area_id\":\"office\",\"device_id\":null}]");
   json_object *devices = json_tokener_parse("[]");
   json_object *states = json_tokener_parse("[{\"entity_id\":\"light.office\",\"state\":\"on\","
                                            "\"attributes\":{\"friendly_name\":\"Office Light\"}},"
                                            "{\"entity_id\":\"switch.fan\",\"state\":\"off\","
                                            "\"attributes\":{\"friendly_name\":\"Fan\"}}]");
   TEST_ASSERT_EQUAL_INT(HA_OK, homeassistant_cache_replace_areas(areas, entities, devices));
   TEST_ASSERT_EQUAL_INT(HA_OK, homeassistant_cache_replace_from_states(states));
   json_object_put(areas);
   json_object_put(entities);
   json_object_put(devices);
   json_object_put(states);
   homeassistant_cache_set_live(true);
}

void setUp(void) {
   TEST_ASSERT_EQUAL_INT(HA_OK, homeassistant_init(HA_FAKE_BASE, "token"));
   TEST_ASSERT_TRUE(homeassistant_is_connected());
   ha_fake_states_requests = 0;
   ha_fake_service_requests = 0;
   ha_fake_service_code = 200;
}

void tearDown(void) {
   homeassistant_cleanup();
}

/* =============================================================================
 * Tests
 * ============================================================================= */

/* A board refresh while the listener keeps the cache current answers from the
 * cache, with its areas, and asks Home Assistant nothing. */
static void test_forced_snapshot_reads_live_cache(void) {
   seed_like_the_listener();
   ha_entity_list_t *snap = malloc(sizeof(*snap));
   TEST_ASSERT_NOT_NULL(snap);
   TEST_ASSERT_EQUAL_INT(HA_OK, homeassistant_snapshot_entities(snap, true));
   TEST_ASSERT_EQUAL_INT(0, ha_fake_states_requests);
   TEST_ASSERT_EQUAL_INT(2, snap->count);
   TEST_ASSERT_EQUAL_STRING("light.office", snap->entities[0].entity_id);
   TEST_ASSERT_EQUAL_STRING("on", snap->entities[0].state);
   TEST_ASSERT_EQUAL_STRING("Office", snap->entities[0].area_name);
   TEST_ASSERT_EQUAL_INT64(s_now, snap->cached_at);
   free(snap);
}

/* A quiet house: past the TTL, a live cache is still current, so a plain list
 * asks Home Assistant nothing and reports the cache as of now. */
static void test_snapshot_past_ttl_reads_live_cache(void) {
   seed_like_the_listener();
   s_now += HA_ENTITY_CACHE_TTL_SEC + 1;
   ha_entity_list_t *snap = malloc(sizeof(*snap));
   TEST_ASSERT_NOT_NULL(snap);
   TEST_ASSERT_EQUAL_INT(HA_OK, homeassistant_snapshot_entities(snap, false));
   TEST_ASSERT_EQUAL_INT(0, ha_fake_states_requests);
   TEST_ASSERT_EQUAL_INT(2, snap->count);
   TEST_ASSERT_EQUAL_INT64(s_now, snap->cached_at);
   free(snap);
}

/* Without a live cache a forced snapshot fetches, as before. */
static void test_forced_snapshot_fetches_when_not_live(void) {
   seed_like_the_listener();
   homeassistant_cache_set_live(false);
   ha_entity_list_t *snap = malloc(sizeof(*snap));
   TEST_ASSERT_NOT_NULL(snap);
   TEST_ASSERT_EQUAL_INT(HA_OK, homeassistant_snapshot_entities(snap, true));
   TEST_ASSERT_EQUAL_INT(1, ha_fake_states_requests);
   TEST_ASSERT_EQUAL_INT(1, snap->count);
   TEST_ASSERT_EQUAL_STRING("off", snap->entities[0].state);
   free(snap);
}

/* Cleanup empties the cache (a reconfigure, a shutdown), so it isn't live. */
static void test_cleanup_clears_live(void) {
   seed_like_the_listener();
   homeassistant_cleanup();
   TEST_ASSERT_FALSE(homeassistant_cache_is_live());
}

/* The board's call is made once on a failure; the tool's call still retries. */
static void test_board_service_call_is_one_attempt(void) {
   ha_fake_service_code = 500;
   TEST_ASSERT_EQUAL_INT(HA_ERR_API,
                         homeassistant_call_service(NULL, "turn_on", "light.office", NULL));
   TEST_ASSERT_EQUAL_INT(1, ha_fake_service_requests);

   ha_fake_service_requests = 0;
   TEST_ASSERT_EQUAL_INT(HA_ERR_API, homeassistant_turn_on("light.office"));
   TEST_ASSERT_EQUAL_INT(HA_API_MAX_RETRIES, ha_fake_service_requests);
}

/* A dawn.toml that still sets `realtime` parses, and a settings save drops it. */
static void test_retired_realtime_key(void) {
   char in[64];
   char out[64];
   snprintf(in, sizeof(in), "/tmp/ha_cfg_in_%d.toml", (int)getpid());
   snprintf(out, sizeof(out), "/tmp/ha_cfg_out_%d.toml", (int)getpid());

   TEST_ASSERT_EQUAL_INT(0, tool_registry_init());
   TEST_ASSERT_EQUAL_INT(0, homeassistant_tool_register());

   FILE *fp = fopen(in, "w");
   TEST_ASSERT_NOT_NULL(fp);
   fputs("[home_assistant]\nrealtime = false\nled_hue_correction = 30\n", fp);
   fclose(fp);
   TEST_ASSERT_EQUAL_INT(0, tool_registry_parse_configs(in));

   fp = fopen(out, "w");
   TEST_ASSERT_NOT_NULL(fp);
   tool_registry_write_configs(fp);
   fclose(fp);

   fp = fopen(out, "r");
   TEST_ASSERT_NOT_NULL(fp);
   char err[128];
   toml_table_t *root = toml_parse_file(fp, err, sizeof(err));
   fclose(fp);
   TEST_ASSERT_NOT_NULL_MESSAGE(root, err);
   toml_table_t *section = toml_table_in(root, "home_assistant");
   TEST_ASSERT_NOT_NULL(section);
   TEST_ASSERT_FALSE(toml_key_exists(section, "realtime"));
   toml_datum_t hue = toml_int_in(section, "led_hue_correction");
   TEST_ASSERT_TRUE(hue.ok);
   TEST_ASSERT_EQUAL_INT(30, (int)hue.u.i);
   toml_free(root);

   tool_registry_shutdown();
   remove(in);
   remove(out);
}

int main(void) {
   UNITY_BEGIN();
   RUN_TEST(test_forced_snapshot_reads_live_cache);
   RUN_TEST(test_snapshot_past_ttl_reads_live_cache);
   RUN_TEST(test_forced_snapshot_fetches_when_not_live);
   RUN_TEST(test_cleanup_clears_live);
   RUN_TEST(test_board_service_call_is_one_attempt);
   RUN_TEST(test_retired_realtime_key);
   return UNITY_END();
}
