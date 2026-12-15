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
 * The memory export and Replace tests' shared store: a user's memory with
 * every kind of row (seed), written by hand where the store's own writers
 * would hide what is tested, and the comparison of two version 2 files by
 * content (each row a line, its references as what they name, ids left out).
 * Made-up data only.  The tests set fixture_now in setUp.
 */

#ifndef MEMORY_EXPORT_FIXTURE_H
#define MEMORY_EXPORT_FIXTURE_H

#include <json-c/json.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "memory/memory_export.h"
#include "memory/memory_import.h"

/* Text a JSON writer must escape, or pass through whole: a quote, a backslash,
 * a newline, a tab and characters of two and three bytes. */
#define ODD "\"Q\" back\\slash\nnew line\ttab caf\u00e9 \u20ac"

/* The ids a seeded store's tests look at again. */
typedef struct {
   int64_t self, corp, corp_alias, self_alias, pal, unnamed, odd, long_named;
   int64_t gloss_keeper_history;
} seeded_t;

/** "Now" for the seeded rows' times (the test's setUp sets it). */
extern int64_t fixture_now;

/** The lists of a version 2 file, NULL-terminated. */
extern const char *const fixture_lists[];

void exec(const char *sql);
void execf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
int64_t last_id(void);
int64_t entity(int user, const char *name, const char *type, int64_t alias_of, bool self);
int64_t fact(int user, const char *text, float confidence, int64_t subject);
void supersede(int64_t old, int64_t keeper, int kind);
char *long_text(size_t len, const char *tag);

/** @p user's store with every kind of row (see the definition for what). */
seeded_t seed(int user);

/** Another user's rows: never in the first user's export. */
void seed_someone_else(int user);

/** @p user's export as a string (heap). */
char *export_of(int user, memory_export_format_t format);

/** List @p list of @p root as sorted content lines (heap, @p n_out of them). */
char **content_lines(json_object *root, const char *list, size_t *n_out);
void free_lines(char **lines, size_t n);

/** Lines of @p a not in @p b (both sorted), counted; the first printed. */
int missing_from(char **a, size_t na, char **b, size_t nb, const char *what);

/**
 * Two version 2 files hold the same memory, by content (ids aside): no list
 * gains a row, and only @p lost_list (NULL: none) lost @p lost_n.  With
 * @p every_kind, every list of @p first holds rows.
 */
void fixture_assert_same_memory(const char *first,
                                const char *second,
                                const char *lost_list,
                                int lost_n,
                                bool every_kind);

#endif /* MEMORY_EXPORT_FIXTURE_H */
