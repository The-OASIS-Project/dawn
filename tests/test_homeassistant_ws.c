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
 * The Home Assistant realtime listener, driven frame by frame through its
 * libwebsockets callback with no thread and no network: libwebsockets is
 * replaced below (what the listener writes is captured), the monotonic clock
 * is the test's, and the real Home Assistant service holds the cache the rest
 * of DAWN reads (libcurl replaced by test_ha_fake_curl.c).
 */

#include <json-c/json.h>
#include <libwebsockets.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include "test_ha_fake_curl.h"
#include "tools/homeassistant_service.h"
#include "tools/homeassistant_ws.h"
#include "tools/homeassistant_ws_internal.h"
#include "unity.h"

/* =============================================================================
 * The clock: CLOCK_MONOTONIC is the test's, the others are the system's
 * ============================================================================= */

static int64_t s_mono_ms;

int clock_gettime(clockid_t clk, struct timespec *ts) {
   if (clk == CLOCK_MONOTONIC) {
      ts->tv_sec = (time_t)(s_mono_ms / 1000);
      ts->tv_nsec = (long)(s_mono_ms % 1000) * 1000000L;
      return 0;
   }
   return (int)syscall(SYS_clock_gettime, clk, ts);
}

/* =============================================================================
 * libwebsockets, replaced: one fake connection, writes captured
 * ============================================================================= */

static char s_fake_wsi_storage;
#define FAKE_WSI ((struct lws *)&s_fake_wsi_storage)

#define MAX_SENT 128
/* Each frame the listener wrote, as "type" or "subscribe_events:<event_type>". */
static char s_sent[MAX_SENT][64];
static int s_sent_count;
static int64_t s_last_cmd_id = -1;
static bool s_writable;

int lws_callback_on_writable(struct lws *wsi) {
   (void)wsi;
   s_writable = true;
   return 0;
}

int lws_write(struct lws *wsi, unsigned char *buf, size_t len, enum lws_write_protocol protocol) {
   (void)wsi;
   (void)protocol;
   char *copy = strndup((const char *)buf, len);
   TEST_ASSERT_NOT_NULL(copy);
   json_object *obj = json_tokener_parse(copy);
   free(copy);
   TEST_ASSERT_NOT_NULL(obj);
   json_object *type = NULL, *event_type = NULL, *id = NULL;
   json_object_object_get_ex(obj, "type", &type);
   const char *t = json_object_get_string(type);
   TEST_ASSERT_LESS_THAN_INT(MAX_SENT, s_sent_count);
   if (json_object_object_get_ex(obj, "event_type", &event_type))
      snprintf(s_sent[s_sent_count], sizeof(s_sent[0]), "%s:%s", t,
               json_object_get_string(event_type));
   else
      snprintf(s_sent[s_sent_count], sizeof(s_sent[0]), "%s", t);
   s_sent_count++;
   if (strcmp(t, "ping") != 0 && json_object_object_get_ex(obj, "id", &id))
      s_last_cmd_id = json_object_get_int64(id);
   json_object_put(obj);
   return (int)len;
}

int lws_is_final_fragment(struct lws *wsi) {
   (void)wsi;
   return 1;
}

size_t lws_remaining_packet_payload(struct lws *wsi) {
   (void)wsi;
   return 0;
}

void lws_set_timeout(struct lws *wsi, enum pending_timeout reason, int secs) {
   (void)wsi;
   (void)reason;
   (void)secs;
}

/* Only the thread and start/stop use these; this test runs neither. */
struct lws *lws_client_connect_via_info(const struct lws_client_connect_info *ccinfo) {
   (void)ccinfo;
   return NULL;
}

int lws_service(struct lws_context *context, int timeout_ms) {
   (void)context;
   (void)timeout_ms;
   return 0;
}

struct lws_context *lws_create_context(const struct lws_context_creation_info *info) {
   (void)info;
   return NULL;
}

void lws_context_destroy(struct lws_context *context) {
   (void)context;
}

void lws_cancel_service(struct lws_context *context) {
   (void)context;
}

/* =============================================================================
 * Driving the listener
 * ============================================================================= */

/* Let the listener send what it has queued, one frame per writeable callback. */
static void pump(void) {
   while (s_writable) {
      s_writable = false;
      ha_ws_callback(FAKE_WSI, LWS_CALLBACK_CLIENT_WRITEABLE, NULL, NULL, 0);
   }
}

static void receive(const char *frame) {
   char *copy = strdup(frame);
   TEST_ASSERT_NOT_NULL(copy);
   ha_ws_callback(FAKE_WSI, LWS_CALLBACK_CLIENT_RECEIVE, NULL, copy, strlen(copy));
   free(copy);
   pump();
}

/* Answer the command the listener sent last. */
static void reply(bool ok, const char *result) {
   char frame[2048];
   snprintf(frame, sizeof(frame), "{\"id\":%lld,\"type\":\"result\",\"success\":%s,\"result\":%s}",
            (long long)s_last_cmd_id, ok ? "true" : "false", result ? result : "null");
   receive(frame);
}

static void tick(int64_t advance_ms) {
   s_mono_ms += advance_ms;
   ha_ws_run_checks();
   pump();
}

static const char *last_sent(void) {
   return s_sent_count > 0 ? s_sent[s_sent_count - 1] : "";
}

static int count_sent(const char *what) {
   int n = 0;
   for (int i = 0; i < s_sent_count; i++)
      n += strcmp(s_sent[i], what) == 0;
   return n;
}

static void event(const char *event_type, const char *data) {
   char frame[1024];
   snprintf(frame, sizeof(frame),
            "{\"id\":1,\"type\":\"event\",\"event\":{\"event_type\":\"%s\",\"data\":%s}}",
            event_type, data);
   receive(frame);
}

static void lamp_changed(const char *state) {
   char data[512];
   snprintf(data, sizeof(data),
            "{\"entity_id\":\"light.lamp\",\"new_state\":{\"entity_id\":\"light.lamp\","
            "\"state\":\"%s\",\"attributes\":{\"friendly_name\":\"Lamp\"}}}",
            state);
   event("state_changed", data);
}

#define AREAS \
   "[{\"area_id\":\"office\",\"name\":\"Office\"},{\"area_id\":\"den\",\"name\":\"Den\"}]"
#define LAMP_IN(area) "[{\"entity_id\":\"light.lamp\",\"area_id\":\"" area "\",\"device_id\":null}]"
#define LAMP_STATE(state)                                    \
   "[{\"entity_id\":\"light.lamp\",\"state\":\"" state "\"," \
   "\"attributes\":{\"friendly_name\":\"Lamp\"}}]"

/* The registry lists and the seed, from the area list the listener just asked
 * for. */
static void answer_registries_and_seed(const char *entities, const char *states) {
   TEST_ASSERT_EQUAL_STRING("config/area_registry/list", last_sent());
   reply(true, AREAS);
   TEST_ASSERT_EQUAL_STRING("config/entity_registry/list", last_sent());
   reply(true, entities);
   TEST_ASSERT_EQUAL_STRING("config/device_registry/list", last_sent());
   reply(true, "[]");
   TEST_ASSERT_EQUAL_STRING("get_states", last_sent());
   reply(true, states);
}

/* auth through the subscriptions; @p refuse is "state_changed", a registry
 * event, or NULL. */
static void subscribe_all(const char *refuse) {
   receive("{\"type\":\"auth_required\"}");
   TEST_ASSERT_EQUAL_STRING("auth", last_sent());
   receive("{\"type\":\"auth_ok\"}");
   for (int i = 0; i < 4; i++) {
      const char *sent = last_sent();
      TEST_ASSERT_EQUAL_STRING_LEN("subscribe_events:", sent, 17);
      reply(!(refuse && strcmp(sent + 17, refuse) == 0), NULL);
   }
}

static void handshake(void) {
   subscribe_all(NULL);
   answer_registries_and_seed(LAMP_IN("office"), LAMP_STATE("on"));
}

static void lamp(ha_entity_t *out) {
   TEST_ASSERT_TRUE(homeassistant_copy_entity("light.lamp", out));
}

/* A registry change, then its debounce, so the reseed has started. */
static void start_reseed(void) {
   event("entity_registry_updated", "{\"action\":\"update\",\"entity_id\":\"light.lamp\"}");
   tick(1000);
   TEST_ASSERT_EQUAL_STRING("config/area_registry/list", last_sent());
}

void setUp(void) {
   TEST_ASSERT_EQUAL_INT(HA_OK, homeassistant_init(HA_FAKE_BASE, "token"));
   ha_ws_reset_connection();
   (void)ha_ws_take_reconnect_request();
   s_sent_count = 0;
   s_last_cmd_id = -1;
   s_writable = false;
   s_mono_ms = 1000000;
   ha_ws_callback(FAKE_WSI, LWS_CALLBACK_CLIENT_ESTABLISHED, NULL, NULL, 0);
}

void tearDown(void) {
   ha_fake_unreachable = 0;
   ha_ws_callback(FAKE_WSI, LWS_CALLBACK_CLIENT_CLOSED, NULL, NULL, 0);
   ha_ws_reset_connection();
   homeassistant_cleanup();
}

/* =============================================================================
 * Tests
 * ============================================================================= */

/* The handshake sends each step in order, the cache is live only once seeded,
 * and an entity's room comes from the registries. */
static void test_handshake(void) {
   subscribe_all(NULL);
   TEST_ASSERT_EQUAL_STRING("auth", s_sent[0]);
   TEST_ASSERT_EQUAL_STRING("subscribe_events:state_changed", s_sent[1]);
   TEST_ASSERT_EQUAL_STRING("subscribe_events:area_registry_updated", s_sent[2]);
   TEST_ASSERT_EQUAL_STRING("subscribe_events:entity_registry_updated", s_sent[3]);
   TEST_ASSERT_EQUAL_STRING("subscribe_events:device_registry_updated", s_sent[4]);
   TEST_ASSERT_EQUAL_STRING("config/area_registry/list", s_sent[5]);
   reply(true, AREAS);
   reply(true, LAMP_IN("office"));
   reply(true, "[]");
   TEST_ASSERT_EQUAL_STRING("config/entity_registry/list", s_sent[6]);
   TEST_ASSERT_EQUAL_STRING("config/device_registry/list", s_sent[7]);
   TEST_ASSERT_EQUAL_STRING("get_states", s_sent[8]);
   TEST_ASSERT_FALSE(homeassistant_cache_is_live());
   reply(true, LAMP_STATE("on"));
   TEST_ASSERT_EQUAL_INT(9, s_sent_count);
   TEST_ASSERT_TRUE(homeassistant_cache_is_live());

   ha_entity_t e;
   lamp(&e);
   TEST_ASSERT_EQUAL_STRING("on", e.state);
   TEST_ASSERT_EQUAL_STRING("Office", e.area_name);
}

/* A state change while live reaches the cache after the coalescing window. */
static void test_state_change_while_live(void) {
   handshake();
   lamp_changed("off");
   tick(200);
   ha_entity_t e;
   lamp(&e);
   TEST_ASSERT_EQUAL_STRING("off", e.state);
}

/* A registry change waits out the debounce, then re-reads the registries and
 * the states; the lamp's new room shows, and the cache stays live. */
static void test_registry_change_moves_room(void) {
   handshake();
   int before = s_sent_count;
   event("entity_registry_updated", "{\"action\":\"update\",\"entity_id\":\"light.lamp\"}");
   tick(0);
   tick(999);
   TEST_ASSERT_EQUAL_INT(before, s_sent_count);
   tick(1);
   TEST_ASSERT_EQUAL_INT(before + 1, s_sent_count);
   TEST_ASSERT_TRUE(homeassistant_cache_is_live());
   TEST_ASSERT_EQUAL_STRING("config/area_registry/list", last_sent());
   reply(true, AREAS);
   TEST_ASSERT_TRUE(homeassistant_cache_is_live());
   reply(true, LAMP_IN("den"));
   reply(true, "[]");
   TEST_ASSERT_TRUE(homeassistant_cache_is_live());
   TEST_ASSERT_EQUAL_STRING("get_states", last_sent());
   reply(true, LAMP_STATE("on"));
   TEST_ASSERT_TRUE(homeassistant_cache_is_live());

   ha_entity_t e;
   lamp(&e);
   TEST_ASSERT_EQUAL_STRING("Den", e.area_name);
}

/* Several changes in the debounce make one reseed; one during that reseed
 * makes exactly one more. */
static void test_registry_burst_coalesces(void) {
   handshake();
   event("device_registry_updated", "{\"action\":\"create\",\"device_id\":\"d1\"}");
   tick(300);
   event("entity_registry_updated", "{\"action\":\"create\",\"entity_id\":\"light.lamp\"}");
   tick(300);
   event("entity_registry_updated", "{\"action\":\"update\",\"entity_id\":\"light.lamp\"}");
   tick(999);
   TEST_ASSERT_EQUAL_INT(0, count_sent("config/area_registry/list") - 1);
   tick(1);
   TEST_ASSERT_EQUAL_INT(1, count_sent("config/area_registry/list") - 1);

   reply(true, AREAS);
   event("area_registry_updated", "{\"action\":\"update\",\"area_id\":\"den\"}");
   tick(1000); /* past its debounce, but this reseed is still running */
   TEST_ASSERT_EQUAL_INT(1, count_sent("config/area_registry/list") - 1);
   TEST_ASSERT_EQUAL_STRING("config/entity_registry/list", last_sent());
   reply(true, LAMP_IN("den"));
   reply(true, "[]");
   reply(true, LAMP_STATE("on"));
   tick(1000);
   TEST_ASSERT_EQUAL_INT(2, count_sent("config/area_registry/list") - 1);
   answer_registries_and_seed(LAMP_IN("den"), LAMP_STATE("on"));
   tick(5000);
   TEST_ASSERT_EQUAL_INT(2, count_sent("config/area_registry/list") - 1);
   TEST_ASSERT_TRUE(homeassistant_cache_is_live());
}

/* A state change during a reseed lands on top of the new seed. */
static void test_state_change_during_reseed_kept(void) {
   handshake();
   start_reseed();
   lamp_changed("off");
   answer_registries_and_seed(LAMP_IN("office"), LAMP_STATE("on"));
   tick(0);
   ha_entity_t e;
   lamp(&e);
   TEST_ASSERT_EQUAL_STRING("off", e.state);
}

/* A refused registry-event subscription still completes a live handshake, and
 * the other registry events still reseed. */
static void test_registry_subscription_refused(void) {
   subscribe_all("entity_registry_updated");
   answer_registries_and_seed(LAMP_IN("office"), LAMP_STATE("on"));
   TEST_ASSERT_TRUE(homeassistant_cache_is_live());
   int before = count_sent("config/area_registry/list");
   event("area_registry_updated", "{\"action\":\"update\",\"area_id\":\"office\"}");
   tick(1000);
   TEST_ASSERT_EQUAL_INT(before + 1, count_sent("config/area_registry/list"));
}

/* Without the state_changed subscription the cache can't be trusted. */
static void test_state_subscription_refused(void) {
   subscribe_all("state_changed");
   answer_registries_and_seed(LAMP_IN("office"), LAMP_STATE("on"));
   TEST_ASSERT_FALSE(homeassistant_cache_is_live());
   /* Still connected: a state the seed carried is in the cache. */
   ha_entity_t e;
   lamp(&e);
   TEST_ASSERT_EQUAL_STRING("on", e.state);
}

/* A reseed whose registry list is refused leaves the cache not live. */
static void test_failed_reseed_registry(void) {
   handshake();
   start_reseed();
   reply(false, NULL);
   reply(true, LAMP_IN("office"));
   reply(true, "[]");
   reply(true, LAMP_STATE("on"));
   TEST_ASSERT_FALSE(homeassistant_cache_is_live());
}

/* A reseed whose seed is unusable leaves the cache not live. */
static void test_failed_reseed_seed(void) {
   handshake();
   start_reseed();
   reply(true, AREAS);
   reply(true, LAMP_IN("office"));
   reply(true, "[]");
   reply(false, NULL);
   TEST_ASSERT_FALSE(homeassistant_cache_is_live());
}

/* A disconnect mid-reseed clears live; the next connection starts clean. */
static void test_disconnect_during_reseed(void) {
   handshake();
   start_reseed();
   reply(true, AREAS); /* the area list is now held for the join */
   event("device_registry_updated", "{\"action\":\"create\",\"device_id\":\"d1\"}");
   ha_ws_callback(FAKE_WSI, LWS_CALLBACK_CLIENT_CLOSED, NULL, NULL, 0);
   TEST_ASSERT_FALSE(homeassistant_cache_is_live());

   ha_ws_reset_connection();
   s_sent_count = 0;
   ha_ws_callback(FAKE_WSI, LWS_CALLBACK_CLIENT_ESTABLISHED, NULL, NULL, 0);
   handshake();
   TEST_ASSERT_TRUE(homeassistant_cache_is_live());
   TEST_ASSERT_EQUAL_INT(9, s_sent_count);
   /* Ids start again with the connection: auth_ok resets them. */
   TEST_ASSERT_EQUAL_INT64(8, s_last_cmd_id);
   ha_entity_t e;
   lamp(&e);
   TEST_ASSERT_EQUAL_STRING("Office", e.area_name);
   /* The old connection's pending reseed went with it. */
   tick(2000);
   TEST_ASSERT_EQUAL_INT(9, s_sent_count);
}

/* A rejected token: not live, and the connection is to be retried. */
static void test_auth_invalid(void) {
   receive("{\"type\":\"auth_required\"}");
   receive("{\"type\":\"auth_invalid\"}");
   TEST_ASSERT_FALSE(homeassistant_cache_is_live());
   TEST_ASSERT_TRUE(ha_ws_take_reconnect_request());
   TEST_ASSERT_FALSE(ha_ws_take_reconnect_request());
}

/* Home Assistant down when DAWN starts, up by the time the listener connects:
 * commands are enabled without anyone running the connection test. */
static void test_live_enables_commands_after_a_failed_start(void) {
   tearDown();
   ha_fake_unreachable = 1;
   setUp();
   TEST_ASSERT_FALSE(homeassistant_is_connected());
   ha_fake_unreachable = 0;
   handshake();
   TEST_ASSERT_TRUE(homeassistant_cache_is_live());
   TEST_ASSERT_TRUE(homeassistant_is_connected());
}

/* Still down over REST when the listener goes live: left not connected, and
 * the listener carries on. */
static void test_live_leaves_commands_off_while_rest_fails(void) {
   tearDown();
   ha_fake_unreachable = 1;
   setUp();
   handshake();
   TEST_ASSERT_TRUE(homeassistant_cache_is_live());
   TEST_ASSERT_FALSE(homeassistant_is_connected());
}

int main(void) {
   UNITY_BEGIN();
   RUN_TEST(test_handshake);
   RUN_TEST(test_state_change_while_live);
   RUN_TEST(test_registry_change_moves_room);
   RUN_TEST(test_registry_burst_coalesces);
   RUN_TEST(test_state_change_during_reseed_kept);
   RUN_TEST(test_registry_subscription_refused);
   RUN_TEST(test_state_subscription_refused);
   RUN_TEST(test_failed_reseed_registry);
   RUN_TEST(test_failed_reseed_seed);
   RUN_TEST(test_disconnect_during_reseed);
   RUN_TEST(test_auth_invalid);
   RUN_TEST(test_live_enables_commands_after_a_failed_start);
   RUN_TEST(test_live_leaves_commands_off_while_rest_fails);
   return UNITY_END();
}
