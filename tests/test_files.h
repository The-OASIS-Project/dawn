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
 * Scratch folder trees for tests: remove one, count the files in one.
 * Include after defining _GNU_SOURCE or _XOPEN_SOURCE 500 (nftw()).
 */

#ifndef TEST_FILES_H
#define TEST_FILES_H

#include <ftw.h>
#include <stdio.h>

/* nftw() callbacks take no user pointer: the count lives here, per test binary */
static int s_test_files_counted;

static inline int test_files_rm_entry(const char *path,
                                      const struct stat *st,
                                      int flag,
                                      struct FTW *ftw) {
   (void)st;
   (void)flag;
   (void)ftw;
   return remove(path);
}

static inline int test_files_count_entry(const char *path,
                                         const struct stat *st,
                                         int flag,
                                         struct FTW *ftw) {
   (void)path;
   (void)st;
   (void)ftw;
   s_test_files_counted += flag == FTW_F;
   return 0;
}

/** Remove @p dir and everything under it (links are removed, not followed) */
static inline void test_rm_tree(const char *dir) {
   nftw(dir, test_files_rm_entry, 16, FTW_DEPTH | FTW_PHYS);
}

/** How many regular files are under @p dir (0 when it doesn't exist) */
static inline int test_count_files(const char *dir) {
   s_test_files_counted = 0;
   nftw(dir, test_files_count_entry, 16, FTW_PHYS);
   return s_test_files_counted;
}

#endif /* TEST_FILES_H */
