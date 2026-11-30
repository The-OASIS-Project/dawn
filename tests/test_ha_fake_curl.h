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
 * A fake Home Assistant behind libcurl's easy API (test_ha_fake_curl.c).
 */

#ifndef TEST_HA_FAKE_CURL_H
#define TEST_HA_FAKE_CURL_H

/** The base URL to give homeassistant_init(). */
#define HA_FAKE_BASE "http://ha.test"

/** Requests for /api/states (answered with one light, off). */
extern int ha_fake_states_requests;
/** Requests for /api/services/... (answered with ha_fake_service_code). */
extern int ha_fake_service_requests;
extern long ha_fake_service_code;
/** Nonzero: every request fails to connect, as with Home Assistant down. */
extern int ha_fake_unreachable;

#endif /* TEST_HA_FAKE_CURL_H */
