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
 * Unit tests for auth_db_core.c — authentication database CRUD.
 * Uses an in-memory SQLite database via auth_db_init(":memory:").
 */

#define AUTH_DB_INTERNAL_ALLOWED

#include <fcntl.h>
#include <sqlite3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "auth/auth_db.h"
#include "auth/auth_db_conv_prefix.h"
#include "auth/auth_db_internal.h"
#include "core/tz.h"
#include "core/user_tz.h"
#include "unity.h"
#include "utils/string_utils.h"

/* ============================================================================
 * setUp / tearDown — fresh DB per test
 * ============================================================================ */

void setUp(void) {
   auth_db_init(":memory:");
}

void tearDown(void) {
   auth_db_shutdown();
}

/* ============================================================================
 * Helpers
 * ============================================================================ */

/**
 * @brief Create a user and return the user ID via auth_db_get_user.
 */
static int create_and_get_id(const char *username, const char *hash, bool is_admin) {
   auth_db_create_user(username, hash, is_admin);
   auth_user_t user;
   memset(&user, 0, sizeof(user));
   auth_db_get_user(username, &user);
   return user.id;
}

/**
 * @brief Force a session's expires_at to a past timestamp via raw SQL.
 *
 * Needed because auth_db_create_session always computes expiry from now().
 */
static void force_session_expiry(const char *token, time_t expires_at) {
   const char *sql = "UPDATE sessions SET expires_at = ? WHERE token = ?";
   sqlite3_stmt *stmt = NULL;
   sqlite3_prepare_v2(s_db.db, sql, -1, &stmt, NULL);
   sqlite3_bind_int64(stmt, 1, (int64_t)expires_at);
   sqlite3_bind_text(stmt, 2, token, -1, SQLITE_STATIC);
   sqlite3_step(stmt);
   sqlite3_finalize(stmt);
}

/* ============================================================================
 * Lifecycle Tests
 * ============================================================================ */

static void test_init_returns_success(void) {
   /* setUp already called auth_db_init; verify it's ready */
   TEST_ASSERT_TRUE(auth_db_is_ready());
}

static void test_shutdown_and_reinit(void) {
   auth_db_shutdown();
   TEST_ASSERT_FALSE(auth_db_is_ready());

   int rc = auth_db_init(":memory:");
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, rc);
   TEST_ASSERT_TRUE(auth_db_is_ready());
}

/* The root page of @p index, 0 when it doesn't exist. */
static int index_root(const char *index) {
   sqlite3_stmt *st = NULL;
   int root = 0;
   TEST_ASSERT_EQUAL_INT(SQLITE_OK, sqlite3_prepare_v2(s_db.db,
                                                       "SELECT rootpage FROM sqlite_master WHERE "
                                                       "type = 'index' AND name = ?",
                                                       -1, &st, NULL));
   sqlite3_bind_text(st, 1, index, -1, SQLITE_STATIC);
   if (sqlite3_step(st) == SQLITE_ROW) {
      root = sqlite3_column_int(st, 0);
   }
   sqlite3_finalize(st);
   return root;
}

/* The foreign key's index is made on every start, an upgraded database's too. */
static void test_facts_subject_fk_index_made_on_every_start(void) {
   char dir[] = "/tmp/dawn-authdb-XXXXXX";
   TEST_ASSERT_NOT_NULL(mkdtemp(dir));
   char path[64];
   snprintf(path, sizeof(path), "%s/auth.db", dir);
   auth_db_shutdown();
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_init(path));
   TEST_ASSERT_NOT_EQUAL_INT(0, index_root("idx_memory_facts_subject_fk"));
   TEST_ASSERT_EQUAL_INT(SQLITE_OK, sqlite3_exec(s_db.db, "DROP INDEX idx_memory_facts_subject_fk",
                                                 NULL, NULL, NULL));
   auth_db_shutdown();
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_init(path));
   TEST_ASSERT_NOT_EQUAL_INT(0, index_root("idx_memory_facts_subject_fk"));
   auth_db_shutdown();
   static const char *const suffixes[] = { "", "-wal", "-shm" };
   for (size_t i = 0; i < sizeof(suffixes) / sizeof(suffixes[0]); i++) {
      char f[80];
      snprintf(f, sizeof(f), "%s%s", path, suffixes[i]);
      unlink(f);
   }
   rmdir(dir);
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_init(":memory:"));
}

/* Whether an entity delete's program (EXPLAIN lists the foreign key's
 * sub-programs too, each numbering its cursors from 0) reads @p index by a
 * seek: a cursor opened for reading on its root page, then a Seek* on that
 * cursor.  A scan opens it and rewinds instead. */
static bool entity_delete_seeks(const char *index) {
   const int root = index_root(index);
   TEST_ASSERT_NOT_EQUAL_INT(0, root);
   sqlite3_stmt *st = NULL;
   TEST_ASSERT_EQUAL_INT(
       SQLITE_OK, sqlite3_prepare_v2(s_db.db, "EXPLAIN DELETE FROM memory_entities WHERE id = 1",
                                     -1, &st, NULL));
   bool on_index[64] = { false };
   bool seeks = false;
   while (sqlite3_step(st) == SQLITE_ROW) {
      const int addr = sqlite3_column_int(st, 0);
      const char *op = (const char *)sqlite3_column_text(st, 1);
      const int p1 = sqlite3_column_int(st, 2);
      if (addr == 0) {
         memset(on_index, 0, sizeof(on_index)); /* a new program's cursors */
      }
      if (!op || p1 < 0 || p1 >= (int)(sizeof(on_index) / sizeof(on_index[0]))) {
         continue;
      }
      if (strcmp(op, "OpenRead") == 0) {
         on_index[p1] = sqlite3_column_int(st, 3) == root;
      } else if (strncmp(op, "Seek", 4) == 0 && on_index[p1]) {
         seeks = true;
      }
   }
   sqlite3_finalize(st);
   return seeks;
}

/* An entity delete finds the facts naming it (the foreign key's SET NULL)
 * by seeking the foreign key's index, not by scanning every user's facts;
 * without that index, the (user_id, subject_entity_id) one is only scanned. */
static void test_entity_delete_finds_its_facts_by_index(void) {
   TEST_ASSERT_TRUE(entity_delete_seeks("idx_memory_facts_subject_fk"));
   TEST_ASSERT_EQUAL_INT(SQLITE_OK, sqlite3_exec(s_db.db, "DROP INDEX idx_memory_facts_subject_fk",
                                                 NULL, NULL, NULL));
   TEST_ASSERT_FALSE(entity_delete_seeks("idx_memory_facts_subject"));
}

/* ============================================================================
 * User Tests
 * ============================================================================ */

static void test_create_user(void) {
   int rc = auth_db_create_user("alice", "hash_alice", true);
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, rc);

   int count = 0;
   rc = auth_db_user_count(&count);
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, rc);
   /* One user we created plus the initial user count may vary;
    * just verify at least one user exists */
   TEST_ASSERT_TRUE(count >= 1);
}

static void test_get_user_by_name(void) {
   auth_db_create_user("bob", "hash_bob", false);

   auth_user_t user;
   memset(&user, 0, sizeof(user));
   int rc = auth_db_get_user("bob", &user);
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, rc);
   TEST_ASSERT_EQUAL_STRING("bob", user.username);
   TEST_ASSERT_EQUAL_STRING("hash_bob", user.password_hash);
   TEST_ASSERT_FALSE(user.is_admin);
   TEST_ASSERT_TRUE(user.id > 0);
}

static void test_get_user_not_found(void) {
   int rc = auth_db_get_user("nonexistent", NULL);
   TEST_ASSERT_EQUAL_INT(AUTH_DB_NOT_FOUND, rc);
}

static void test_create_duplicate_user(void) {
   auth_db_create_user("carol", "hash1", false);
   int rc = auth_db_create_user("carol", "hash2", false);
   TEST_ASSERT_EQUAL_INT(AUTH_DB_DUPLICATE, rc);
}

static void test_delete_user(void) {
   /* Need two admins so we can delete one (last-admin protection) */
   auth_db_create_user("admin1", "hash1", true);
   auth_db_create_user("admin2", "hash2", true);

   int rc = auth_db_delete_user("admin1");
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, rc);

   rc = auth_db_get_user("admin1", NULL);
   TEST_ASSERT_EQUAL_INT(AUTH_DB_NOT_FOUND, rc);
}

static void test_delete_last_admin_fails(void) {
   auth_db_create_user("sole_admin", "hash", true);

   int rc = auth_db_delete_user("sole_admin");
   TEST_ASSERT_EQUAL_INT(AUTH_DB_LAST_ADMIN, rc);

   /* User should still exist */
   rc = auth_db_get_user("sole_admin", NULL);
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, rc);
}

static void test_verify_password(void) {
   auth_db_create_user("dave", "correct_hash", false);

   auth_user_t user;
   memset(&user, 0, sizeof(user));
   int rc = auth_db_get_user("dave", &user);
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, rc);
   TEST_ASSERT_EQUAL_STRING("correct_hash", user.password_hash);
}

static void test_verify_wrong_password(void) {
   auth_db_create_user("eve", "real_hash", false);

   auth_user_t user;
   memset(&user, 0, sizeof(user));
   auth_db_get_user("eve", &user);
   TEST_ASSERT_NOT_EQUAL(0, strcmp(user.password_hash, "wrong_hash"));
}

static void test_update_password(void) {
   auth_db_create_user("frank", "old_hash", false);

   int rc = auth_db_update_password("frank", "new_hash", NULL);
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, rc);

   auth_user_t user;
   memset(&user, 0, sizeof(user));
   auth_db_get_user("frank", &user);
   TEST_ASSERT_EQUAL_STRING("new_hash", user.password_hash);
}

/* A password change ends the account's logins: all of them, or all but the
 * one it was made from. */
static void test_update_password_ends_logins(void) {
   int user_id = create_and_get_id("pw_logins", "old_hash", false);
   auth_db_create_session(user_id, "pwtok_keep_0123456789", NULL, NULL);
   auth_db_create_session(user_id, "pwtok_other_0123456789", NULL, NULL);
   auth_session_t session;

   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS,
                         auth_db_update_password("pw_logins", "new_hash", "pwtok_keep_0123456789"));
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_get_session("pwtok_keep_0123456789", &session));
   TEST_ASSERT_EQUAL_INT(AUTH_DB_NOT_FOUND,
                         auth_db_get_session("pwtok_other_0123456789", &session));

   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_update_password("pw_logins", "newer_hash", NULL));
   TEST_ASSERT_EQUAL_INT(AUTH_DB_NOT_FOUND, auth_db_get_session("pwtok_keep_0123456789", &session));
}

static void test_validate_username(void) {
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_validate_username("alice"));
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_validate_username("user_1"));
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_validate_username("_underscore"));
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_validate_username("a.b-c"));
   TEST_ASSERT_EQUAL_INT(AUTH_DB_INVALID, auth_db_validate_username(""));
   TEST_ASSERT_EQUAL_INT(AUTH_DB_INVALID, auth_db_validate_username(NULL));
   TEST_ASSERT_EQUAL_INT(AUTH_DB_INVALID, auth_db_validate_username("1startsdigit"));
   TEST_ASSERT_EQUAL_INT(AUTH_DB_INVALID, auth_db_validate_username("has space"));
}

/* ============================================================================
 * Session Tests
 * ============================================================================ */

static void test_create_session(void) {
   int user_id = create_and_get_id("sess_user", "hash", false);

   int rc = auth_db_create_session(user_id, "token_abc_1234567890", "127.0.0.1", "TestAgent");
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, rc);
}

static void test_get_session(void) {
   int user_id = create_and_get_id("sess_user2", "hash", false);
   auth_db_create_session(user_id, "token_xyz_1234567890", "10.0.0.1", "Mozilla");

   auth_session_t session;
   memset(&session, 0, sizeof(session));
   int rc = auth_db_get_session("token_xyz_1234567890", &session);
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, rc);
   TEST_ASSERT_EQUAL_INT(user_id, session.user_id);
   TEST_ASSERT_EQUAL_STRING("sess_user2", session.username);
}

static void test_delete_session(void) {
   int user_id = create_and_get_id("sess_del", "hash", false);
   auth_db_create_session(user_id, "token_del_1234567890", NULL, NULL);

   int rc = auth_db_delete_session("token_del_1234567890");
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, rc);

   auth_session_t session;
   memset(&session, 0, sizeof(session));
   rc = auth_db_get_session("token_del_1234567890", &session);
   TEST_ASSERT_EQUAL_INT(AUTH_DB_NOT_FOUND, rc);
}

static void test_expired_session(void) {
   int user_id = create_and_get_id("sess_exp", "hash", false);
   auth_db_create_session(user_id, "token_exp_1234567890", NULL, NULL);

   /* Force the session to have already expired */
   force_session_expiry("token_exp_1234567890", time(NULL) - 3600);

   auth_session_t session;
   memset(&session, 0, sizeof(session));
   int rc = auth_db_get_session("token_exp_1234567890", &session);
   TEST_ASSERT_EQUAL_INT(AUTH_DB_NOT_FOUND, rc);
}

/* A new login lasts the idle time; use moves it on at most once a step and
 * never past the cap; renew never moves an expiry back and reports a login
 * that ended */
static void test_session_idle_expiry(void) {
   int user_id = create_and_get_id("sess_idle", "hash", false);
   time_t before = time(NULL);
   auth_db_create_session(user_id, "token_idle_1234567890", NULL, NULL);
   auth_session_t session;
   memset(&session, 0, sizeof(session));
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_get_session("token_idle_1234567890", &session));
   TEST_ASSERT_TRUE(session.expires_at >= before + AUTH_SESSION_IDLE_SEC);
   TEST_ASSERT_TRUE(session.expires_at <= time(NULL) + AUTH_SESSION_IDLE_SEC);

   /* The rule: a fresh login used at once gains less than a step */
   time_t t0 = 1000000;
   TEST_ASSERT_EQUAL_INT64(0, auth_session_renewed_expiry(t0, t0 + AUTH_SESSION_IDLE_SEC, t0 + 60));
   time_t later = t0 + AUTH_SESSION_RENEW_STEP_SEC;
   TEST_ASSERT_EQUAL_INT64((int64_t)(later + AUTH_SESSION_IDLE_SEC),
                           (int64_t)auth_session_renewed_expiry(t0, t0 + AUTH_SESSION_IDLE_SEC,
                                                                later));
   /* Near the cap: held to it, then nothing more */
   time_t cap = t0 + AUTH_SESSION_ABSOLUTE_CAP_SEC;
   TEST_ASSERT_EQUAL_INT64((int64_t)cap, (int64_t)auth_session_renewed_expiry(
                                             t0, cap - 2 * AUTH_SESSION_RENEW_STEP_SEC, cap - 60));
   TEST_ASSERT_EQUAL_INT64(0, auth_session_renewed_expiry(t0, cap, cap - 60));

   /* renew: forward works, back is ignored */
   time_t ahead = session.expires_at + AUTH_SESSION_RENEW_STEP_SEC;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_renew_session("token_idle_1234567890", ahead));
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS,
                         auth_db_renew_session("token_idle_1234567890", ahead - 3600));
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_get_session("token_idle_1234567890", &session));
   TEST_ASSERT_EQUAL_INT64((int64_t)ahead, (int64_t)session.expires_at);

   /* An ended login isn't brought back */
   force_session_expiry("token_idle_1234567890", time(NULL) - 60);
   TEST_ASSERT_EQUAL_INT(AUTH_DB_NOT_FOUND,
                         auth_db_renew_session("token_idle_1234567890", time(NULL) + 3600));
   TEST_ASSERT_EQUAL_INT(AUTH_DB_NOT_FOUND,
                         auth_db_renew_session("token_none_1234567890", time(NULL) + 3600));
}

/* A login's public prefix: found while unexpired, not after expiry or
 * deletion, and a short prefix is refused (never "any login"). */
static void test_session_prefix_exists(void) {
   int user_id = create_and_get_id("sess_prefix", "hash", false);
   auth_db_create_session(user_id, "prefixA_0123456789abcdef", NULL, NULL);
   auth_db_create_session(user_id, "prefixB_0123456789abcdef", NULL, NULL);

   bool exists = false;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS,
                         auth_db_session_prefix_exists("prefixA_01234567", &exists));
   TEST_ASSERT_TRUE(exists);
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS,
                         auth_db_session_prefix_exists("prefixC_01234567", &exists));
   TEST_ASSERT_FALSE(exists);

   force_session_expiry("prefixA_0123456789abcdef", time(NULL) - 60);
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS,
                         auth_db_session_prefix_exists("prefixA_01234567", &exists));
   TEST_ASSERT_FALSE(exists);

   auth_db_delete_session("prefixB_0123456789abcdef");
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS,
                         auth_db_session_prefix_exists("prefixB_01234567", &exists));
   TEST_ASSERT_FALSE(exists);

   TEST_ASSERT_EQUAL_INT(AUTH_DB_INVALID, auth_db_session_prefix_exists("short", &exists));
   TEST_ASSERT_EQUAL_INT(AUTH_DB_INVALID, auth_db_session_prefix_exists("", &exists));
}

/* A 16-character prefix (what `dawn-admin session list` prints) revokes that
 * login alone; a prefix two logins share revokes neither. */
static void test_delete_session_by_prefix(void) {
   int user_id = create_and_get_id("sess_byprefix", "hash", false);
   auth_db_create_session(user_id, "revokeA_01234567_tail_one", NULL, NULL);
   auth_db_create_session(user_id, "revokeB_01234567_tail_one", NULL, NULL);
   auth_db_create_session(user_id, "sharedP_01234567_tail_one", NULL, NULL);
   auth_db_create_session(user_id, "sharedP_01234567_tail_two", NULL, NULL);

   auth_session_t session;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_delete_session_by_prefix("revokeA_01234567"));
   TEST_ASSERT_EQUAL_INT(AUTH_DB_NOT_FOUND,
                         auth_db_get_session("revokeA_01234567_tail_one", &session));
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS,
                         auth_db_get_session("revokeB_01234567_tail_one", &session));
   TEST_ASSERT_EQUAL_INT(AUTH_DB_NOT_FOUND, auth_db_delete_session_by_prefix("revokeA_01234567"));

   TEST_ASSERT_EQUAL_INT(AUTH_DB_DUPLICATE, auth_db_delete_session_by_prefix("sharedP_01234567"));
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS,
                         auth_db_get_session("sharedP_01234567_tail_one", &session));
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS,
                         auth_db_get_session("sharedP_01234567_tail_two", &session));

   /* The old 8-character form is refused outright, never matched loosely. */
   TEST_ASSERT_EQUAL_INT(AUTH_DB_INVALID, auth_db_delete_session_by_prefix("revokeB_"));
}

static void test_delete_user_sessions(void) {
   int user_id = create_and_get_id("multi_sess", "hash", false);
   auth_db_create_session(user_id, "token_ms1_1234567890", NULL, NULL);
   auth_db_create_session(user_id, "token_ms2_1234567890", NULL, NULL);

   int deleted = 0;
   int rc = auth_db_delete_user_sessions(user_id, &deleted);
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, rc);
   TEST_ASSERT_EQUAL_INT(2, deleted);

   auth_session_t session;
   memset(&session, 0, sizeof(session));
   TEST_ASSERT_EQUAL_INT(AUTH_DB_NOT_FOUND, auth_db_get_session("token_ms1_1234567890", &session));
   TEST_ASSERT_EQUAL_INT(AUTH_DB_NOT_FOUND, auth_db_get_session("token_ms2_1234567890", &session));
}

/* ============================================================================
 * Conversation Tests
 * ============================================================================ */

static void test_create_conversation(void) {
   int user_id = create_and_get_id("conv_user", "hash", false);

   int64_t conv_id = 0;
   int rc = conv_db_create(user_id, "Test Chat", &conv_id);
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, rc);
   TEST_ASSERT_TRUE(conv_id > 0);
}

/* A conversation private before its first message is created private; the
 * plain creates stay public. */
static void test_create_conversation_private(void) {
   int user_id = create_and_get_id("conv_private", "hash", false);
   int64_t priv = 0, pub = 0;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_create_ex(user_id, NULL, NULL, true, &priv));
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_create_with_origin(user_id, NULL, "voice", &pub));
   bool is_private = false;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_is_private(priv, user_id, &is_private));
   TEST_ASSERT_TRUE(is_private);
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_is_private(pub, user_id, &is_private));
   TEST_ASSERT_FALSE(is_private);
}

/* Rows stored on the default follow it from now on, once; others keep theirs. */
static void test_unpin_default_llm_rows(void) {
   int user_id = create_and_get_id("unpin_user", "hash", false);
   int64_t on_default = 0, other = 0, local = 0;
   conv_db_create(user_id, "a", &on_default);
   conv_db_create(user_id, "b", &other);
   conv_db_create(user_id, "c", &local);
   conv_db_update_llm_settings(on_default, user_id, "cloud", "claude", "claude-x", "", "enabled",
                               "low");
   conv_db_update_llm_settings(other, user_id, "cloud", "openai", "gpt-5", "", "", "");
   conv_db_update_llm_settings(local, user_id, "local", "none", "qwen", "", "", "");
   int64_t channel = 0;
   conv_db_create_with_origin(user_id, "d", "messaging:telegram", &channel);
   conv_db_update_llm_settings(channel, user_id, "cloud", "claude", "claude-x", "", "", "");

   int changed = -1;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS,
                         conv_db_unpin_default_llm("cloud", "claude", "claude-x", &changed));
   TEST_ASSERT_EQUAL_INT(1, changed);
   conversation_t c;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_get(on_default, user_id, &c));
   TEST_ASSERT_EQUAL_STRING("", c.llm_type);
   TEST_ASSERT_EQUAL_STRING("", c.model);
   TEST_ASSERT_EQUAL_STRING("enabled", c.thinking_mode); /* reasoning kept */
   conv_free(&c);
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_get(other, user_id, &c));
   TEST_ASSERT_EQUAL_STRING("openai", c.cloud_provider);
   conv_free(&c);
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_get(channel, user_id, &c));
   TEST_ASSERT_EQUAL_STRING("claude", c.cloud_provider); /* a channel's pick stays */
   conv_free(&c);

   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_get(local, user_id, &c));
   TEST_ASSERT_EQUAL_STRING("local", c.llm_type); /* a local row stays local */
   conv_free(&c);

   /* Once only: a later default doesn't unpin anything. */
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_unpin_default_llm("local", "none", "", &changed));
   TEST_ASSERT_EQUAL_INT(0, changed);
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_get(local, user_id, &c));
   TEST_ASSERT_EQUAL_STRING("local", c.llm_type);
   conv_free(&c);
}

static void test_get_conversation(void) {
   int user_id = create_and_get_id("conv_get", "hash", false);

   int64_t conv_id = 0;
   conv_db_create(user_id, "My Conversation", &conv_id);

   conversation_t conv;
   memset(&conv, 0, sizeof(conv));
   int rc = conv_db_get(conv_id, user_id, &conv);
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, rc);
   TEST_ASSERT_EQUAL_STRING("My Conversation", conv.title);
   TEST_ASSERT_EQUAL_INT(user_id, conv.user_id);
   conv_free(&conv);
}

static void test_delete_conversation(void) {
   int user_id = create_and_get_id("conv_del", "hash", false);

   int64_t conv_id = 0;
   conv_db_create(user_id, "Deletable", &conv_id);

   int rc = conv_db_delete(conv_id, user_id);
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, rc);

   conversation_t conv;
   memset(&conv, 0, sizeof(conv));
   rc = conv_db_get(conv_id, user_id, &conv);
   TEST_ASSERT_EQUAL_INT(AUTH_DB_NOT_FOUND, rc);
   conv_free(&conv);
}

static int64_t insert_fact(int user_id, int64_t source_conv) {
   sqlite3_stmt *st = NULL;
   sqlite3_prepare_v2(s_db.db,
                      "INSERT INTO memory_facts (user_id, fact_text, source_conversation_id, "
                      "origin_unsourced) VALUES (?, 'f', ?, 0)",
                      -1, &st, NULL);
   sqlite3_bind_int(st, 1, user_id);
   sqlite3_bind_int64(st, 2, source_conv);
   TEST_ASSERT_EQUAL_INT(SQLITE_DONE, sqlite3_step(st));
   sqlite3_finalize(st);
   return sqlite3_last_insert_rowid(s_db.db);
}

static void add_fact_source(int64_t fact_id, int64_t conv_id) {
   sqlite3_stmt *st = NULL;
   sqlite3_prepare_v2(s_db.db,
                      "INSERT INTO memory_fact_sources (fact_id, conversation_id) VALUES (?, ?)",
                      -1, &st, NULL);
   sqlite3_bind_int64(st, 1, fact_id);
   sqlite3_bind_int64(st, 2, conv_id);
   TEST_ASSERT_EQUAL_INT(SQLITE_DONE, sqlite3_step(st));
   sqlite3_finalize(st);
}

static void fact_source(int64_t fact_id, int64_t *conv_out, int *unsourced_out) {
   sqlite3_stmt *st = NULL;
   sqlite3_prepare_v2(s_db.db,
                      "SELECT source_conversation_id, origin_unsourced FROM memory_facts "
                      "WHERE id = ?",
                      -1, &st, NULL);
   sqlite3_bind_int64(st, 1, fact_id);
   TEST_ASSERT_EQUAL_INT(SQLITE_ROW, sqlite3_step(st));
   *conv_out = sqlite3_column_type(st, 0) == SQLITE_NULL ? 0 : sqlite3_column_int64(st, 0);
   *unsourced_out = sqlite3_column_int(st, 1);
   sqlite3_finalize(st);
}

/* On the fresh-install schema (source_conversation_id references conversations
 * ON DELETE SET NULL), a delete still keeps the memories it taught: one also
 * taught elsewhere points there, one taught only here is marked as learned
 * outside any conversation. */
static void test_delete_conversation_keeps_its_memories(void) {
   int user_id = create_and_get_id("conv_mem", "hash", false);
   int64_t a = 0, b = 0;
   conv_db_create(user_id, "A", &a);
   conv_db_create(user_id, "B", &b);
   const int64_t shared = insert_fact(user_id, a);
   add_fact_source(shared, a);
   add_fact_source(shared, b);
   const int64_t only_a = insert_fact(user_id, a);
   add_fact_source(only_a, a);

   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_delete(a, user_id));

   int64_t conv = 0;
   int unsourced = -1;
   fact_source(shared, &conv, &unsourced);
   TEST_ASSERT_EQUAL_INT64(b, conv);
   TEST_ASSERT_EQUAL_INT(0, unsourced);
   fact_source(only_a, &conv, &unsourced);
   TEST_ASSERT_EQUAL_INT64(0, conv);
   TEST_ASSERT_EQUAL_INT(1, unsourced);
}

static void test_conversation_user_isolation(void) {
   int user1 = create_and_get_id("iso_user1", "hash1", false);
   int user2 = create_and_get_id("iso_user2", "hash2", false);

   int64_t conv_id = 0;
   conv_db_create(user1, "User1 Private", &conv_id);

   /* user2 should not be able to delete user1's conversation */
   int rc = conv_db_delete(conv_id, user2);
   TEST_ASSERT_EQUAL_INT(AUTH_DB_NOT_FOUND, rc);

   /* user2 should not be able to read user1's conversation */
   conversation_t conv;
   memset(&conv, 0, sizeof(conv));
   rc = conv_db_get(conv_id, user2, &conv);
   TEST_ASSERT_EQUAL_INT(AUTH_DB_FORBIDDEN, rc);
   conv_free(&conv);

   /* user1 can still access their own conversation */
   memset(&conv, 0, sizeof(conv));
   rc = conv_db_get(conv_id, user1, &conv);
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, rc);
   TEST_ASSERT_EQUAL_STRING("User1 Private", conv.title);
   conv_free(&conv);
}

/* Memory extraction verifies, from the message rows themselves, which
 * conversation(s) it is about to extract; this is the resolver it relies on. */
static void test_messages_ownership(void) {
   int user_id = create_and_get_id("own_user", "hash", false);
   int other_id = create_and_get_id("own_other", "hash", false);

   int64_t pub = 0, priv = 0, foreign = 0;
   conv_db_create(user_id, "Public", &pub);
   conv_db_create(user_id, "Private", &priv);
   conv_db_create(other_id, "Someone else's", &foreign);
   conv_db_set_private(priv, user_id, true, NULL);

   int64_t p1 = 0, p2 = 0, x1 = 0, f1 = 0;
   conv_db_add_message_ex(pub, user_id, "user", "hello", &p1);
   conv_db_add_message_ex(pub, user_id, "assistant", "hi", &p2);
   conv_db_add_message_ex(priv, user_id, "user", "secret", &x1);
   conv_db_add_message_ex(foreign, other_id, "user", "theirs", &f1);

   char ids[128];
   conv_msg_ownership_t own;

   /* Rows from one public conversation resolve to it */
   snprintf(ids, sizeof(ids), "[%lld,%lld]", (long long)p1, (long long)p2);
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_messages_ownership(user_id, ids, &own));
   TEST_ASSERT_EQUAL_INT(2, own.matched);
   TEST_ASSERT_EQUAL_INT(1, own.distinct_convs);
   TEST_ASSERT_EQUAL_INT64(pub, own.conv_id);
   TEST_ASSERT_FALSE(own.any_private);
   TEST_ASSERT_FALSE(own.any_job);

   /* Mixing in a private row is visible as both private and multi-conversation */
   snprintf(ids, sizeof(ids), "[%lld,%lld]", (long long)p1, (long long)x1);
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_messages_ownership(user_id, ids, &own));
   TEST_ASSERT_EQUAL_INT(2, own.distinct_convs);
   TEST_ASSERT_EQUAL_INT64(0, own.conv_id);
   TEST_ASSERT_TRUE(own.any_private);

   /* Another user's row and a nonexistent id are not counted as matched */
   snprintf(ids, sizeof(ids), "[%lld,%lld,999999]", (long long)p1, (long long)f1);
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_messages_ownership(user_id, ids, &own));
   TEST_ASSERT_EQUAL_INT(1, own.matched);
}

/* A continuation carries its parent's compaction summary, so a private
 * parent must yield a private continuation. */
static void test_continuation_inherits_private(void) {
   int user_id = create_and_get_id("cont_user", "hash", false);

   int64_t parent = 0, child = 0, pub_parent = 0, pub_child = 0;
   conv_db_create(user_id, "Private parent", &parent);
   conv_db_set_private(parent, user_id, true, NULL);
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS,
                         conv_db_create_continuation(user_id, parent, "summary", &child));
   bool is_private = false;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_is_private(child, user_id, &is_private));
   TEST_ASSERT_TRUE(is_private);

   conv_db_create(user_id, "Public parent", &pub_parent);
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS,
                         conv_db_create_continuation(user_id, pub_parent, "summary", &pub_child));
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_is_private(pub_child, user_id, &is_private));
   TEST_ASSERT_FALSE(is_private);
}

/* Going private later reaches every continuation (their context opens with a
 * summary of the parent); going public changes only the one conversation. */
static void test_set_private_cascades_to_continuations(void) {
   int user_id = create_and_get_id("cascade_user", "hash", false);
   int other = create_and_get_id("cascade_other", "hash", false);

   int64_t root = 0, child = 0, grandchild = 0, unrelated = 0;
   conv_db_create(user_id, "Root", &root);
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS,
                         conv_db_create_continuation(user_id, root, "summary", &child));
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS,
                         conv_db_create_continuation(user_id, child, "summary", &grandchild));
   conv_db_create(user_id, "Unrelated", &unrelated);
   int64_t job = 0; /* a job (or research run) the root spawned while public */
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_create_job(user_id, "Job", root, "detached",
                                                             "notify", NULL, 1, NULL, &job));

   int64_t chain[CONV_CHAIN_MAX];
   int n = 0;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS,
                         conv_db_continuation_chain(root, user_id, chain, CONV_CHAIN_MAX, &n));
   TEST_ASSERT_EQUAL_INT(3, n);
   TEST_ASSERT_EQUAL_INT64(root, chain[0]);
   /* Another user sees none of it. */
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS,
                         conv_db_continuation_chain(root, other, chain, CONV_CHAIN_MAX, &n));
   TEST_ASSERT_EQUAL_INT(0, n);

   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_set_private(root, user_id, true, NULL));
   bool p = false;
   conv_db_is_private(child, user_id, &p);
   TEST_ASSERT_TRUE(p);
   conv_db_is_private(grandchild, user_id, &p);
   TEST_ASSERT_TRUE(p);
   conv_db_is_private(job, user_id, &p);
   TEST_ASSERT_TRUE(p);
   conv_db_is_private(unrelated, user_id, &p);
   TEST_ASSERT_FALSE(p);

   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_set_private(root, user_id, false, NULL));
   conv_db_is_private(root, user_id, &p);
   TEST_ASSERT_FALSE(p);
   conv_db_is_private(child, user_id, &p);
   TEST_ASSERT_TRUE(p);

   /* Not the owner: nothing changes. */
   TEST_ASSERT_EQUAL_INT(AUTH_DB_NOT_FOUND, conv_db_set_private(unrelated, other, true, NULL));
   conv_db_is_private(unrelated, user_id, &p);
   TEST_ASSERT_FALSE(p);
}

static void test_conversation_add_message(void) {
   int user_id = create_and_get_id("msg_user", "hash", false);

   int64_t conv_id = 0;
   conv_db_create(user_id, "Chat with messages", &conv_id);

   int rc = conv_db_add_message(conv_id, user_id, "user", "Hello there");
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, rc);

   rc = conv_db_add_message(conv_id, user_id, "assistant", "Hi! How can I help?");
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, rc);

   /* Verify message count via conv_db_get */
   conversation_t conv;
   memset(&conv, 0, sizeof(conv));
   rc = conv_db_get(conv_id, user_id, &conv);
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, rc);
   TEST_ASSERT_EQUAL_INT(2, conv.message_count);
   conv_free(&conv);
}

/* E3: pin the messages.reasoning column round-trip + the canonical projection order
 * (id, conversation_id, role, content, tool_calls, tool_call_id, reasoning, created_at).
 * A future column edit that shifts indices wrong would land reasoning/created_at on the
 * wrong field and silently corrupt every reload — this test catches that. */
struct reasoning_rt_ctx {
   int count;
   char content[64];
   char reasoning[96];
   bool reasoning_was_null;
   time_t created_at;
};

static int reasoning_rt_cb(const conversation_message_t *msg, void *ctx_ptr) {
   struct reasoning_rt_ctx *ctx = (struct reasoning_rt_ctx *)ctx_ptr;
   if (strcmp(msg->role, "assistant") == 0 && ctx->count == 0) {
      ctx->count++;
      snprintf(ctx->content, sizeof(ctx->content), "%s", msg->content ? msg->content : "");
      ctx->reasoning_was_null = (msg->reasoning == NULL);
      snprintf(ctx->reasoning, sizeof(ctx->reasoning), "%s", msg->reasoning ? msg->reasoning : "");
      ctx->created_at = msg->created_at;
   }
   return 0;
}

static void test_message_reasoning_round_trip(void) {
   int user_id = create_and_get_id("reasoning_user", "hash", false);
   int64_t conv_id = 0;
   conv_db_create(user_id, "Reasoning chat", &conv_id);

   const char *reasoning = "{\"provider\":\"openai\",\"tokens\":42}";
   int rc = conv_db_add_message_with_tools(conv_id, user_id, "assistant", "Visible answer", NULL,
                                           NULL, reasoning, NULL);
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, rc);

   struct reasoning_rt_ctx ctx;
   memset(&ctx, 0, sizeof(ctx));
   rc = conv_db_get_messages(conv_id, user_id, reasoning_rt_cb, &ctx);
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, rc);
   TEST_ASSERT_EQUAL_INT(1, ctx.count);
   /* content + reasoning land on the right fields (projection order intact). */
   TEST_ASSERT_EQUAL_STRING("Visible answer", ctx.content);
   TEST_ASSERT_FALSE(ctx.reasoning_was_null);
   TEST_ASSERT_EQUAL_STRING(reasoning, ctx.reasoning);
   /* created_at moved 6→7 in E3 — must be a real timestamp, not reasoning text misread. */
   TEST_ASSERT_TRUE(ctx.created_at > 0);
}

static void test_message_reasoning_null(void) {
   int user_id = create_and_get_id("reasoning_null_user", "hash", false);
   int64_t conv_id = 0;
   conv_db_create(user_id, "No-reasoning chat", &conv_id);

   int rc = conv_db_add_message_with_tools(conv_id, user_id, "assistant", "Plain answer", NULL,
                                           NULL, NULL, NULL);
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, rc);

   struct reasoning_rt_ctx ctx;
   memset(&ctx, 0, sizeof(ctx));
   rc = conv_db_get_messages(conv_id, user_id, reasoning_rt_cb, &ctx);
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, rc);
   TEST_ASSERT_EQUAL_INT(1, ctx.count);
   TEST_ASSERT_EQUAL_STRING("Plain answer", ctx.content);
   TEST_ASSERT_TRUE(ctx.reasoning_was_null);
   TEST_ASSERT_TRUE(ctx.created_at > 0);
}

/* v81 messages.is_error round-trip: a role='tool' row's failure flag persists and reads back on
 * the correct column, and the neutral case reads 0.  Pins the INSERT bind (is_error at bind 8) +
 * SELECT projection (is_error at column 8) invariant against a future reader/writer of stmt_msg_add
 * — a wrong index would silently corrupt content/tool_call_id/is_error. */
struct tool_err_rt_ctx {
   int count;
   char content[2][64];
   char tcid[2][64];
   int is_error[2];
};

static int tool_err_rt_cb(const conversation_message_t *msg, void *ctx_ptr) {
   struct tool_err_rt_ctx *ctx = (struct tool_err_rt_ctx *)ctx_ptr;
   if (strcmp(msg->role, "tool") == 0 && ctx->count < 2) {
      int i = ctx->count++;
      snprintf(ctx->content[i], sizeof(ctx->content[i]), "%s", msg->content ? msg->content : "");
      snprintf(ctx->tcid[i], sizeof(ctx->tcid[i]), "%s",
               msg->tool_call_id ? msg->tool_call_id : "");
      ctx->is_error[i] = msg->is_error;
   }
   return 0;
}

static void test_message_is_error_round_trip(void) {
   int user_id = create_and_get_id("tool_err_user", "hash", false);
   int64_t conv_id = 0;
   conv_db_create(user_id, "Tool error chat", &conv_id);

   /* Failing tool result (is_error=true) then a successful one (is_error=false). */
   int rc = conv_db_add_message_with_tools_ex(conv_id, user_id, "tool", "Entity not found", NULL,
                                              "call_fail", NULL, true, NULL);
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, rc);
   rc = conv_db_add_message_with_tools_ex(conv_id, user_id, "tool", "3 results", NULL, "call_ok",
                                          NULL, false, NULL);
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, rc);

   struct tool_err_rt_ctx ctx;
   memset(&ctx, 0, sizeof(ctx));
   rc = conv_db_get_messages(conv_id, user_id, tool_err_rt_cb, &ctx);
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, rc);
   TEST_ASSERT_EQUAL_INT(2, ctx.count);
   /* Row 0 (failure): is_error persisted as 1, content + tool_call_id on the right columns. */
   TEST_ASSERT_EQUAL_INT(1, ctx.is_error[0]);
   TEST_ASSERT_EQUAL_STRING("Entity not found", ctx.content[0]);
   TEST_ASSERT_EQUAL_STRING("call_fail", ctx.tcid[0]);
   /* Row 1 (success): is_error 0 (neutral), projection intact. */
   TEST_ASSERT_EQUAL_INT(0, ctx.is_error[1]);
   TEST_ASSERT_EQUAL_STRING("3 results", ctx.content[1]);
   TEST_ASSERT_EQUAL_STRING("call_ok", ctx.tcid[1]);
}

/* Phase B defense-in-depth: conv_db_get_messages_by_range must suppress rows
 * from private conversations when include_private=false, even though the
 * caller passes ownership-correct user_id.  Rationale lives in PROVENANCE.md
 * Sec H1 — closes the only gap where an upstream provenance fetch that
 * forgot to filter could leak content. */

struct mbr_count_ctx {
   int count;
   int64_t first_id;
};

static int mbr_count_cb(const conversation_message_t *msg, void *ctx_ptr) {
   struct mbr_count_ctx *ctx = (struct mbr_count_ctx *)ctx_ptr;
   ctx->count++;
   if (ctx->count == 1)
      ctx->first_id = msg->id;
   return 0;
}

static void test_get_messages_by_range_filters_private_by_default(void) {
   int user_id = create_and_get_id("priv_filter_user", "hash", false);
   int64_t conv_id = 0;
   conv_db_create(user_id, "Will become private", &conv_id);
   conv_db_add_message(conv_id, user_id, "user", "secret one");
   conv_db_add_message(conv_id, user_id, "assistant", "secret two");

   /* Public first — confirm the harness can read messages. */
   struct mbr_count_ctx pub_ctx = { 0, 0 };
   int rc = conv_db_get_messages_by_range(conv_id, user_id, 1, 1000000, /*max_rows=*/0,
                                          /*include_private=*/false, mbr_count_cb, &pub_ctx);
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, rc);
   TEST_ASSERT_EQUAL_INT(2, pub_ctx.count);

   /* Mark private — same call must now return 0 rows. */
   rc = conv_db_set_private(conv_id, user_id, true, NULL);
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, rc);

   struct mbr_count_ctx priv_ctx = { 0, 0 };
   rc = conv_db_get_messages_by_range(conv_id, user_id, 1, 1000000, /*max_rows=*/0,
                                      /*include_private=*/false, mbr_count_cb, &priv_ctx);
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, rc);
   TEST_ASSERT_EQUAL_INT(0, priv_ctx.count);
}

static void test_get_messages_by_range_returns_private_when_opted_in(void) {
   int user_id = create_and_get_id("priv_optin_user", "hash", false);
   int64_t conv_id = 0;
   conv_db_create(user_id, "Private session", &conv_id);
   conv_db_add_message(conv_id, user_id, "user", "context_expand should still see this");
   int rc = conv_db_set_private(conv_id, user_id, true, NULL);
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, rc);

   /* include_private=true is the context_expand path — user expanding their
    * own current-session COMPACTED block.  Ownership still enforced. */
   struct mbr_count_ctx ctx = { 0, 0 };
   rc = conv_db_get_messages_by_range(conv_id, user_id, 1, 1000000, /*max_rows=*/0,
                                      /*include_private=*/true, mbr_count_cb, &ctx);
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, rc);
   TEST_ASSERT_EQUAL_INT(1, ctx.count);
}

/* Regression: the row cap is a LIMIT on returned rows, and a range far wider
 * than the message-ID span still returns every in-range message.  Guards the
 * bug where the window was capped as `start_id + 500` on the global sparse
 * messages.id, silently returning nothing for wide (first-extraction) ranges. */
static void test_get_messages_by_range_row_cap(void) {
   int user_id = create_and_get_id("range_cap_user", "hash", false);
   int64_t conv_id = 0;
   conv_db_create(user_id, "cap session", &conv_id);
   conv_db_add_message(conv_id, user_id, "user", "one");
   conv_db_add_message(conv_id, user_id, "assistant", "two");
   conv_db_add_message(conv_id, user_id, "user", "three");

   /* Wide range (starts at 1, well below the real message IDs) must still
    * return all three — the old start_id+N cap regressed to zero here. */
   struct mbr_count_ctx all_ctx = { 0, 0 };
   int rc = conv_db_get_messages_by_range(conv_id, user_id, 1, 1000000, /*max_rows=*/0,
                                          /*include_private=*/false, mbr_count_cb, &all_ctx);
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, rc);
   TEST_ASSERT_EQUAL_INT(3, all_ctx.count);

   /* max_rows caps the returned row count. */
   struct mbr_count_ctx cap_ctx = { 0, 0 };
   rc = conv_db_get_messages_by_range(conv_id, user_id, 1, 1000000, /*max_rows=*/2,
                                      /*include_private=*/false, mbr_count_cb, &cap_ctx);
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, rc);
   TEST_ASSERT_EQUAL_INT(2, cap_ctx.count);

   /* An inverted range (start > end) is rejected, not silently empty. */
   struct mbr_count_ctx inv_ctx = { 0, 0 };
   rc = conv_db_get_messages_by_range(conv_id, user_id, 1000, 999, /*max_rows=*/0,
                                      /*include_private=*/false, mbr_count_cb, &inv_ctx);
   TEST_ASSERT_EQUAL_INT(AUTH_DB_INVALID, rc);
}

/* ============================================================================
 * Compaction watermark (v67) Tests
 * ============================================================================ */

static int wm_count_cb(const conversation_message_t *msg, void *ctx) {
   (void)msg;
   (*(int *)ctx)++;
   return 0;
}

/* A compaction saved with a turn, as a turn saves one. */
static int compact(int64_t conv_id, int user_id, const char *summary, int64_t last_id) {
   const conv_compaction_save_t cp = { .summary = summary, .last_id = last_id };
   const conv_turn_save_t save = { .compactions = &cp, .n_compactions = 1 };
   return conv_db_save_turn(conv_id, user_id, &save, NULL);
}

/* The conversation's active stack: @p n nodes, the newest of text @p text. */
static void assert_stack_is(int64_t conv_id, int count, const char *text) {
   summary_node_t *nodes = NULL;
   int n = 0;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, summary_node_active_stack(conv_id, &nodes, &n));
   TEST_ASSERT_EQUAL_INT(count, n);
   TEST_ASSERT_EQUAL_STRING(text, nodes[n - 1].summary_text);
   summary_nodes_free(nodes, n);
}

/* A compaction's watermark advances forward and its node, a leaf, is added to
 * the stack; a stale one (a later compaction saved first) leaves both as they
 * are. */
static void test_compaction_watermark_monotonic(void) {
   int user_id = create_and_get_id("wm_mono", "hash", false);
   int64_t conv_id = 0;
   conv_db_create(user_id, "Watermark mono", &conv_id);

   conversation_t conv;

   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, compact(conv_id, user_id, "summary v1", 100));
   memset(&conv, 0, sizeof(conv));
   conv_db_get(conv_id, user_id, &conv);
   TEST_ASSERT_EQUAL_INT64(100, conv.context_watermark_msg_id);
   TEST_ASSERT_NULL(conv.compaction_summary); /* the node is the record */
   conv_free(&conv);
   assert_stack_is(conv_id, 1, "summary v1");

   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, compact(conv_id, user_id, "summary v2", 200));
   memset(&conv, 0, sizeof(conv));
   conv_db_get(conv_id, user_id, &conv);
   TEST_ASSERT_EQUAL_INT64(200, conv.context_watermark_msg_id);
   conv_free(&conv);
   assert_stack_is(conv_id, 2, "summary v2");

   /* Stale rewind: 150 < 200 -> benign no-op (success), watermark + stack unchanged. */
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, compact(conv_id, user_id, "summary STALE", 150));
   memset(&conv, 0, sizeof(conv));
   conv_db_get(conv_id, user_id, &conv);
   TEST_ASSERT_EQUAL_INT64(200, conv.context_watermark_msg_id);
   conv_free(&conv);
   assert_stack_is(conv_id, 2, "summary v2");
}

/* conv_db_get_messages_after: after_id=0 returns all; bounding excludes <= after_id. */
static void test_get_messages_after_bounds(void) {
   int user_id = create_and_get_id("wm_after", "hash", false);
   int64_t conv_id = 0;
   conv_db_create(user_id, "Watermark after", &conv_id);
   int64_t ids[3] = { 0 };
   conv_db_add_message_ex(conv_id, user_id, "user", "m1", &ids[0]);
   conv_db_add_message_ex(conv_id, user_id, "assistant", "m2", &ids[1]);
   conv_db_add_message_ex(conv_id, user_id, "user", "m3", &ids[2]);

   int n = 0;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS,
                         conv_db_get_messages_after(conv_id, user_id, 0, wm_count_cb, &n));
   TEST_ASSERT_EQUAL_INT(3, n);

   n = 0;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS,
                         conv_db_get_messages_after(conv_id, user_id, ids[0], wm_count_cb, &n));
   TEST_ASSERT_EQUAL_INT(2, n); /* only m2, m3 (id > ids[0]) */

   n = 0;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS,
                         conv_db_get_messages_after(conv_id, user_id, ids[2], wm_count_cb, &n));
   TEST_ASSERT_EQUAL_INT(0, n); /* nothing after the last message */
}

/* ============================================================================
 * User Settings Tests
 * ============================================================================ */

static void test_user_settings_defaults(void) {
   int user_id = create_and_get_id("settings_user", "hash", false);

   auth_user_settings_t settings;
   memset(&settings, 0, sizeof(settings));
   int rc = auth_db_get_user_settings(user_id, &settings);
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, rc);

   /* Default settings from schema */
   TEST_ASSERT_EQUAL_STRING("", settings.persona_description);
   TEST_ASSERT_EQUAL_STRING("", settings.location);
   TEST_ASSERT_EQUAL_STRING("", settings.timezone); /* the server's zone */
}

/* v107: the old 'UTC' default becomes unset (the server's zone); two names
 * the settings list offered that aren't zones become the ones they meant; a
 * real choice is kept. */
static void test_v107_timezone_settings(void) {
   static const char *const before[] = { "UTC", "Asia/Mumbai", "America/Honolulu", "Europe/Paris" };
   static const char *const after[] = { "", "Asia/Kolkata", "Pacific/Honolulu", "Europe/Paris" };
   int ids[4];
   for (int i = 0; i < 4; i++) {
      char name[32];
      snprintf(name, sizeof(name), "tz_user_%d", i);
      ids[i] = create_and_get_id(name, "hash", false);
      auth_user_settings_t settings;
      memset(&settings, 0, sizeof(settings));
      safe_strscpy(settings.timezone, before[i]);
      TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_set_user_settings(ids[i], &settings));
   }
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_migrations_v107(s_db.db));
   for (int i = 0; i < 4; i++) {
      auth_user_settings_t settings;
      TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_get_user_settings(ids[i], &settings));
      TEST_ASSERT_EQUAL_STRING(after[i], settings.timezone);
   }
}

/* A user's zone: their own setting, else the daemon's (also for a guest, an
 * unset setting, or text that isn't a zone). */
static void test_user_tz(void) {
   const int chose = create_and_get_id("tz_chose", "hash", false);
   const int unset = create_and_get_id("tz_unset", "hash", false);
   const int junk = create_and_get_id("tz_junk", "hash", false);
   auth_user_settings_t settings;
   memset(&settings, 0, sizeof(settings));
   safe_strscpy(settings.timezone, "America/Los_Angeles");
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_set_user_settings(chose, &settings));
   safe_strscpy(settings.timezone, "somewhere nice");
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_set_user_settings(junk, &settings));
   tz_daemon_init("America/Chicago");
   TEST_ASSERT_EQUAL_STRING("America/Los_Angeles", tz_name(user_tz(chose)));
   TEST_ASSERT_EQUAL_STRING("America/Chicago", tz_name(user_tz(unset)));
   TEST_ASSERT_EQUAL_STRING("America/Chicago", tz_name(user_tz(junk)));
   TEST_ASSERT_EQUAL_STRING("America/Chicago", tz_name(user_tz(0)));
}

/* v108: a repeating event's time of day moves from the daemon's clock to its
 * owner's, at the moment it fires today (a snoozed row by its occurrence, not
 * the snooze); an owner on the daemon's zone, and a one-time event, stay.
 * When the owner's clock puts it on the day before, named days move with it,
 * also for a row with no stored time (fire_at's time is used). */
static void test_v108_scheduled_times(void) {
   const int la = create_and_get_id("sched_la", "hash", false);
   const int unset = create_and_get_id("sched_unset", "hash", false);
   auth_user_settings_t settings;
   memset(&settings, 0, sizeof(settings));
   safe_strscpy(settings.timezone, "America/Los_Angeles");
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_set_user_settings(la, &settings));
   tz_daemon_init("America/Chicago");
   char sql[2048];
   /* Oct 17 2026, Chicago (-5): 07:00 is 12:00Z; 07:09 (a snooze) 12:09Z;
    * Oct 18 00:10 is 05:10Z.  Los Angeles is -7. */
   snprintf(sql, sizeof(sql),
            "INSERT INTO scheduled_events (id, user_id, status, name, fire_at, created_at, "
            "recurrence, recurrence_days, original_time) VALUES "
            "(9001, %d, 'pending', 'a', 1792238400, 0, 'daily', NULL, '07:00'),"
            "(9002, %d, 'snoozed', 'b', 1792238940, 0, 'daily', NULL, '07:00'),"
            "(9003, %d, 'pending', 'c', 1792238400, 0, 'daily', NULL, '07:00'),"
            "(9004, %d, 'pending', 'd', 1792300200, 0, 'weekdays', NULL, '00:10'),"
            "(9005, %d, 'pending', 'e', 1792238400, 0, 'once', NULL, '07:00'),"
            "(9006, %d, 'ringing', 'f', 1792238400, 0, 'daily', NULL, '07:00'),"
            "(9007, %d, 'pending', 'g', 1792238400, 0, 'daily', NULL, '07:00:00-07:00'),"
            "(9008, %d, 'pending', 'h', 1792238400, 0, 'daily', NULL, '07:00Z'),"
            "(9009, %d, 'pending', 'i', 1792238400, 0, 'daily', NULL, ''),"
            "(9010, %d, 'pending', 'j', 1792300200, 0, 'custom', 'Mon, wed', '00:10'),"
            "(9011, %d, 'pending', 'k', 1792300200, 0, 'daily', NULL, '00:10'),"
            "(9012, %d, 'pending', 'l', 1792300200, 0, 'weekdays', NULL, '')",
            la, la, unset, la, la, la, la, la, la, la, la, la);
   TEST_ASSERT_EQUAL_INT(SQLITE_OK, sqlite3_exec(s_db.db, sql, NULL, NULL, NULL));
   /* An upgrade: the fresh database ran v108 (no rows) when it was made. */
   TEST_ASSERT_EQUAL_INT(SQLITE_OK,
                         sqlite3_exec(s_db.db, "DELETE FROM migration_marks WHERE name = 'v108'",
                                      NULL, NULL, NULL));
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_migrations_v108(s_db.db));

   /* A second run (another migration failed, so the version wasn't raised)
    * changes nothing. */
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_migrations_v108(s_db.db));

   /* An offset literal was read as HH:MM on the daemon's clock, so it converts
    * like any other; an empty one stays (fire_at's time is used). */
   static const struct {
      const char *time, *recurrence, *days;
   } want[] = {
      { "05:00", "daily", "" }, { "05:00", "daily", "" },
      { "07:00", "daily", "" }, { "22:10", "custom", "sun,mon,tue,wed,thu" },
      { "07:00", "once", "" },  { "05:00", "daily", "" },
      { "05:00", "daily", "" }, { "05:00", "daily", "" },
      { "", "daily", "" },      { "22:10", "custom", "sun,tue" },
      { "22:10", "daily", "" }, { "", "custom", "sun,mon,tue,wed,thu" },
   };
   for (int i = 0; i < (int)(sizeof(want) / sizeof(want[0])); i++) {
      sqlite3_stmt *st = NULL;
      sqlite3_prepare_v2(s_db.db,
                         "SELECT original_time, recurrence, COALESCE(recurrence_days, '') "
                         "FROM scheduled_events WHERE id = ?",
                         -1, &st, NULL);
      sqlite3_bind_int(st, 1, 9001 + i);
      TEST_ASSERT_EQUAL_INT(SQLITE_ROW, sqlite3_step(st));
      TEST_ASSERT_EQUAL_STRING(want[i].time, (const char *)sqlite3_column_text(st, 0));
      TEST_ASSERT_EQUAL_STRING(want[i].recurrence, (const char *)sqlite3_column_text(st, 1));
      TEST_ASSERT_EQUAL_STRING(want[i].days, (const char *)sqlite3_column_text(st, 2));
      sqlite3_finalize(st);
   }
}

/* v111: each live event records its owner's zone as user_tz reads it (theirs,
 * else the daemon's); a finished one gets none, and a rerun changes nothing. */
static void test_v111_scheduled_zones(void) {
   const int la = create_and_get_id("zone_la", "hash", false);
   const int unset = create_and_get_id("zone_unset", "hash", false);
   const int old_name = create_and_get_id("zone_old", "hash", false);
   const int bad = create_and_get_id("zone_bad", "hash", false);
   auth_user_settings_t settings;
   memset(&settings, 0, sizeof(settings));
   safe_strscpy(settings.timezone, "America/Los_Angeles");
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_set_user_settings(la, &settings));
   safe_strscpy(settings.timezone, "US/Eastern");
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_set_user_settings(old_name, &settings));
   safe_strscpy(settings.timezone, "somewhere nice");
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_set_user_settings(bad, &settings));
   tz_daemon_init("America/Chicago");
   char sql[1024];
   snprintf(sql, sizeof(sql),
            "INSERT INTO scheduled_events (id, user_id, status, name, fire_at, created_at, "
            "recurrence) VALUES (9101, %d, 'pending', 'a', 1792238400, 0, 'daily'),"
            "(9102, %d, 'snoozed', 'b', 1792238400, 0, 'once'),"
            "(9103, %d, 'pending', 'c', 1792238400, 0, 'daily'),"
            "(9104, %d, 'fired', 'd', 1792238400, 0, 'daily'),"
            "(9105, %d, 'pending', 'e', 1792238400, 0, 'daily'),"
            "(9106, %d, 'pending', 'f', 1792238400, 0, 'daily')",
            la, la, unset, la, old_name, bad);
   TEST_ASSERT_EQUAL_INT(SQLITE_OK, sqlite3_exec(s_db.db, sql, NULL, NULL, NULL));
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_migrations_v111(s_db.db));
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_migrations_v111(s_db.db));

   /* An old spelling records the zone's name; a bad one the daemon's (as
    * user_tz reads them). */
   static const char *const want[] = { "America/Los_Angeles", "America/Los_Angeles",
                                       "America/Chicago",     "",
                                       "America/New_York",    "America/Chicago" };
   for (int i = 0; i < 6; i++) {
      sqlite3_stmt *st = NULL;
      sqlite3_prepare_v2(s_db.db, "SELECT COALESCE(zone, '') FROM scheduled_events WHERE id = ?",
                         -1, &st, NULL);
      sqlite3_bind_int(st, 1, 9101 + i);
      TEST_ASSERT_EQUAL_INT(SQLITE_ROW, sqlite3_step(st));
      TEST_ASSERT_EQUAL_STRING(want[i], (const char *)sqlite3_column_text(st, 0));
      sqlite3_finalize(st);
   }
}

static void test_user_settings_set_and_get(void) {
   int user_id = create_and_get_id("settings_user2", "hash", false);

   auth_user_settings_t settings;
   memset(&settings, 0, sizeof(settings));
   strncpy(settings.location, "New York", sizeof(settings.location) - 1);
   strncpy(settings.timezone, "America/New_York", sizeof(settings.timezone) - 1);
   strncpy(settings.units, "imperial", sizeof(settings.units) - 1);

   int rc = auth_db_set_user_settings(user_id, &settings);
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, rc);

   auth_user_settings_t loaded;
   memset(&loaded, 0, sizeof(loaded));
   rc = auth_db_get_user_settings(user_id, &loaded);
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, rc);
   TEST_ASSERT_EQUAL_STRING("New York", loaded.location);
   TEST_ASSERT_EQUAL_STRING("America/New_York", loaded.timezone);
   TEST_ASSERT_EQUAL_STRING("imperial", loaded.units);
}

/* The persona's two halves round-trip with their modes; a user with no row
 * gets both modes "append". */
static void test_user_settings_persona_halves(void) {
   const int user_id = create_and_get_id("persona_halves", "hash", false);

   auth_user_settings_t loaded;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_get_user_settings(user_id, &loaded));
   TEST_ASSERT_EQUAL_STRING("", loaded.persona_values);
   TEST_ASSERT_EQUAL_STRING("append", loaded.persona_values_mode);
   TEST_ASSERT_EQUAL_STRING("", loaded.persona_voice);
   TEST_ASSERT_EQUAL_STRING("append", loaded.persona_voice_mode);

   auth_user_settings_t settings = loaded;
   safe_strscpy(settings.persona_values, "Tell me the truth.\n\nEven when it stings.");
   safe_strscpy(settings.persona_values_mode, "replace");
   safe_strscpy(settings.persona_voice, "Talk like a pirate.");
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_set_user_settings(user_id, &settings));

   memset(&loaded, 0, sizeof(loaded));
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_get_user_settings(user_id, &loaded));
   TEST_ASSERT_EQUAL_STRING("Tell me the truth.\n\nEven when it stings.", loaded.persona_values);
   TEST_ASSERT_EQUAL_STRING("replace", loaded.persona_values_mode);
   TEST_ASSERT_EQUAL_STRING("Talk like a pirate.", loaded.persona_voice);
   TEST_ASSERT_EQUAL_STRING("append", loaded.persona_voice_mode);
   TEST_ASSERT_EQUAL_STRING("", loaded.persona_description);
   TEST_ASSERT_EQUAL_STRING("append", loaded.persona_mode);
}

/* v112 on a v111 user_settings table (built here in that shape): the four
 * columns appear, both modes read "append", the older single text and mode
 * are untouched, and a rerun changes nothing. */
static void test_v112_persona_halves(void) {
   const int replacer = create_and_get_id("legacy_replace", "hash", false);
   const int appender = create_and_get_id("legacy_append", "hash", false);
   char sql[1024];
   snprintf(sql, sizeof(sql),
            "DROP TABLE user_settings;"
            "CREATE TABLE user_settings (user_id INTEGER PRIMARY KEY, persona_description TEXT, "
            "persona_mode TEXT DEFAULT 'append', location TEXT, timezone TEXT DEFAULT '', "
            "units TEXT DEFAULT 'metric', tts_voice_model TEXT, tts_length_scale REAL DEFAULT "
            "1.0, theme TEXT DEFAULT 'cyan', updated_at INTEGER NOT NULL, FOREIGN KEY (user_id) "
            "REFERENCES users(id) ON DELETE CASCADE);"
            "INSERT INTO user_settings (user_id, persona_description, persona_mode, updated_at) "
            "VALUES (%d, 'You are a butler.\n\nVery formal.', 'replace', 1), "
            "(%d, 'You''re a pirate', 'append', 1);",
            replacer, appender);
   TEST_ASSERT_EQUAL_INT(SQLITE_OK, sqlite3_exec(s_db.db, sql, NULL, NULL, NULL));
   TEST_ASSERT_FALSE(auth_db_column_exists(s_db.db, "user_settings", "persona_values"));

   for (int run = 0; run < 2; run++) {
      TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_migrations_v112(s_db.db));
      static const char *const cols[] = { "persona_values", "persona_values_mode", "persona_voice",
                                          "persona_voice_mode" };
      for (int i = 0; i < 4; i++) {
         TEST_ASSERT_TRUE(auth_db_column_exists(s_db.db, "user_settings", cols[i]));
      }

      auth_user_settings_t loaded;
      TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_get_user_settings(replacer, &loaded));
      TEST_ASSERT_EQUAL_STRING("You are a butler.\n\nVery formal.", loaded.persona_description);
      TEST_ASSERT_EQUAL_STRING("replace", loaded.persona_mode);
      TEST_ASSERT_EQUAL_STRING("", loaded.persona_values);
      TEST_ASSERT_EQUAL_STRING("append", loaded.persona_values_mode);
      TEST_ASSERT_EQUAL_STRING("", loaded.persona_voice);
      TEST_ASSERT_EQUAL_STRING("append", loaded.persona_voice_mode);

      TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_get_user_settings(appender, &loaded));
      TEST_ASSERT_EQUAL_STRING("You're a pirate", loaded.persona_description);
      TEST_ASSERT_EQUAL_STRING("append", loaded.persona_mode);
      TEST_ASSERT_EQUAL_STRING("append", loaded.persona_values_mode);
      TEST_ASSERT_EQUAL_STRING("append", loaded.persona_voice_mode);
   }

   /* The added defaults are stored values, not just the reader's fallback. */
   sqlite3_stmt *st = NULL;
   TEST_ASSERT_EQUAL_INT(SQLITE_OK,
                         sqlite3_prepare_v2(s_db.db,
                                            "SELECT persona_values_mode, persona_voice_mode "
                                            "FROM user_settings WHERE user_id = ?",
                                            -1, &st, NULL));
   sqlite3_bind_int(st, 1, replacer);
   TEST_ASSERT_EQUAL_INT(SQLITE_ROW, sqlite3_step(st));
   TEST_ASSERT_EQUAL_STRING("append", (const char *)sqlite3_column_text(st, 0));
   TEST_ASSERT_EQUAL_STRING("append", (const char *)sqlite3_column_text(st, 1));
   sqlite3_finalize(st);
}

/* ============================================================================
 * v43 schema tests — entity-merge / user-identity-dedup workstream
 *
 * Three tests cover (1) fresh-install schema completeness, (2) the partial
 * UNIQUE one-self-per-user invariant, (3) round-trip migration: a fresh v43
 * DB is downgraded to v42 (table renamed + recreated without the new columns,
 * new tables and indexes dropped, schema_version reset), then re-init runs
 * the v43 migration and we verify the v43 objects came back and pre-existing
 * data survived.
 * ============================================================================ */

/* Helper: returns true if a column with the given name exists on the table.
 * Uses PRAGMA table_info, which reflects the current schema after migrations. */
static bool column_exists(const char *table, const char *column) {
   char sql[256];
   snprintf(sql, sizeof(sql), "PRAGMA table_info(%s)", table);
   sqlite3_stmt *stmt = NULL;
   if (sqlite3_prepare_v2(s_db.db, sql, -1, &stmt, NULL) != SQLITE_OK) {
      return false;
   }
   bool found = false;
   while (sqlite3_step(stmt) == SQLITE_ROW) {
      const char *name = (const char *)sqlite3_column_text(stmt, 1);
      if (name && strcmp(name, column) == 0) {
         found = true;
         break;
      }
   }
   sqlite3_finalize(stmt);
   return found;
}

/* Helper: returns true if a sqlite_master object (table or index) with the
 * given name exists. */
static bool master_object_exists(const char *type, const char *name) {
   sqlite3_stmt *stmt = NULL;
   const char *sql = "SELECT 1 FROM sqlite_master WHERE type = ? AND name = ?";
   if (sqlite3_prepare_v2(s_db.db, sql, -1, &stmt, NULL) != SQLITE_OK) {
      return false;
   }
   sqlite3_bind_text(stmt, 1, type, -1, SQLITE_STATIC);
   sqlite3_bind_text(stmt, 2, name, -1, SQLITE_STATIC);
   bool found = (sqlite3_step(stmt) == SQLITE_ROW);
   sqlite3_finalize(stmt);
   return found;
}

/* Helper: read schema_version (assumes single row, returns 0 on failure). */
static int read_schema_version(void) {
   sqlite3_stmt *stmt = NULL;
   if (sqlite3_prepare_v2(s_db.db, "SELECT version FROM schema_version LIMIT 1", -1, &stmt, NULL) !=
       SQLITE_OK) {
      return 0;
   }
   int version = 0;
   if (sqlite3_step(stmt) == SQLITE_ROW) {
      version = sqlite3_column_int(stmt, 0);
   }
   sqlite3_finalize(stmt);
   return version;
}

static void test_v43_schema_fresh_install(void) {
   /* setUp gave us a fresh :memory: DB at the current AUTH_DB_SCHEMA_VERSION;
    * verify all v43 objects are present and the version is correct. */
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SCHEMA_VERSION, read_schema_version());
   TEST_ASSERT_GREATER_OR_EQUAL_INT(43, AUTH_DB_SCHEMA_VERSION);

   /* New columns on memory_entities */
   TEST_ASSERT_TRUE(column_exists("memory_entities", "canonical_id"));
   TEST_ASSERT_TRUE(column_exists("memory_entities", "is_user_self"));

   /* New tables */
   TEST_ASSERT_TRUE(master_object_exists("table", "memory_entity_aliases"));
   TEST_ASSERT_TRUE(master_object_exists("table", "memory_entity_merge_proposals"));

   /* All four new partial indexes */
   TEST_ASSERT_TRUE(master_object_exists("index", "idx_memory_entities_canonical"));
   TEST_ASSERT_TRUE(master_object_exists("index", "idx_memory_entities_user_self"));
   TEST_ASSERT_TRUE(master_object_exists("index", "idx_memory_entity_aliases_user_target"));
   TEST_ASSERT_TRUE(master_object_exists("index", "idx_merge_proposals_pending"));
}

static void test_v43_partial_unique_user_self_constraint(void) {
   /* idx_memory_entities_user_self is a partial UNIQUE index that enforces
    * "at most one is_user_self=1 row per user".  Verify by attempting to
    * insert two such rows for the same user — the second must fail.  Two
    * is_user_self=0 rows must coexist freely (the partial WHERE clause
    * excludes them from the uniqueness constraint). */
   int uid = create_and_get_id("jon", "hash", true);
   TEST_ASSERT_GREATER_THAN(0, uid);

   const char *insert_sql =
       "INSERT INTO memory_entities (user_id, name, entity_type, canonical_name, is_user_self) "
       "VALUES (?, ?, 'person', ?, ?)";
   sqlite3_stmt *stmt = NULL;

   /* First is_user_self=1 row — must succeed. */
   TEST_ASSERT_EQUAL_INT(SQLITE_OK, sqlite3_prepare_v2(s_db.db, insert_sql, -1, &stmt, NULL));
   sqlite3_bind_int(stmt, 1, uid);
   sqlite3_bind_text(stmt, 2, "Jonathan Smith", -1, SQLITE_STATIC);
   sqlite3_bind_text(stmt, 3, "jonathan smith", -1, SQLITE_STATIC);
   sqlite3_bind_int(stmt, 4, 1);
   TEST_ASSERT_EQUAL_INT(SQLITE_DONE, sqlite3_step(stmt));
   sqlite3_finalize(stmt);

   /* Second is_user_self=1 row for the same user — must fail with constraint error. */
   stmt = NULL;
   TEST_ASSERT_EQUAL_INT(SQLITE_OK, sqlite3_prepare_v2(s_db.db, insert_sql, -1, &stmt, NULL));
   sqlite3_bind_int(stmt, 1, uid);
   sqlite3_bind_text(stmt, 2, "Jon", -1, SQLITE_STATIC);
   sqlite3_bind_text(stmt, 3, "jon", -1, SQLITE_STATIC);
   sqlite3_bind_int(stmt, 4, 1);
   int rc = sqlite3_step(stmt);
   TEST_ASSERT_EQUAL_INT(SQLITE_CONSTRAINT, rc);
   sqlite3_finalize(stmt);

   /* is_user_self=0 row for the same user — must succeed (excluded by WHERE clause). */
   stmt = NULL;
   TEST_ASSERT_EQUAL_INT(SQLITE_OK, sqlite3_prepare_v2(s_db.db, insert_sql, -1, &stmt, NULL));
   sqlite3_bind_int(stmt, 1, uid);
   sqlite3_bind_text(stmt, 2, "Jon", -1, SQLITE_STATIC);
   sqlite3_bind_text(stmt, 3, "jon", -1, SQLITE_STATIC);
   sqlite3_bind_int(stmt, 4, 0);
   TEST_ASSERT_EQUAL_INT(SQLITE_DONE, sqlite3_step(stmt));
   sqlite3_finalize(stmt);

   /* A second user can independently have an is_user_self=1 row — uniqueness is per-user. */
   int uid2 = create_and_get_id("alice", "hash2", false);
   TEST_ASSERT_GREATER_THAN(0, uid2);
   stmt = NULL;
   TEST_ASSERT_EQUAL_INT(SQLITE_OK, sqlite3_prepare_v2(s_db.db, insert_sql, -1, &stmt, NULL));
   sqlite3_bind_int(stmt, 1, uid2);
   sqlite3_bind_text(stmt, 2, "Alice", -1, SQLITE_STATIC);
   sqlite3_bind_text(stmt, 3, "alice", -1, SQLITE_STATIC);
   sqlite3_bind_int(stmt, 4, 1);
   TEST_ASSERT_EQUAL_INT(SQLITE_DONE, sqlite3_step(stmt));
   sqlite3_finalize(stmt);
}

static void test_v43_migration_from_v42(void) {
   /* setUp gave us :memory: at v43.  This test needs a file path so the DB
    * survives the shutdown / reinit cycle that drives the migration code
    * path.  Tear the in-memory DB down, do the round-trip on a /tmp file,
    * then leave the test in a clean (uninitialized) state — tearDown's
    * auth_db_shutdown() is a safe no-op when nothing is open. */
   auth_db_shutdown();

   char db_path[64];
   snprintf(db_path, sizeof(db_path), "/tmp/dawn_test_v43_migration_XXXXXX");
   int fd = mkstemp(db_path);
   TEST_ASSERT_GREATER_OR_EQUAL_INT(0, fd);
   close(fd);
   /* mkstemp leaves a 0-byte file; remove so SQLite creates a fresh DB. */
   unlink(db_path);

   /* Step 1: fresh init creates v43 schema. */
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_init(db_path));
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SCHEMA_VERSION, read_schema_version());

   /* Insert a user + memory_entities row at the v43 schema; we'll verify
    * the row survives the round trip. */
   sqlite3_exec(s_db.db,
                "INSERT INTO users (username, password_hash, created_at) "
                "VALUES ('alice', 'hash', 1000)",
                NULL, NULL, NULL);
   sqlite3_exec(s_db.db,
                "INSERT INTO memory_entities (user_id, name, entity_type, "
                "canonical_name, mention_count) "
                "VALUES (1, 'Alice', 'person', 'alice', 7)",
                NULL, NULL, NULL);

   /* Step 2: downgrade to v42.  Drop the v43 tables and indexes, then
    * recreate memory_entities without canonical_id / is_user_self via the
    * standard SQLite rename-and-rebuild pattern (DROP COLUMN is blocked by
    * the canonical_id self-FK).  Foreign keys go OFF for the rebuild so the
    * memory_relations FK on subject_entity_id doesn't fail during the swap.
    * Finally, reset schema_version to 42 so the next init sees the DB as
    * pre-v43 and runs the v43 migration block. */
   /* PRAGMA legacy_alter_table=ON disables SQLite's "rewrite references in
    * triggers / views / FK clauses" behaviour during RENAME TO; otherwise the
    * memory_relations FK on subject_entity_id gets silently rewritten to
    * point at memory_entities_v42tmp, and after the swap-and-drop the schema
    * is broken (statements referencing memory_entities will fail to prepare).
    * Both pragmas must come BEFORE any CREATE/DROP/ALTER in this script. */
   char *errmsg = NULL;
   const char *downgrade_sql =
       "PRAGMA legacy_alter_table=ON;"
       "PRAGMA foreign_keys=OFF;"
       "DROP INDEX IF EXISTS idx_merge_proposals_pending;"
       "DROP INDEX IF EXISTS idx_memory_entity_aliases_user_target;"
       "DROP INDEX IF EXISTS idx_memory_entities_user_self;"
       "DROP INDEX IF EXISTS idx_memory_entities_canonical;"
       "DROP TABLE IF EXISTS memory_entity_merge_proposals;"
       "DROP TABLE IF EXISTS memory_entity_aliases;"
       "ALTER TABLE memory_entities RENAME TO memory_entities_v42tmp;"
       "CREATE TABLE memory_entities ("
       "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
       "  user_id INTEGER NOT NULL,"
       "  name TEXT NOT NULL,"
       "  entity_type TEXT NOT NULL,"
       "  canonical_name TEXT NOT NULL,"
       "  embedding BLOB DEFAULT NULL,"
       "  embedding_norm REAL DEFAULT NULL,"
       "  photo_id TEXT DEFAULT NULL,"
       "  first_seen INTEGER NOT NULL DEFAULT (strftime('%s','now')),"
       "  last_seen INTEGER,"
       "  mention_count INTEGER DEFAULT 1,"
       "  FOREIGN KEY (user_id) REFERENCES users(id) ON DELETE CASCADE,"
       "  UNIQUE(user_id, canonical_name)"
       ");"
       "INSERT INTO memory_entities (id, user_id, name, entity_type, canonical_name, "
       " embedding, embedding_norm, photo_id, first_seen, last_seen, mention_count) "
       "SELECT id, user_id, name, entity_type, canonical_name, "
       " embedding, embedding_norm, photo_id, first_seen, last_seen, mention_count "
       "FROM memory_entities_v42tmp;"
       "DROP TABLE memory_entities_v42tmp;"
       "DELETE FROM schema_version;"
       "INSERT INTO schema_version (version) VALUES (42);"
       "PRAGMA foreign_keys=ON;"
       "PRAGMA legacy_alter_table=OFF;";
   int rc = sqlite3_exec(s_db.db, downgrade_sql, NULL, NULL, &errmsg);
   if (rc != SQLITE_OK) {
      TEST_FAIL_MESSAGE(errmsg ? errmsg : "downgrade failed");
   }
   sqlite3_free(errmsg);
   errmsg = NULL;

   /* Confirm the downgrade worked: v43 columns / tables / indexes are gone. */
   TEST_ASSERT_FALSE(column_exists("memory_entities", "canonical_id"));
   TEST_ASSERT_FALSE(column_exists("memory_entities", "is_user_self"));
   TEST_ASSERT_FALSE(master_object_exists("table", "memory_entity_aliases"));
   TEST_ASSERT_FALSE(master_object_exists("table", "memory_entity_merge_proposals"));
   TEST_ASSERT_FALSE(master_object_exists("index", "idx_memory_entities_canonical"));
   TEST_ASSERT_FALSE(master_object_exists("index", "idx_memory_entities_user_self"));
   TEST_ASSERT_EQUAL_INT(42, read_schema_version());

   auth_db_shutdown();

   /* Step 3: reinit — the v43 migration block fires, creates the new tables /
    * columns / indexes, bumps schema_version. */
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_init(db_path));

   /* Verify v43 schema is back. */
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SCHEMA_VERSION, read_schema_version());
   TEST_ASSERT_TRUE(column_exists("memory_entities", "canonical_id"));
   TEST_ASSERT_TRUE(column_exists("memory_entities", "is_user_self"));
   TEST_ASSERT_TRUE(master_object_exists("table", "memory_entity_aliases"));
   TEST_ASSERT_TRUE(master_object_exists("table", "memory_entity_merge_proposals"));
   TEST_ASSERT_TRUE(master_object_exists("index", "idx_memory_entities_canonical"));
   TEST_ASSERT_TRUE(master_object_exists("index", "idx_memory_entities_user_self"));
   TEST_ASSERT_TRUE(master_object_exists("index", "idx_memory_entity_aliases_user_target"));
   TEST_ASSERT_TRUE(master_object_exists("index", "idx_merge_proposals_pending"));

   /* Pre-migration data survived: Alice row is still there with the new
    * columns defaulted (canonical_id NULL, is_user_self 0). */
   sqlite3_stmt *stmt = NULL;
   TEST_ASSERT_EQUAL_INT(SQLITE_OK, sqlite3_prepare_v2(s_db.db,
                                                       "SELECT name, mention_count, canonical_id, "
                                                       "       is_user_self "
                                                       "FROM memory_entities WHERE id = 1",
                                                       -1, &stmt, NULL));
   TEST_ASSERT_EQUAL_INT(SQLITE_ROW, sqlite3_step(stmt));
   TEST_ASSERT_EQUAL_STRING("Alice", (const char *)sqlite3_column_text(stmt, 0));
   TEST_ASSERT_EQUAL_INT(7, sqlite3_column_int(stmt, 1));
   TEST_ASSERT_EQUAL_INT(SQLITE_NULL, sqlite3_column_type(stmt, 2));
   TEST_ASSERT_EQUAL_INT(0, sqlite3_column_int(stmt, 3));
   sqlite3_finalize(stmt);

   /* Step 4: shutdown + cleanup.  WAL mode leaves -wal/-shm sidecars; remove
    * all three so nothing is left in /tmp. */
   auth_db_shutdown();
   unlink(db_path);
   char wal_path[80];
   snprintf(wal_path, sizeof(wal_path), "%s-wal", db_path);
   unlink(wal_path);
   char shm_path[80];
   snprintf(shm_path, sizeof(shm_path), "%s-shm", db_path);
   unlink(shm_path);
}

/* ============================================================================
 * main
 * ============================================================================ */

/* The local pseudo-satellite renamed by a remote registration under its id
 * (possible before registration refused the reserved id) is restored at
 * startup, keeping its owner and room. */
void test_local_pseudo_satellite_restored_keeping_owner(void) {
   const int uid = create_and_get_id("owner", "hash", true);
   satellite_mapping_t m;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, satellite_db_get(LOCAL_PSEUDO_SATELLITE_UUID, &m));
   safe_strscpy(m.name, "recall-eval");
   safe_strscpy(m.location, "eval");
   m.tier = 1;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, satellite_db_upsert(&m));
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS,
                         satellite_db_update_user(LOCAL_PSEUDO_SATELLITE_UUID, uid));
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, satellite_db_update_location(LOCAL_PSEUDO_SATELLITE_UUID,
                                                                       "eval", "Office"));

   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, satellite_db_ensure_local_pseudo());

   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, satellite_db_get(LOCAL_PSEUDO_SATELLITE_UUID, &m));
   TEST_ASSERT_EQUAL_STRING(LOCAL_PSEUDO_SATELLITE_NAME, m.name);
   TEST_ASSERT_EQUAL_STRING("", m.location);
   TEST_ASSERT_EQUAL_INT(LOCAL_PSEUDO_SATELLITE_TIER, m.tier);
   TEST_ASSERT_EQUAL_INT(uid, m.user_id);
   TEST_ASSERT_EQUAL_STRING("Office", m.ha_area);
}

static int count_rows(const char *sql) {
   sqlite3_stmt *st = NULL;
   int n = -1;
   if (sqlite3_prepare_v2(s_db.db, sql, -1, &st, NULL) == SQLITE_OK &&
       sqlite3_step(st) == SQLITE_ROW) {
      n = sqlite3_column_int(st, 0);
   }
   sqlite3_finalize(st);
   return n;
}

/* Per-call usage rows (schema v90): written in one batch, an expected read of
 * -1 stored as NULL, and swept after the retention period. */
void test_llm_usage_log_insert_and_retention(void) {
   const int64_t now = (int64_t)time(NULL);
   const int uid = create_and_get_id("usage_user", "hash", false); /* rows need their user */
   llm_usage_row_t rows[2] = {
      { .created_at = now,
        .user_id = uid,
        .conversation_id = 9,
        .provider = "claude",
        .model = "claude-sonnet-5",
        .kind = "turn",
        .iteration = 0,
        .prompt_tokens = 100,
        .cache_read_tokens = 80,
        .cache_write_tokens = 10,
        .uncached_tokens = 10,
        .expected_read = 75,
        .cache_state = "warm",
        .tools_hash = 0xfffffffeu },
      { .created_at = now - ((int64_t)LLM_USAGE_RETENTION_DAYS + 1) * 86400,
        .provider = "local",
        .kind = "extraction",
        .iteration = -1,
        .expected_read = -1 },
   };
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_llm_usage_insert(rows, 2));
   TEST_ASSERT_EQUAL_INT(2, count_rows("SELECT COUNT(*) FROM llm_usage_log"));
   TEST_ASSERT_EQUAL_INT(1, count_rows("SELECT COUNT(*) FROM llm_usage_log WHERE "
                                       "expected_read IS NULL AND cache_state IS NULL"));
   TEST_ASSERT_EQUAL_INT(1, count_rows("SELECT COUNT(*) FROM llm_usage_log WHERE "
                                       "tools_hash = 4294967294 AND expected_read = 75"));
   auth_db_run_cleanup();
   TEST_ASSERT_EQUAL_INT(1, count_rows("SELECT COUNT(*) FROM llm_usage_log"));
   TEST_ASSERT_EQUAL_INT(1, count_rows("SELECT COUNT(*) FROM llm_usage_log WHERE kind = 'turn'"));
}

/* Usage rows follow the privacy of what they describe: going private or
 * deleting a conversation unlinks its rows (the cost stays), deleting the user
 * deletes theirs. */
void test_llm_usage_rows_follow_privacy_and_deletes(void) {
   const int uid = create_and_get_id("usage_owner", "hash", false);
   int64_t kept = 0;
   int64_t priv = 0;
   int64_t gone = 0;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_create(uid, "kept", &kept));
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_create(uid, "private", &priv));
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_create(uid, "deleted", &gone));
   const int64_t convs[3] = { kept, priv, gone };
   llm_usage_row_t rows[3];
   memset(rows, 0, sizeof(rows));
   for (int i = 0; i < 3; i++) {
      rows[i].created_at = (int64_t)time(NULL);
      rows[i].user_id = uid;
      rows[i].conversation_id = convs[i];
      strcpy(rows[i].provider, "claude");
      strcpy(rows[i].kind, "turn");
      rows[i].expected_read = -1;
   }
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_llm_usage_insert(rows, 3));

   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_set_private(priv, uid, true, NULL));
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_delete(gone, uid));
   char sql[128];
   snprintf(sql, sizeof(sql), "SELECT COUNT(*) FROM llm_usage_log WHERE conversation_id = %lld",
            (long long)kept);
   TEST_ASSERT_EQUAL_INT(1, count_rows(sql));
   TEST_ASSERT_EQUAL_INT(2, count_rows("SELECT COUNT(*) FROM llm_usage_log WHERE "
                                       "conversation_id = 0"));

   /* Rows written after the fact (queued, or a later call) follow the same
    * rule: no link to a private or deleted conversation. */
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_llm_usage_insert(rows, 3));
   TEST_ASSERT_EQUAL_INT(4, count_rows("SELECT COUNT(*) FROM llm_usage_log WHERE "
                                       "conversation_id = 0"));

   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_delete_user("usage_owner"));
   TEST_ASSERT_EQUAL_INT(0, count_rows("SELECT COUNT(*) FROM llm_usage_log"));
   /* A deleted user's rows still queued aren't written. */
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, auth_db_llm_usage_insert(rows, 3));
   TEST_ASSERT_EQUAL_INT(0, count_rows("SELECT COUNT(*) FROM llm_usage_log"));
}

int main(void) {
   UNITY_BEGIN();

   /* Lifecycle */
   RUN_TEST(test_init_returns_success);
   RUN_TEST(test_local_pseudo_satellite_restored_keeping_owner);
   RUN_TEST(test_llm_usage_log_insert_and_retention);
   RUN_TEST(test_llm_usage_rows_follow_privacy_and_deletes);
   RUN_TEST(test_shutdown_and_reinit);
   RUN_TEST(test_facts_subject_fk_index_made_on_every_start);
   RUN_TEST(test_entity_delete_finds_its_facts_by_index);

   /* Users */
   RUN_TEST(test_create_user);
   RUN_TEST(test_unpin_default_llm_rows);
   RUN_TEST(test_get_user_by_name);
   RUN_TEST(test_get_user_not_found);
   RUN_TEST(test_create_duplicate_user);
   RUN_TEST(test_delete_user);
   RUN_TEST(test_delete_last_admin_fails);
   RUN_TEST(test_verify_password);
   RUN_TEST(test_verify_wrong_password);
   RUN_TEST(test_update_password);
   RUN_TEST(test_validate_username);

   /* Sessions */
   RUN_TEST(test_create_session);
   RUN_TEST(test_get_session);
   RUN_TEST(test_delete_session);
   RUN_TEST(test_expired_session);
   RUN_TEST(test_session_idle_expiry);
   RUN_TEST(test_delete_user_sessions);
   RUN_TEST(test_session_prefix_exists);
   RUN_TEST(test_delete_session_by_prefix);
   RUN_TEST(test_update_password_ends_logins);

   /* Conversations */
   RUN_TEST(test_create_conversation);
   RUN_TEST(test_create_conversation_private);
   RUN_TEST(test_get_conversation);
   RUN_TEST(test_delete_conversation);
   RUN_TEST(test_delete_conversation_keeps_its_memories);
   RUN_TEST(test_conversation_user_isolation);
   RUN_TEST(test_messages_ownership);
   RUN_TEST(test_continuation_inherits_private);
   RUN_TEST(test_set_private_cascades_to_continuations);
   RUN_TEST(test_conversation_add_message);
   RUN_TEST(test_message_reasoning_round_trip);
   RUN_TEST(test_message_reasoning_null);
   RUN_TEST(test_message_is_error_round_trip);
   RUN_TEST(test_get_messages_by_range_filters_private_by_default);
   RUN_TEST(test_get_messages_by_range_returns_private_when_opted_in);
   RUN_TEST(test_get_messages_by_range_row_cap);
   RUN_TEST(test_compaction_watermark_monotonic);
   RUN_TEST(test_get_messages_after_bounds);

   /* User Settings */
   RUN_TEST(test_user_settings_defaults);
   RUN_TEST(test_v107_timezone_settings);
   RUN_TEST(test_user_tz);
   RUN_TEST(test_v108_scheduled_times);
   RUN_TEST(test_v111_scheduled_zones);
   RUN_TEST(test_user_settings_set_and_get);
   RUN_TEST(test_user_settings_persona_halves);
   RUN_TEST(test_v112_persona_halves);

   /* v43 schema (entity-merge / user-identity-dedup) */
   RUN_TEST(test_v43_schema_fresh_install);
   RUN_TEST(test_v43_partial_unique_user_self_constraint);
   RUN_TEST(test_v43_migration_from_v42);

   return UNITY_END();
}
