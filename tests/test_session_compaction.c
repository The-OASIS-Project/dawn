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
 * Unit tests for a session's compaction (session_compaction.c) at the turn
 * seam: leaves, their labels, condensing the stack past its budget, the
 * summary made on the conversation's cached prompt, and what a reload of the
 * conversation sends.
 */

#include "core/session_history.h"
#include "memory/memory_extraction.h"
#include "test_session_fixture.h"

/* session_voice_save.c's neighbours: what a voice save calls besides the
 * database and the modules linked here. */
char *get_command_prompt_dup(void) {
   return strdup("prompt");
}
int focus_handles_save_locked(struct session *session, int64_t conv_id, int user_id) {
   (void)session, (void)conv_id, (void)user_id;
   return 0;
}
int tool_result_store_bind_locked(struct session *session,
                                  int64_t conv_id,
                                  uint64_t turn_token,
                                  bool with_ended) {
   (void)session, (void)conv_id, (void)turn_token, (void)with_ended;
   return AUTH_DB_SUCCESS;
}
int session_take_fact_sources_locked(session_t *session,
                                     session_fact_source_t out[SESSION_PENDING_FACT_SOURCES_MAX]) {
   (void)session, (void)out;
   return 0;
}
void session_record_fact_sources(const session_fact_source_t *facts,
                                 int count,
                                 int64_t conv_id,
                                 int owner_user_id) {
   (void)facts, (void)count, (void)conv_id, (void)owner_user_id;
}
int session_get_context_usage(session_t *session, int *current_out, int *max_out) {
   (void)session, (void)current_out, (void)max_out;
   return FAILURE;
}
void session_new_context_locked(session_t *session, const char *system_prompt) {
   (void)system_prompt;
   json_object_put(session->conversation_history);
   session->conversation_history = json_object_new_array();
}
void memory_forgotten_saved(int user_id, int64_t since, int64_t conv_id) {
   (void)user_id, (void)since, (void)conv_id;
}
void memory_extraction_build_fallback(session_t *session, memory_extraction_fallback_t *fb) {
   (void)session, (void)fb;
}
int memory_trigger_extraction(int user_id,
                              int64_t conversation_id,
                              const char *session_id_str,
                              struct json_object *conversation_history,
                              int message_count,
                              int duration_seconds,
                              const memory_extraction_fallback_t *fallback) {
   (void)user_id, (void)conversation_id, (void)session_id_str, (void)message_count;
   (void)duration_seconds, (void)fallback;
   json_object_put(conversation_history);
   return 0;
}


/* A compaction ahead, in the background as a turn's end starts one, waited
 * for: a summary ready (or none) when it returns. */
static void compact_ahead(void) {
   g_config.llm.compact_soft_threshold = 0.6f;
   s->compaction.last_at = 0; /* no cooldown between a test's compactions */
   session_compaction_trigger(s, s->conversation_history, LLM_CLOUD, CLOUD_PROVIDER_CLAUDE, "m");
   if (atomic_exchange(&s->compaction.thread_active, false)) {
      pthread_join(s->compaction.thread_id, NULL);
   }
}

/* A turn asking @p q that compacts at its seam into @p summary (made ahead),
 * answered @p a. */
static void compacting_turn(int64_t conv, const char *q, const char *a, const char *summary) {
   add("user", q);
   save_question(conv, count() - 1);
   s_over = true;
   s_summary = summary;
   compact_ahead();
   TEST_ASSERT_EQUAL_INT(COMPACTION_READY, atomic_load(&s->compaction.state));
   composed_prompt_t cp = sectioned("P", "R", "U");
   session_prefix_apply_turn(s, &cp, NULL);
   composed_prompt_free(&cp);
   s_over = false;
   add("assistant", a);
   int64_t id = 0;
   const conv_message_row_t row = { .role = "assistant", .content = a };
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_add_row(conv, s_user, &row, &id));
   json_object_object_add(at(count() - 1), "id", json_object_new_int64(id));
}

/* The stack @p hist opens with: the entries of its summary part into *@p out
 * (heap), their count. */
static int stack_of(struct json_object *hist, llm_summary_entry_t **out) {
   int at = 0;
   int n = 0;
   *out = NULL;
   if (llm_history_summary_holder(hist, 0, (int)json_object_array_length(hist), &at)) {
      TEST_ASSERT_EQUAL_INT(SUCCESS, llm_history_summary_entries(
                                         json_object_array_get_idx(hist, (size_t)at), out, &n));
   }
   return n;
}

/* Each compaction is a leaf of its own range, added beside the ones before it
 * (none is replaced), its summarizer reading them first as context and none
 * of their ranges; with one, two and three leaves the conversation reloads as
 * it was sent, its stack the conversation's nodes. */
static void test_each_compaction_adds_a_leaf(void) {
   const int64_t conv = db_open_conv();
   atomic_store(&s->history_conversation_id, conv); /* its label reads the rows' times */
   static const char *const summaries[] = { "First.", "Second.", "Third." };
   char q[8], a[8];
   int turn = 1;
   for (int k = 0; k < 3; k++) {
      for (int i = 0; i < 5; i++, turn++) {
         snprintf(q, sizeof(q), "Q%d", turn);
         snprintf(a, sizeof(a), "A%d", turn);
         run_turn(conv, q, a, "P");
      }
      snprintf(q, sizeof(q), "Q%d", turn);
      snprintf(a, sizeof(a), "A%d", turn);
      turn++;
      compacting_turn(conv, q, a, summaries[k]);
      /* The summaries so far on their own, as context; the range alone. */
      TEST_ASSERT_TRUE(k > 0 ? strstr(s_context, summaries[k - 1]) != NULL : !s_context[0]);
      TEST_ASSERT_NULL(strstr(s_summarized, "_kind\":\"summary"));
      if (k > 0) {
         TEST_ASSERT_NULL(strstr(s_summarized, summaries[k - 1]));
         TEST_ASSERT_NULL(strstr(s_summarized, "\"Q1\""));
      }

      summary_node_t *stack = NULL;
      int n = 0;
      TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, summary_node_active_stack(conv, &stack, &n));
      TEST_ASSERT_EQUAL_INT(k + 1, n);
      for (int j = 0; j < n; j++) {
         TEST_ASSERT_EQUAL_INT64(0, stack[j].superseded_by);
         TEST_ASSERT_EQUAL_INT(0, stack[j].depth);
         TEST_ASSERT_TRUE(j == 0 || stack[j].msg_id_start > stack[j - 1].msg_id_end);
      }
      /* Its label names its own range alone. */
      char label[64];
      snprintf(label, sizeof(label), "[Summary \xC2\xB7 messages %lld-",
               (long long)stack[k].msg_id_start);
      TEST_ASSERT_EQUAL_INT_MESSAGE(0, strncmp(stack[k].summary_text, label, strlen(label)),
                                    stack[k].summary_text);
      char body[16];
      snprintf(body, sizeof(body), "]\n%s", summaries[k]);
      TEST_ASSERT_NOT_NULL(strstr(stack[k].summary_text, body));

      conversation_t c = { 0 };
      TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_get(conv, s_user, &c));
      TEST_ASSERT_EQUAL_INT64(stack[k].msg_id_end, c.context_watermark_msg_id);
      struct json_object *reloaded = memory_history_request_context(conv, s_user,
                                                                    c.context_watermark_msg_id,
                                                                    NULL, NULL);
      TEST_ASSERT_NOT_NULL(reloaded);
      char *live = wire_of(s->conversation_history);
      char *again = wire_of(reloaded);
      TEST_ASSERT_EQUAL_STRING(live, again);
      free(live);
      free(again);
      /* Live and restored, the stack is the nodes: text, height and rows. */
      struct json_object *const hists[] = { s->conversation_history, reloaded };
      for (int h = 0; h < 2; h++) {
         llm_summary_entry_t *entries = NULL;
         TEST_ASSERT_EQUAL_INT(n, stack_of(hists[h], &entries));
         for (int j = 0; j < n; j++) {
            TEST_ASSERT_EQUAL_STRING(stack[j].summary_text, entries[j].text);
            TEST_ASSERT_EQUAL_INT(stack[j].depth, entries[j].depth);
            TEST_ASSERT_EQUAL_INT64(stack[j].msg_id_start, entries[j].first);
            TEST_ASSERT_EQUAL_INT64(stack[j].msg_id_end, entries[j].last);
         }
         free(entries);
      }
      json_object_put(reloaded);
      summary_nodes_free(stack, n);
   }
   atomic_store(&s->history_conversation_id, 0);
   db_close();
}

/* A summary of about 3750 tokens, named @p name: five of them are over a
 * 200K window's stack budget (its floor, 18000), four aren't. */
static const char *big_summary(char buf[15100], const char *name) {
   const int n = snprintf(buf, 15100, "%s ", name);
   memset(buf + n, 'x', 15000);
   buf[n + 15000] = '\0';
   return buf;
}

/* Live, after a reload and in the database, the stack is the same: text,
 * height and rows; the reload sends the same bytes. */
static void assert_stack_reloads(int64_t conv, int expect) {
   summary_node_t *stack = NULL;
   int n = 0;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, summary_node_active_stack(conv, &stack, &n));
   TEST_ASSERT_EQUAL_INT(expect, n);
   conversation_t c = { 0 };
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_get(conv, s_user, &c));
   struct json_object *reloaded = memory_history_request_context(conv, s_user,
                                                                 c.context_watermark_msg_id, NULL,
                                                                 NULL);
   TEST_ASSERT_NOT_NULL(reloaded);
   char *live = wire_of(s->conversation_history);
   char *again = wire_of(reloaded);
   TEST_ASSERT_EQUAL_STRING(live, again);
   free(live);
   free(again);
   struct json_object *const hists[] = { s->conversation_history, reloaded };
   for (int h = 0; h < 2; h++) {
      llm_summary_entry_t *entries = NULL;
      TEST_ASSERT_EQUAL_INT(n, stack_of(hists[h], &entries));
      for (int j = 0; j < n; j++) {
         TEST_ASSERT_EQUAL_STRING(stack[j].summary_text, entries[j].text);
         TEST_ASSERT_EQUAL_INT(stack[j].depth, entries[j].depth);
         TEST_ASSERT_EQUAL_INT64(stack[j].msg_id_start, entries[j].first);
         TEST_ASSERT_EQUAL_INT64(stack[j].msg_id_end, entries[j].last);
      }
      free(entries);
   }
   json_object_put(reloaded);
   summary_nodes_free(stack, n);
}

/* @p rounds compactions of five turns each, from turn *@p turn, summaries
 * named from @p first. */
static void compact_rounds(int64_t conv, int *turn, int first, int rounds) {
   static char bufs[16][15100];
   char q[8], a[8], name[16];
   for (int k = first; k < first + rounds; k++) {
      for (int i = 0; i < 5; i++, (*turn)++) {
         snprintf(q, sizeof(q), "Q%d", *turn);
         snprintf(a, sizeof(a), "A%d", *turn);
         run_turn(conv, q, a, "P");
      }
      snprintf(q, sizeof(q), "Q%d", *turn);
      snprintf(a, sizeof(a), "A%d", *turn);
      (*turn)++;
      snprintf(name, sizeof(name), "Leaf%d.", k + 1);
      compacting_turn(conv, q, a, big_summary(bufs[k % 16], name));
   }
}

/* The leaf that puts the stack over its budget condenses its oldest four
 * leaves into one node a depth above, over their span, its children linked to
 * it; live and reloaded alike, before, after, and again after a restart (a
 * history loaded from the database condensing in turn). */
static void test_condensing_replaces_the_oldest_leaves(void) {
   const int64_t conv = db_open_conv();
   atomic_store(&s->history_conversation_id, conv);
   s_condensed = "Condensed.";
   s_condense_calls = 0;
   int turn = 1;
   compact_rounds(conv, &turn, 0, 4);
   TEST_ASSERT_EQUAL_INT(0, s_condense_calls);
   assert_stack_reloads(conv, 4);
   summary_node_t *leaves = NULL;
   int n_leaves = 0;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, summary_node_active_stack(conv, &leaves, &n_leaves));

   compact_rounds(conv, &turn, 4, 1);
   TEST_ASSERT_EQUAL_INT(1, s_condense_calls);
   TEST_ASSERT_NOT_NULL(strstr(s_condense_input, "Leaf1."));
   TEST_ASSERT_NOT_NULL(strstr(s_condense_input, "Leaf4."));
   TEST_ASSERT_NULL(strstr(s_condense_input, "Leaf5."));
   assert_stack_reloads(conv, 2);
   summary_node_t *stack = NULL;
   int n = 0;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, summary_node_active_stack(conv, &stack, &n));
   TEST_ASSERT_EQUAL_INT(1, stack[0].depth);
   TEST_ASSERT_EQUAL_INT64(leaves[0].msg_id_start, stack[0].msg_id_start);
   TEST_ASSERT_EQUAL_INT64(leaves[3].msg_id_end, stack[0].msg_id_end);
   char label[96];
   snprintf(label, sizeof(label), "[Summary \xC2\xB7 messages %lld-%lld \xC2\xB7 ",
            (long long)leaves[0].msg_id_start, (long long)leaves[3].msg_id_end);
   TEST_ASSERT_EQUAL_INT_MESSAGE(0, strncmp(stack[0].summary_text, label, strlen(label)),
                                 stack[0].summary_text);
   TEST_ASSERT_NOT_NULL(strstr(stack[0].summary_text, "]\nCondensed."));
   TEST_ASSERT_EQUAL_INT(0, stack[1].depth);
   for (int i = 0; i < n_leaves; i++) {
      summary_node_t child = { 0 };
      TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, summary_node_get(leaves[i].id, &child));
      TEST_ASSERT_EQUAL_INT64(stack[0].id, child.superseded_by);
      summary_node_free(&child);
   }
   summary_nodes_free(leaves, n_leaves);

   /* A restart: the history is the conversation's, loaded. */
   conversation_t c = { 0 };
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_get(conv, s_user, &c));
   struct json_object *loaded = memory_history_request_context(conv, s_user,
                                                               c.context_watermark_msg_id, NULL,
                                                               NULL);
   TEST_ASSERT_NOT_NULL(loaded);
   json_object_put(s->conversation_history);
   s->conversation_history = loaded;
   compact_rounds(conv, &turn, 5, 4);
   TEST_ASSERT_EQUAL_INT(2, s_condense_calls);
   TEST_ASSERT_NULL(strstr(s_condense_input, "Leaf1.")); /* the next four leaves */
   TEST_ASSERT_NOT_NULL(strstr(s_condense_input, "Leaf5."));
   assert_stack_reloads(conv, 3);
   summary_node_t *after = NULL;
   int k = 0;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, summary_node_active_stack(conv, &after, &k));
   TEST_ASSERT_EQUAL_INT64(stack[0].id, after[0].id);
   TEST_ASSERT_EQUAL_INT(1, after[1].depth);
   TEST_ASSERT_EQUAL_INT64(stack[1].msg_id_start, after[1].msg_id_start); /* from Leaf5 */
   summary_nodes_free(after, k);
   summary_nodes_free(stack, n);
   s_condensed = NULL;
   atomic_store(&s->history_conversation_id, 0);
   db_close();
}

/* Condensing fails: the leaf applies all the same, the stack over its budget
 * until the next compaction; live and reloaded alike. */
static void test_a_failed_condensing_still_applies_the_leaf(void) {
   const int64_t conv = db_open_conv();
   atomic_store(&s->history_conversation_id, conv);
   s_condensed = NULL;
   s_condense_calls = 0;
   int turn = 1;
   compact_rounds(conv, &turn, 0, 5);
   TEST_ASSERT_EQUAL_INT(1, s_condense_calls);
   assert_stack_reloads(conv, 5);
   atomic_store(&s->history_conversation_id, 0);
   db_close();
}


/* Four leaves, then a fifth made ahead whose leaf condenses the stack: ready,
 * not applied yet (the turn's question saved, *@p turn the next). */
static void ready_to_condense(int64_t conv, int *turn) {
   static char buf[15100];
   compact_rounds(conv, turn, 0, 4);
   char q[8], a[8];
   for (int i = 0; i < 5; i++, (*turn)++) {
      snprintf(q, sizeof(q), "Q%d", *turn);
      snprintf(a, sizeof(a), "A%d", *turn);
      run_turn(conv, q, a, "P");
   }
   snprintf(q, sizeof(q), "Q%d", (*turn)++);
   add("user", q);
   save_question(conv, count() - 1);
   s_over = true;
   s_summary = big_summary(buf, "Leaf5.");
   compact_ahead();
   TEST_ASSERT_EQUAL_INT(COMPACTION_READY, atomic_load(&s->compaction.state));
   TEST_ASSERT_EQUAL_INT(1, s->compaction.n_condensed);
}

/* The seam of a summary made ahead, as a turn's begins. */
static void apply_seam(void) {
   composed_prompt_t cp = sectioned("P", "R", "U");
   session_prefix_apply_turn(s, &cp, NULL);
   composed_prompt_free(&cp);
   s_over = false;
}

/* Every node of @p conv's active stack (@p expect of them) a leaf. */
static void assert_all_leaves(int64_t conv, int expect) {
   assert_stack_reloads(conv, expect);
   summary_node_t *stack = NULL;
   int n = 0;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, summary_node_active_stack(conv, &stack, &n));
   for (int i = 0; i < n; i++) {
      TEST_ASSERT_EQUAL_INT(0, stack[i].depth);
   }
   summary_nodes_free(stack, n);
}

/* A turn that summarizes first at the hard threshold makes its leaf alone
 * (the user waits on it), the stack over its budget; the next compaction
 * ahead condenses it. */
static void test_a_summary_first_leaves_condensing_to_the_next(void) {
   const int64_t conv = db_open_conv();
   atomic_store(&s->history_conversation_id, conv);
   s_condensed = "Condensed.";
   s_condense_calls = 0;
   int turn = 1;
   compact_rounds(conv, &turn, 0, 4);
   static char buf[15100];
   char q[8], a[8];
   for (int i = 0; i < 5; i++, turn++) {
      snprintf(q, sizeof(q), "Q%d", turn);
      snprintf(a, sizeof(a), "A%d", turn);
      run_turn(conv, q, a, "P");
   }
   snprintf(q, sizeof(q), "Q%d", turn);
   snprintf(a, sizeof(a), "A%d", turn++);
   add("user", q);
   save_question(conv, count() - 1);
   s_over = true;
   s_summary = big_summary(buf, "Leaf5.");
   session_compaction_prepare(s, 0);
   TEST_ASSERT_EQUAL_INT(COMPACTION_READY, atomic_load(&s->compaction.state));
   TEST_ASSERT_EQUAL_INT(0, s->compaction.n_condensed);
   apply_seam();
   add_saved(conv, "assistant", a);
   TEST_ASSERT_EQUAL_INT(0, s_condense_calls);
   assert_all_leaves(conv, 5);

   compact_rounds(conv, &turn, 5, 1);
   TEST_ASSERT_EQUAL_INT(1, s_condense_calls);
   assert_stack_reloads(conv, 3);
   s_condensed = NULL;
   atomic_store(&s->history_conversation_id, 0);
   db_close();
}

/* A background job never compacts ahead (no turn of its runs the trigger): a
 * summary it makes at the hard threshold condenses the stack there, or the
 * stack would only grow. */
static void test_a_job_condenses_when_it_summarizes_first(void) {
   const int64_t conv = db_open_conv();
   atomic_store(&s->history_conversation_id, conv);
   s_condensed = "Condensed.";
   s_condense_calls = 0;
   int turn = 1;
   compact_rounds(conv, &turn, 0, 4);
   s->type = SESSION_TYPE_JOB;
   static char buf[15100];
   char q[8], a[8];
   for (int i = 0; i < 5; i++, turn++) {
      snprintf(q, sizeof(q), "Q%d", turn);
      snprintf(a, sizeof(a), "A%d", turn);
      run_turn(conv, q, a, "P");
   }
   snprintf(q, sizeof(q), "Q%d", turn);
   snprintf(a, sizeof(a), "A%d", turn++);
   add("user", q);
   save_question(conv, count() - 1);
   s_over = true;
   s_summary = big_summary(buf, "Leaf5.");
   compact_ahead(); /* the trigger: nothing for a job */
   TEST_ASSERT_EQUAL_INT(COMPACTION_IDLE, atomic_load(&s->compaction.state));
   session_compaction_prepare(s, 0);
   TEST_ASSERT_EQUAL_INT(COMPACTION_READY, atomic_load(&s->compaction.state));
   TEST_ASSERT_EQUAL_INT(1, s->compaction.n_condensed);
   TEST_ASSERT_EQUAL_INT(1, s_condense_calls);
   apply_seam();
   add_saved(conv, "assistant", a);
   assert_stack_reloads(conv, 2);
   s_condensed = NULL;
   atomic_store(&s->history_conversation_id, 0);
   db_close();
}

/* A label made again at the seam (rows of its range saved meanwhile): the
 * node the stack was condensed into leaves the leaf out (its children are as
 * they were), so it applies with the leaf. */
static void test_a_relabelled_leaf_keeps_condensing_that_left_it_out(void) {
   const int64_t conv = db_open_conv();
   atomic_store(&s->history_conversation_id, conv);
   s_condensed = "Condensed.";
   s_condense_calls = 0;
   int turn = 1;
   ready_to_condense(conv, &turn);
   s->compaction.label.last_id = s->compaction.label.first_id;
   apply_seam();
   add_saved(conv, "assistant", "A");
   assert_stack_reloads(conv, 2);
   s_condensed = NULL;
   atomic_store(&s->history_conversation_id, 0);
   db_close();
}

/* A label made again at the seam: a node condensed over the leaf summarized
 * its old label, so the leaf applies alone and the stack waits for the next
 * compaction. */
static void test_a_relabelled_leaf_drops_condensing_over_it(void) {
   const int64_t conv = db_open_conv();
   atomic_store(&s->history_conversation_id, conv);
   static char condensed[15100];
   s_condensed = big_summary(condensed, "Condensed.");
   s_condense_calls = 0;
   int turn = 1;
   /* Four leaves condensed with the fifth, then two more: a full node and
    * three leaves, under the budget. */
   compact_rounds(conv, &turn, 0, 7);
   TEST_ASSERT_EQUAL_INT(1, s_condense_calls);
   assert_stack_reloads(conv, 4);
   /* The next leaf puts it over: its four leaves, the new one among them. */
   static char buf[15100];
   char q[8], a[8];
   for (int i = 0; i < 5; i++, turn++) {
      snprintf(q, sizeof(q), "Q%d", turn);
      snprintf(a, sizeof(a), "A%d", turn);
      run_turn(conv, q, a, "P");
   }
   snprintf(q, sizeof(q), "Q%d", turn++);
   add("user", q);
   save_question(conv, count() - 1);
   s_over = true;
   s_summary = big_summary(buf, "Leaf8.");
   compact_ahead();
   TEST_ASSERT_EQUAL_INT(COMPACTION_READY, atomic_load(&s->compaction.state));
   TEST_ASSERT_EQUAL_INT(1, s->compaction.n_condensed);
   TEST_ASSERT_EQUAL_INT(1, s->compaction.condensed[0].at);
   s->compaction.label.last_id = s->compaction.label.first_id;
   apply_seam();
   TEST_ASSERT_EQUAL_INT(0, s->compaction.n_condensed);
   TEST_ASSERT_NULL(s->compaction.condensed);
   add_saved(conv, "assistant", "A");
   assert_stack_reloads(conv, 5);
   s_condensed = NULL;
   atomic_store(&s->history_conversation_id, 0);
   db_close();
}

/* The stack changed while the runner condensed it (not the count it read):
 * the leaf applies alone, live and stored. */
static void test_a_changed_stack_applies_the_leaf_alone(void) {
   const int64_t conv = db_open_conv();
   atomic_store(&s->history_conversation_id, conv);
   s_condensed = "Condensed.";
   s_condense_calls = 0;
   int turn = 1;
   ready_to_condense(conv, &turn);
   s->compaction.condensed_base = 3; /* as if it read a stack of three */
   apply_seam();
   TEST_ASSERT_NULL(s->compaction.condensed);
   add_saved(conv, "assistant", "A");
   assert_all_leaves(conv, 5);
   s_condensed = NULL;
   atomic_store(&s->history_conversation_id, 0);
   db_close();
}

/* A leaf a later compaction's watermark is already past is not recorded, and
 * neither are the nodes condensed with it: they would replace nodes they
 * never summarized. */
static void test_a_leaf_past_the_watermark_takes_its_condensing(void) {
   const int64_t conv = db_open_conv();
   atomic_store(&s->history_conversation_id, conv);
   int turn = 1;
   compact_rounds(conv, &turn, 0, 2);
   summary_node_t *stack = NULL;
   int n = 0;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, summary_node_active_stack(conv, &stack, &n));
   TEST_ASSERT_EQUAL_INT(2, n);
   const conv_compaction_save_t cps[] = {
      { .summary = "[Summary]\nLate.",
        .first_id = stack[0].msg_id_start,
        .last_id = stack[0].msg_id_end },
      { .summary = "[Summary]\nCondensed.",
        .first_id = stack[0].msg_id_start,
        .last_id = stack[1].msg_id_end,
        .depth = 1 },
   };
   const conv_turn_save_t save = { .compactions = cps, .n_compactions = 2 };
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_save_turn(conv, s_user, &save, NULL));
   summary_node_t *after = NULL;
   int k = 0;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, summary_node_active_stack(conv, &after, &k));
   TEST_ASSERT_EQUAL_INT(2, k);
   for (int i = 0; i < k; i++) {
      TEST_ASSERT_EQUAL_INT64(stack[i].id, after[i].id);
      TEST_ASSERT_EQUAL_INT(0, after[i].depth);
   }
   summary_nodes_free(after, k);
   summary_nodes_free(stack, n);
   atomic_store(&s->history_conversation_id, 0);
   db_close();
}

/* A voice surface (saved whole, no row ids yet) condenses live: the stack's
 * entries replaced, labelled with its leaves' dates, and its nodes kept for
 * the voice save over the messages their children took out. */
static void test_a_voice_surface_condenses_live(void) {
   s->type = SESSION_TYPE_DAP2;
   s->created_at = time(NULL) - 60;
   s_condensed = "Condensed.";
   s_condense_calls = 0;
   static char bufs[5][15100];
   char q[8], a[8], name[16];
   int turn = 1;
   for (int k = 0; k < 5; k++) {
      for (int i = 0; i < 3; i++, turn++) {
         snprintf(q, sizeof(q), "Q%d", turn);
         snprintf(a, sizeof(a), "A%d", turn);
         add("user", q);
         add("assistant", a);
      }
      snprintf(name, sizeof(name), "Leaf%d.", k + 1);
      add("user", "Qn");
      s_over = true;
      s_summary = big_summary(bufs[k], name);
      compact_ahead();
      TEST_ASSERT_EQUAL_INT(COMPACTION_READY, atomic_load(&s->compaction.state));
      pthread_mutex_lock(&s->history_mutex);
      session_compaction_commit_t out;
      TEST_ASSERT_TRUE(session_compaction_apply_locked(s, s->conversation_history, &out));
      pthread_mutex_unlock(&s->history_mutex);
      TEST_ASSERT_EQUAL_INT(k == 4 ? 1 : 0, out.n_condensed);
      session_compaction_commit_free(&out);
      s_over = false;
      add("assistant", "An");
   }
   TEST_ASSERT_EQUAL_INT(1, s_condense_calls);
   llm_summary_entry_t *entries = NULL;
   TEST_ASSERT_EQUAL_INT(2, stack_of(s->conversation_history, &entries));
   TEST_ASSERT_EQUAL_INT(1, entries[0].depth);
   TEST_ASSERT_EQUAL_INT64(0, entries[0].last);
   TEST_ASSERT_TRUE(entries[0].from > 0 && entries[0].until >= entries[0].from);
   TEST_ASSERT_EQUAL_INT(0, strncmp(entries[0].text, "[Summary \xC2\xB7 ", 11));
   TEST_ASSERT_NULL(strstr(entries[0].text, "messages"));
   TEST_ASSERT_NOT_NULL(strstr(entries[0].text, "]\nCondensed."));
   free(entries);
   const session_compaction_t *c = &s->compaction;
   TEST_ASSERT_EQUAL_INT(6, c->voice_node_count);
   for (int i = 0; i < 4; i++) {
      TEST_ASSERT_TRUE(c->voice_nodes[i].replaced);
   }
   TEST_ASSERT_FALSE(c->voice_nodes[4].replaced);
   TEST_ASSERT_EQUAL_INT(1, c->voice_nodes[5].depth);
   TEST_ASSERT_EQUAL_INT(c->voice_nodes[0].removed_from, c->voice_nodes[5].removed_from);
   TEST_ASSERT_EQUAL_INT(c->voice_nodes[3].removed_end, c->voice_nodes[5].removed_end);
   TEST_ASSERT_EQUAL_INT(c->voice_nodes[3].removed_end, c->voice_nodes[4].removed_from);
   s_condensed = NULL;
}

/* A voice surface compacted past the condensing threshold, then saved at its
 * idle save: the conversation reloads with the stack it ran on (texts and
 * heights), and a reload sends the bytes the live history did. */
static void test_a_condensed_voice_stack_reloads_as_it_ran(void) {
   (void)db_open_conv();
   s->type = SESSION_TYPE_DAP2;
   s->created_at = time(NULL) - 60;
   s_condensed = "Condensed.";
   static char bufs[5][15100];
   char q[8], a[8], name[16];
   int turn = 1;
   /* No system prompt: it is saved with the conversation, not as a row, and
    * a reload takes the session's. */
   for (int k = 0; k < 5; k++) {
      for (int i = 0; i < 3; i++, turn++) {
         snprintf(q, sizeof(q), "Q%d", turn);
         snprintf(a, sizeof(a), "A%d", turn);
         add("user", q);
         add("assistant", a);
      }
      snprintf(name, sizeof(name), "Leaf%d.", k + 1);
      add("user", "Qn");
      s_over = true;
      s_summary = big_summary(bufs[k], name);
      compact_ahead();
      TEST_ASSERT_EQUAL_INT(COMPACTION_READY, atomic_load(&s->compaction.state));
      pthread_mutex_lock(&s->history_mutex);
      session_compaction_commit_t out;
      TEST_ASSERT_TRUE(session_compaction_apply_locked(s, s->conversation_history, &out));
      pthread_mutex_unlock(&s->history_mutex);
      TEST_ASSERT_EQUAL_INT(k == 4 ? 1 : 0, out.n_condensed);
      session_compaction_commit_free(&out);
      s_over = false;
      add("assistant", "An");
   }
   llm_summary_entry_t *live = NULL;
   const int n_live = stack_of(s->conversation_history, &live);
   TEST_ASSERT_EQUAL_INT(2, n_live);
   char *live_wire = wire_of(s->conversation_history);
   char *texts[2] = { strdup(live[0].text), strdup(live[1].text) };
   const int depths[2] = { live[0].depth, live[1].depth };
   free(live);

   int64_t conv = 0;
   TEST_ASSERT_EQUAL_INT(0, session_save_voice_conversation(s, &conv));
   TEST_ASSERT_TRUE(conv > 0);
   conversation_t c = { 0 };
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, conv_db_get(conv, s_user, &c));
   struct json_object *reloaded = memory_history_request_context(conv, s_user,
                                                                 c.context_watermark_msg_id, NULL,
                                                                 NULL);
   TEST_ASSERT_NOT_NULL(reloaded);
   llm_summary_entry_t *again = NULL;
   TEST_ASSERT_EQUAL_INT(n_live, stack_of(reloaded, &again));
   for (int i = 0; i < n_live; i++) {
      TEST_ASSERT_EQUAL_STRING(texts[i], again[i].text);
      TEST_ASSERT_EQUAL_INT(depths[i], again[i].depth);
      free(texts[i]);
   }
   free(again);
   char *reload_wire = wire_of(reloaded);
   TEST_ASSERT_EQUAL_STRING(live_wire, reload_wire);
   free(live_wire);
   free(reload_wire);
   json_object_put(reloaded);
   s_condensed = NULL;
   db_close();
}

/* A model window under the supported minimum warns once per session. */
static void test_a_small_window_warns_once(void) {
   TEST_ASSERT_FALSE(session_compaction_note_window(s, LLM_COMPACTION_MIN_WINDOW));
   TEST_ASSERT_FALSE(session_compaction_note_window(s, 0));
   TEST_ASSERT_TRUE(session_compaction_note_window(s, 32768));
   TEST_ASSERT_FALSE(session_compaction_note_window(s, 32768));
   TEST_ASSERT_FALSE(session_compaction_note_window(s, 8192));
}

/* Two compactions one turn record saves (the first one's question was never
 * saved): a list, each leaf a node of its own, as the live stack holds them. */
static void test_two_unsaved_compactions_stay_two_leaves(void) {
   session_compaction_commit_t older = { .summary = strdup("[Summary]\nOne."), .span_start = 10 };
   session_compaction_commit_t newer = { .summary = strdup("[Summary]\nTwo."), .span_start = 20 };
   session_compaction_commit_merge(&newer, &older);
   TEST_ASSERT_EQUAL_STRING("[Summary]\nTwo.", newer.summary);
   TEST_ASSERT_NOT_NULL(newer.older);
   TEST_ASSERT_EQUAL_STRING("[Summary]\nOne.", newer.older->summary);
   TEST_ASSERT_EQUAL_INT64(10, newer.older->span_start);
   TEST_ASSERT_NULL(older.summary);
   session_compaction_commit_t none = { 0 };
   session_compaction_commit_merge(&none, &newer);
   TEST_ASSERT_EQUAL_STRING("[Summary]\nTwo.", none.summary);
   TEST_ASSERT_EQUAL_STRING("[Summary]\nOne.", none.older->summary);
   session_compaction_commit_free(&none);
   TEST_ASSERT_NULL(none.older);
}

/* A context message at the cut (ahead of the question the stack is on): the
 * next compaction still reads the stack, and adds its leaf beside it. */
static void test_a_context_message_at_the_cut_keeps_the_stack(void) {
   const int64_t conv = db_open_conv();
   atomic_store(&s->history_conversation_id, conv);
   char q[8], a[8];
   int turn = 1;
   for (int k = 0; k < 2; k++) {
      for (int i = 0; i < 5; i++, turn++) {
         snprintf(q, sizeof(q), "Q%d", turn);
         snprintf(a, sizeof(a), "A%d", turn);
         run_turn(conv, q, a, "P");
      }
      if (k == 1) {
         /* Where the messages start: a context message, then the question
          * the stack is on. */
         int start = 0;
         while (llm_history_role_is(at(start), "system")) {
            start++;
         }
         int holder = -1;
         TEST_ASSERT_TRUE(llm_history_summary_holder(s->conversation_history, 0, count(), &holder));
         TEST_ASSERT_EQUAL_INT(start, holder);
         struct json_object *ctx = json_object_new_object();
         json_object_object_add(ctx, "role", json_object_new_string("user"));
         json_object_object_add(ctx, "content", json_object_new_string("--- TURN CONTEXT ---"));
         llm_history_set_kind(ctx, MESSAGE_KIND_TURN_CONTEXT);
         TEST_ASSERT_TRUE(llm_history_insert(s->conversation_history, (size_t)start, ctx));
      }
      snprintf(q, sizeof(q), "Q%d", turn);
      snprintf(a, sizeof(a), "A%d", turn);
      turn++;
      compacting_turn(conv, q, a, k ? "Second." : "First.");
   }
   TEST_ASSERT_NOT_NULL(strstr(s_context, "First."));
   llm_summary_entry_t *entries = NULL;
   TEST_ASSERT_EQUAL_INT(2, stack_of(s->conversation_history, &entries));
   TEST_ASSERT_NOT_NULL(strstr(entries[0].text, "]\nFirst."));
   TEST_ASSERT_NOT_NULL(strstr(entries[1].text, "]\nSecond."));
   free(entries);
   summary_node_t *stack = NULL;
   int n = 0;
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, summary_node_active_stack(conv, &stack, &n));
   TEST_ASSERT_EQUAL_INT(2, n);
   summary_nodes_free(stack, n);
   atomic_store(&s->history_conversation_id, 0);
   db_close();
}

/* Rows of a summary's range saved after its label was made: at the seam the
 * label is made again to name them, and what is stored is what was sent. */
static void test_a_label_names_rows_saved_after_it_was_made(void) {
   const int64_t conv = db_open_conv();
   atomic_store(&s->history_conversation_id, conv);
   char q[8], a[8];
   for (int i = 1; i <= 5; i++) {
      snprintf(q, sizeof(q), "Q%d", i);
      snprintf(a, sizeof(a), "A%d", i);
      run_turn(conv, q, a, "P");
   }
   add("user", "Q6");
   save_question(conv, count() - 1);
   s_over = true;
   s_summary = "Late.";
   session_compaction_prepare(s, 0);
   TEST_ASSERT_EQUAL_INT(COMPACTION_READY, atomic_load(&s->compaction.state));
   /* As if its label was made before the range's last rows had ids. */
   const int64_t last = s->compaction.label.last_id;
   TEST_ASSERT_TRUE(last > s->compaction.label.first_id);
   s->compaction.label.last_id = s->compaction.label.first_id;
   free(s->compaction.summary);
   s->compaction.summary = strdup("[Summary]\nLate.");

   composed_prompt_t cp = sectioned("P", "R", "U");
   session_prefix_apply_turn(s, &cp, NULL);
   composed_prompt_free(&cp);
   s_over = false;

   summary_node_t node = { 0 };
   TEST_ASSERT_EQUAL_INT(AUTH_DB_SUCCESS, newest_node(conv, &node));
   char label[64];
   snprintf(label, sizeof(label), "[Summary \xC2\xB7 messages %lld-%lld \xC2\xB7 ",
            (long long)node.msg_id_start, (long long)last);
   TEST_ASSERT_EQUAL_INT_MESSAGE(0, strncmp(node.summary_text, label, strlen(label)),
                                 node.summary_text);
   TEST_ASSERT_NOT_NULL(strstr(node.summary_text, "]\nLate."));
   struct json_object *parts = json_object_object_get(at(1), "content");
   const char *sent = json_object_get_string(
       json_object_object_get(json_object_array_get_idx(parts, 0), "text"));
   TEST_ASSERT_NOT_NULL(strstr(sent, node.summary_text));
   summary_node_free(&node);
   atomic_store(&s->history_conversation_id, 0);
   db_close();
}


/* A summary ready (or none) is dropped, for the next compaction to start. */
static void drop_ready(void) {
   pthread_mutex_lock(&s->history_mutex);
   session_compaction_drop_locked(s);
   pthread_mutex_unlock(&s->history_mutex);
}

/* On Claude with compact_use_session, a leaf is made on the conversation's own
 * request while its cache is warm, built on the turn's thread: at a turn's end
 * in its tool loop's state, at its seam in the config it runs on.  Cold, or
 * when that gives no summary, it is made the usual way; another provider, or
 * a dedicated compaction model, never builds one. */
static void test_a_leaf_on_the_cached_prompt(void) {
   const int64_t conv = db_open_conv();
   for (int i = 0; i < 4; i++) {
      char q[8], a[8];
      snprintf(q, sizeof(q), "Q%d", i);
      snprintf(a, sizeof(a), "A%d", i);
      run_turn(conv, q, a, "P");
   }
   add("user", "Qn");
   save_question(conv, count() - 1);
   g_config.llm.compact_use_session = true;
   s_over = true;
   s_summary = "Made apart.";

   /* Warm, at a turn's end: the cached prompt's summary. */
   s_cached_warm = true;
   s_cached_reply = "On the cached prompt.";
   compact_ahead();
   TEST_ASSERT_EQUAL_INT(1, s_cached_builds);
   TEST_ASSERT_TRUE(s_cached_on_turn);
   TEST_ASSERT_EQUAL_INT(1, s_cached_sends);
   TEST_ASSERT_EQUAL_INT(0, s_summarize_calls);
   TEST_ASSERT_NOT_NULL(strstr(s->compaction.summary, "]\nOn the cached prompt."));
   drop_ready();

   /* Warm at a seam, no summary from it (a tool call, a refusal, ...): made apart. */
   s_cached_reply = NULL;
   session_compaction_prepare(s, 0);
   TEST_ASSERT_EQUAL_INT(2, s_cached_builds);
   TEST_ASSERT_FALSE(s_cached_on_turn);
   TEST_ASSERT_EQUAL_INT(2, s_cached_sends);
   TEST_ASSERT_EQUAL_INT(1, s_summarize_calls);
   TEST_ASSERT_EQUAL_INT(LLM_COMPACT_NORMAL, s_start_level);
   TEST_ASSERT_NOT_NULL(strstr(s->compaction.summary, "]\nMade apart."));
   drop_ready();

   /* Its L1 too long: made apart from L2, not L1 again. */
   s_cached_reply = "Too long.";
   s_cached_over = true;
   session_compaction_prepare(s, 0);
   TEST_ASSERT_EQUAL_INT(3, s_cached_sends);
   TEST_ASSERT_EQUAL_INT(2, s_summarize_calls);
   TEST_ASSERT_EQUAL_INT(LLM_COMPACT_AGGRESSIVE, s_start_level);
   drop_ready();
   s_cached_over = false;
   s_cached_reply = NULL;

   /* Cold: nothing is sent on it. */
   s_cached_warm = false;
   session_compaction_prepare(s, 0);
   TEST_ASSERT_EQUAL_INT(4, s_cached_builds);
   TEST_ASSERT_EQUAL_INT(3, s_cached_sends);
   TEST_ASSERT_EQUAL_INT(3, s_summarize_calls);
   drop_ready();

   /* A dedicated compaction model, or another provider: never built. */
   s_cached_warm = true;
   g_config.llm.compact_use_session = false;
   session_compaction_prepare(s, 0);
   drop_ready();
   g_config.llm.compact_use_session = true;
   s_provider = CLOUD_PROVIDER_OPENAI;
   session_compaction_prepare(s, 0);
   TEST_ASSERT_EQUAL_INT(4, s_cached_builds);
   TEST_ASSERT_EQUAL_INT(5, s_summarize_calls);
   db_close();
}

/* A turn after a switch summarizes on the prompt of the model switched from. */
static void test_a_switch_builds_with_the_old_model(void) {
   const int64_t conv = db_open_conv();
   for (int i = 0; i < 4; i++) {
      char q[8], a[8];
      snprintf(q, sizeof(q), "Q%d", i);
      snprintf(a, sizeof(a), "A%d", i);
      run_turn(conv, q, a, "P");
   }
   add("user", "Qn");
   save_question(conv, count() - 1);
   g_config.llm.compact_use_session = true;
   s_over = true;
   s_cached_warm = true;
   s_cached_reply = "On the old model's prompt.";
   session_llm_config_t from = { .type = LLM_CLOUD, .cloud_provider = CLOUD_PROVIDER_CLAUDE };
   snprintf(from.model, sizeof(from.model), "%s", "old-model");
   session_compaction_note_switch(s, &from);
   session_compaction_prepare(s, 0);
   TEST_ASSERT_EQUAL_STRING("old-model", s_cached_model);
   TEST_ASSERT_NOT_NULL(strstr(s->compaction.summary, "]\nOn the old model's prompt."));
   db_close();
}


int main(void) {
   test_tmp_path(TEST_DB, sizeof(TEST_DB), "dawn_test_session_compaction.db");
   UNITY_BEGIN();
   RUN_TEST(test_each_compaction_adds_a_leaf);
   RUN_TEST(test_two_unsaved_compactions_stay_two_leaves);
   RUN_TEST(test_condensing_replaces_the_oldest_leaves);
   RUN_TEST(test_a_failed_condensing_still_applies_the_leaf);
   RUN_TEST(test_a_summary_first_leaves_condensing_to_the_next);
   RUN_TEST(test_a_job_condenses_when_it_summarizes_first);
   RUN_TEST(test_a_relabelled_leaf_keeps_condensing_that_left_it_out);
   RUN_TEST(test_a_relabelled_leaf_drops_condensing_over_it);
   RUN_TEST(test_a_changed_stack_applies_the_leaf_alone);
   RUN_TEST(test_a_leaf_past_the_watermark_takes_its_condensing);
   RUN_TEST(test_a_voice_surface_condenses_live);
   RUN_TEST(test_a_condensed_voice_stack_reloads_as_it_ran);
   RUN_TEST(test_a_small_window_warns_once);
   RUN_TEST(test_a_context_message_at_the_cut_keeps_the_stack);
   RUN_TEST(test_a_label_names_rows_saved_after_it_was_made);
   RUN_TEST(test_a_leaf_on_the_cached_prompt);
   RUN_TEST(test_a_switch_builds_with_the_old_model);
   return UNITY_END();
}
