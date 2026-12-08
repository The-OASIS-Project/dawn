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
 * The memory store on an in-memory database, shared by test_memory_provenance
 * and test_memory_forget (test_memory_provenance_fixture.c), and the stubbed
 * embedding scan they steer (test_memory_provenance_stub.c).
 */

#ifndef TEST_MEMORY_PROVENANCE_FIXTURE_H
#define TEST_MEMORY_PROVENANCE_FIXTURE_H

#include <stdbool.h>
#include <stdint.h>

/** A single-value query's integer (0 for NULL, -1 if no row). */
int64_t q_int(const char *sql);

/** Run @p sql; fails the test on an error. */
void q_exec(const char *sql);

/* The stubbed embeddings: on when set, and the facts the band scan finds,
 * nearest first, each with its cosine to the queries whose vector starts with
 * its key (0 for a fact stored with a zero vector). */
#define STUB_BAND_MAX 32
extern bool g_stub_embeddings;
extern int64_t g_stub_band_ids[STUB_BAND_MAX];
extern float g_stub_band_scores[STUB_BAND_MAX];
extern float g_stub_band_keys[STUB_BAND_MAX];
extern int g_stub_band_n;

#endif /* TEST_MEMORY_PROVENANCE_FIXTURE_H */
