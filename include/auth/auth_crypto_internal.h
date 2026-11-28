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
 * auth_crypto.c's private constants, for it and its unit test only.  Callers
 * check a password with auth_user_password_matches() or
 * auth_password_matches_nobody() (auth/auth_crypto.h).
 */

#ifndef AUTH_CRYPTO_INTERNAL_H
#define AUTH_CRYPTO_INTERNAL_H

#ifndef AUTH_CRYPTO_INTERNAL_ALLOWED
#error "auth_crypto_internal.h is an internal header - include auth/auth_crypto.h instead"
#endif

/*
 * A well-formed hash, with auth_crypto.h's parameters, of no known password.
 * auth_password_matches_nobody() verifies against it, so the reply takes as
 * long as a real check and doesn't tell which names exist.  libsodium refuses
 * a malformed string without hashing, which would undo that: the salt and hash
 * must be valid unpadded base64 of 16 and 32 bytes.
 */
#ifdef PLATFORM_RPI
#define AUTH_DUMMY_PASSWORD_HASH                           \
   "$argon2id$v=19$m=8192,t=4,p=1$AAAAAAAAAAAAAAAAAAAAAA$" \
   "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA"
#else
#define AUTH_DUMMY_PASSWORD_HASH                            \
   "$argon2id$v=19$m=16384,t=3,p=1$AAAAAAAAAAAAAAAAAAAAAA$" \
   "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA"
#endif

#endif /* AUTH_CRYPTO_INTERNAL_H */
