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
 * Background-job worker (background-jobs Phase 1).  See job_worker.h.
 *
 * Layer-2 only: persists directly through conv_db (no WebUI callback), so the
 * whole dispatch/worker stays inside Layer 2 (arch-MED-4).  Reuses the shared
 * Layer-1 dispatch (core_text_input_dispatch) — the same path the WebUI and
 * messaging workers use — so a job runs an identical add-user-msg -> persist ->
 * focus-inject -> tool-loop sequence, just with no audio and a job-scoped
 * persist hook.
 */

#include "core/job_worker.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "auth/auth_db.h"
#include "auth/auth_db_conv_prefix.h" /* conv_db_retract_envelope */
#include "auth/auth_db_messages.h"
#include "core/conv_event.h"
#include "core/event_payload.h"
#include "core/job_dispatch.h"
#include "core/job_manager.h"
#include "core/session_manager.h"
#include "core/text_input_dispatch.h"
#include "dawn_error.h"
#include "llm/llm_interface.h"
#include "llm/llm_selection.h"
#include "llm/llm_turn_blocks.h"
#include "logging.h"
#include "memory/memory_history_loader.h"
#include "prompts.h"

/* Work item handed to the detached worker thread. */
typedef struct {
   int user_id;
   int64_t conv_id;
   char *goal;  /* owned; freed by the worker */
   bool resume; /* re-dispatch of an interrupted/failed job (history hydrated) */
} job_work_t;

/* Continuation turns a job may take after its context fills (each compacts the
 * history first); its runtime reap bounds it too. */
#define JOB_CONTINUATIONS_MAX 8

/* Tool steps a job's turn may take before its answer.  A turn someone waits on
 * keeps LLM_TOOLS_MAX_ITERATIONS; a job is a task asked for at length (a deep
 * dive through a code project took over 16 steps), and nobody waits on it. */
#define JOB_TOOL_STEPS 25

static void job_worker_run(job_work_t *work) {
   session_t *s = NULL;
   /* The LLM stored when the job was spawned, applied below for every run. */
   session_llm_config_t llm;
   if (job_selection_load(work->conv_id, work->user_id, &llm) != AUTH_DB_SUCCESS) {
      job_manager_set_terminal(work->conv_id, work->user_id, "failed",
                               "couldn't read the job's model", time(NULL), 0);
      job_manager_mark_dirty();
      OLOG_WARNING("job_worker: could not read conv %lld's model", (long long)work->conv_id);
      return;
   }
   int rc = job_manager_begin(work->user_id, work->conv_id, job_provider_for(&llm), &s);
   if (rc != JOB_MGR_OK) {
      /* The tool checks caps before creating the row, but guard the race. */
      const char *err = (rc == JOB_MGR_CAP_GLOBAL || rc == JOB_MGR_CAP_PROVIDER ||
                         rc == JOB_MGR_CAP_USER)
                            ? "job capacity reached"
                            : "failed to start job";
      job_manager_set_terminal(work->conv_id, work->user_id, "failed", err, time(NULL), 0);
      job_manager_mark_dirty(); /* let the monitor notify this failure */
      OLOG_WARNING("job_worker: could not start job conv %lld (rc=%d)", (long long)work->conv_id,
                   rc);
      return;
   }

   /* Claim the row.  Losing means it left 'queued' while this detached thread
    * was waiting to be scheduled — a cancel retired it, so the turn must not
    * run.  Release the slot and leave the terminal row exactly as the canceller
    * wrote it (it already emitted the frame and marked the notice fired). */
   if (conv_db_job_set_running(work->conv_id, time(NULL)) != AUTH_DB_SUCCESS) {
      OLOG_INFO("job_worker: conv %lld left 'queued' before start (cancelled) — standing down",
                (long long)work->conv_id);
      job_manager_end(s);
      return;
   }
   session_set_llm_config(s, &llm);
   session_set_turn_step_cap(s, JOB_TOOL_STEPS);
   /* queued -> running is a state change WITHIN the active set, so it changes no
    * count — but without it a watcher's row reads 'queued' with started_at 0 for
    * the job's whole runtime, and an elapsed timer computed off that renders
    * 1970.  Single-owner: from here on the worker owns this row's transitions. */
   job_update_emit(work->conv_id, work->user_id);
   OLOG_INFO("job_worker: running job conv %lld (session %u, user %d)", (long long)work->conv_id,
             s->session_id, work->user_id);

   /* A resumed job continues an existing transcript, so hydrate it before
    * dispatching — without this the model sees only JOB_RESUME_DIRECTIVE and
    * "continue from where you left off" refers to nothing.  Same seam
    * reinvoke_run_detached uses.
    *
    * An EMPTY transcript means the job never dispatched at all — it was refused
    * at the capacity gate, or its worker failed to start — so there is nothing
    * to continue: this is a first run, not a resume.  Send the stored goal
    * instead of the directive.  Getting this wrong is not cosmetic: sending
    * "continue where you left off" into an empty conversation produced a
    * confident non-answer, marked the job `done`, and — because `done` is not
    * resumable — destroyed the retry.  Observed live on conv 970, which is why
    * v74 made the goal durable at creation. */
   bool continued = false; /* a resume carrying on a restored transcript */
   if (work->resume) {
      size_t restored = 0;
      /* Read before the load: the turn's catch-up pulls what lands after. */
      conv_sync_point_t at;
      const bool at_ok = conv_db_sync_point_get(work->conv_id, work->user_id, &at) ==
                         AUTH_DB_SUCCESS;
      struct json_object *hist = memory_history_load_for_llm(work->conv_id, work->user_id,
                                                             &restored);
      if (hist != NULL && restored > 0) {
         session_replace_history_at(s, hist, work->conv_id, work->user_id, at_ok ? &at : NULL);
         continued = true;
         OLOG_INFO("job_worker: resuming conv %lld with %zu bytes of history — continuing",
                   (long long)work->conv_id, restored);
      } else {
         if (hist != NULL) {
            json_object_put(hist);
         }
         /* job_worker_resume() refuses to claim a transcript-less row without a
          * goal, so this swap always has something to send. */
         char *goal = NULL;
         if (conv_db_job_get_goal(work->conv_id, work->user_id, &goal) == AUTH_DB_SUCCESS &&
             goal != NULL) {
            free(work->goal);
            work->goal = goal;
            OLOG_INFO("job_worker: conv %lld never ran — restarting from its goal",
                      (long long)work->conv_id);
         } else {
            OLOG_WARNING("job_worker: resume of conv %lld has neither history nor a goal",
                         (long long)work->conv_id);
         }
      }

      /* Durable boundary marker in the event stream: without it a tailer sees
       * complete{interrupted} → status{generating} → fresh tool_calls with nothing
       * marking the restart, and the transcript renderer (CP4b) would not draw
       * the restart at all.  The directive itself is sent as an envelope (below):
       * a `user` turn to the provider, request context everywhere else, so no
       * transcript shows it as something the user typed. */
      struct json_object *pj = json_object_new_object();
      char *payload = NULL;
      if (pj != NULL) {
         json_object_object_add(pj, "continued", json_object_new_boolean(continued));
         const char *rendered = json_object_to_json_string_ext(pj, JSON_C_TO_STRING_PLAIN);
         if (rendered != NULL) {
            payload = strdup(rendered);
         }
         json_object_put(pj);
      }
      conv_event_emit(work->conv_id, work->user_id, CONV_EVENT_RESUME, payload);
   }

   /* Persist tool iterations to the job conversation for the whole (synchronous)
    * dispatch; pctx is stack-scoped and the hook fires on THIS thread. */
   job_persist_ctx_t pctx = { work->conv_id, work->user_id };
   session_set_tool_persist_hook(s, job_dispatch_tool_persist_cb, &pctx);
   /* Same iteration-boundary hook the WebUI turn uses: seals the streaming bubble at
    * each tool boundary so a viewer sees the final answer open BELOW the last tool
    * (webui_send_stream_end fans out to viewers for a job session).  Headless with no
    * viewer, it's a cheap no-op. */
   session_set_tool_iteration_hook(s, webui_tool_iteration_cb, NULL);

   text_input_dispatch_opts_t opts = {
      .conversation_id = work->conv_id, /* persist the goal (user msg) to the job conv */
      /* A continued resume's JOB_RESUME_DIRECTIVE is DAWN's words, not the
       * user's: saved and replayed as request context.  A resume that restarts
       * from the stored goal sends the user's goal, an ordinary question. */
      .question_kind = continued ? MESSAGE_KIND_ENVELOPE : MESSAGE_KIND_NONE,
      .auth_user_id = work->user_id,
      .sentence_cb = NULL, /* no TTS — text-only job */
      .sentence_userdata = NULL,
      .on_user_msg_added = NULL,
      .user_msg_added_ctx = NULL,
      .channel_hint = NULL,
   };
   /* An LLM that can't run: the job fails with the reason, which its notice shows. */
   char refusal[LLM_SELECTION_REASON_MAX];
   opts.refusal = refusal;
   opts.refusal_len = sizeof(refusal);
   /* First run: frame the goal with the deliverable contract so the answer comes
    * back as the final message, not saved off as a document.  A resume already
    * carries this — its restored history holds the framed first turn, and it gets
    * JOB_RESUME_DIRECTIVE.  The durable job_goal column (panel display) stays clean. */
   char *framed_goal = NULL;
   const char *dispatch_text = work->goal;
   if (!work->resume && work->goal != NULL) {
      size_t need = strlen(JOB_DELIVERABLE_DIRECTIVE) + strlen(work->goal) + 1;
      framed_goal = malloc(need);
      if (framed_goal != NULL) {
         snprintf(framed_goal, need, "%s%s", JOB_DELIVERABLE_DIRECTIVE, work->goal);
         dispatch_text = framed_goal;
      }
   }
   s->last_finish_reason[0] =
       '\0'; /* clear before dispatch — pooled session may hold a stale reason */
   /* The turn belongs to the job conversation (compaction watermark, context
    * expansion and focus read it from the turn, like every other surface). */
   session_turn_begin(s, work->conv_id, work->user_id);
   atomic_store(&s->turn_overflowed, false);
   char *response = core_text_input_dispatch(s, dispatch_text, &opts);
   /* A turn that filled its context closed to go on in another, whose seam
    * compacts the history (session_compaction.h): DAWN's own question, saved as
    * an envelope, not as something the user said. */
   for (int turns = 0; atomic_exchange(&s->turn_overflowed, false) &&
                       turns < JOB_CONTINUATIONS_MAX && !atomic_load(&s->cancel_requested);
        turns++) {
      OLOG_INFO("job_worker: job conv %lld filled its context; continuing (%d)",
                (long long)work->conv_id, turns + 1);
      free(response);
      json_object_put(session_take_reply_blocks(s));
      session_turn_end(s);
      session_turn_begin(s, work->conv_id, work->user_id);
      text_input_dispatch_opts_t more = opts;
      more.question_kind = MESSAGE_KIND_ENVELOPE;
      const unsigned compacted_before = atomic_load(&s->compaction.applied);
      response = core_text_input_dispatch(s, JOB_CONTINUE_DIRECTIVE, &more);
      if (atomic_load(&s->turn_overflowed) &&
          atomic_load(&s->compaction.applied) == compacted_before) {
         /* Its seam found nothing to summarize: another turn would fill the
          * same context again. */
         OLOG_WARNING("job_worker: job conv %lld fills its context and can't be compacted; "
                      "stopping",
                      (long long)work->conv_id);
         atomic_store(&s->turn_overflowed, false);
         break;
      }
   }
   /* The reply's own blocks.  The turn stays open until the answer is saved,
    * so the row is written while the turn is this one. */
   struct json_object *reply_blocks = session_take_reply_blocks(s);
   free(framed_goal);
   session_set_tool_persist_hook(s, NULL, NULL);
   session_set_tool_iteration_hook(s, NULL, NULL);

   /* Item 1: the tool loop stashes the final turn's finish_reason on the session.
    * A job whose final turn hit the output-token cap ('max_tokens'/'length') did
    * NOT produce a complete answer — flag it so it isn't reported as a clean done
    * and the reinjected result tells the parent it was cut off. */
   bool truncated = (strcmp(s->last_finish_reason, "max_tokens") == 0 ||
                     strcmp(s->last_finish_reason, "length") == 0);

   time_t now = time(NULL);

   /* Disposition. Resolve the three authoritative signals up front via the shared
    * helper (job_disposition_signals): `user_cancelled` (a human asked to stop —
    * race-free because job_manager_cancel() sets it under the pool lock BEFORE
    * raising cancel_requested, and claim_reaped reads it under the same lock; keying
    * on the bare cancel_requested snapshot instead once filed real Cancels/Ctrl+C as
    * "failed: no response", conv 1038), `reaped` (the runtime deadline fired;
    * claim_reaped also stops the reap clock so nothing re-flags this job mid-
    * teardown), and `shutdown_stop` (the daemon pulled the rug). The mapping to
    * status strings below stays job_worker-specific — it keys 'done' on a produced
    * answer, which research_worker (no answer) does not. */
   bool user_cancelled = false, reaped = false, shutdown_stop = false;
   job_disposition_signals(s, &user_cancelled, &reaped, &shutdown_stop);
   bool have_answer = (response != NULL && response[0] != '\0');

   /* Persist a produced answer no matter how the turn ended. A job that finished
    * microseconds before its deadline, or just as the user hit cancel, did the
    * work — throwing it away is never the right outcome, and it stays reachable
    * via `job status` even when the disposition below suppresses a notification.
    *
    * Capture the row id: the `complete` event carries it as final_message_id so a
    * tailer can correlate the disposition with the answer body it already
    * received via message_appended (§6.2). */
   /* Item 1: if the final turn hit the output cap, mark the answer incomplete
    * BEFORE the dedup comparison below, so the marker is part of both the dedup key
    * and the persisted + reinjected text.  Gating this on the dedup result (as it
    * was) dropped the marker whenever the row was already on disk, letting a
    * truncated job reinject/observe as if it were complete (PR #24 review). */
   if (have_answer && truncated) {
      static const char *const NOTICE =
          "\n\n[Note: this background job reached the output length limit and was cut off before "
          "finishing — the result above may be incomplete.]";
      size_t need = strlen(response) + strlen(NOTICE) + 1;
      char *aug = malloc(need);
      if (aug != NULL) {
         snprintf(aug, need, "%s%s", response, NOTICE);
         free(response);
         response = aug;
      }
   }

   /* Dedup by content: if the last assistant row already equals this answer (now
    * including any truncation marker), the work is on disk — don't write it (or
    * notify) a second time.  The primary duplicate source (a live viewer's client
    * save) is blocked upstream in handle_save_message; this guards the residual
    * (a final answer that repeats a prior tool-bearing turn's text). */
   bool already_persisted = false;
   if (have_answer) {
      char *last = NULL;
      if (conv_db_job_last_assistant_text(work->conv_id, work->user_id, &last) == AUTH_DB_SUCCESS &&
          last != NULL && strcmp(last, response) == 0) {
         already_persisted = true;
      }
      free(last);
   }

   /* Saved with the reply's blocks, so a resume replays the answer as the model
    * produced it.  A truncation notice is DAWN's, not the model's: the blocks keep
    * the model's text. */
   int64_t final_msg_id = 0;
   if (have_answer && !already_persisted) {
      char *stored = llm_turn_blocks_answer_stored(reply_blocks);
      const conv_message_row_t row = { .role = "assistant",
                                       .content = response,
                                       .llm_blocks = stored };
      if (conv_db_add_row(work->conv_id, work->user_id, &row, &final_msg_id) != AUTH_DB_SUCCESS) {
         OLOG_WARNING("job_worker: failed to persist final answer to conv %lld",
                      (long long)work->conv_id);
         final_msg_id = 0;
      }
      free(stored);
   }
   json_object_put(reply_blocks);
   reply_blocks = NULL;
   /* §6.3: hand the ANSWER BODY to event-only consumers.  Without this a TUI
    * tailing this job sees every step and then never learns the conclusion.  Skip
    * when the row was already persisted (item 2) — the body is already on the stream. */
   if (have_answer && !already_persisted) {
      /* A user watching this job streams the answer via the conversation-tagged
       * fan-out on session `s`; stamp its stream_id so the watcher adopts rather
       * than double-renders (0 would re-render). Reasoning capture is Phase 1. */
      conv_event_notify_message_appended(work->conv_id, work->user_id, final_msg_id, "assistant",
                                         response, NULL, atomic_load(&s->current_stream_id));
   }
   /* A resume that produced nothing takes its directive back (and the context
    * sent with it), so failed resumes don't pile up copies the next one replays.
    * Kept when anything was saved after it (a tool exchange: work the next
    * attempt sees).  The job session's own history ends with it. */
   if (continued && !have_answer) {
      const int64_t envelope = session_turn_envelope_id(s);
      if (envelope > 0 &&
          conv_db_retract_envelope(work->conv_id, work->user_id, envelope) == AUTH_DB_SUCCESS) {
         OLOG_INFO("job_worker: took back the unanswered directive of conv %lld",
                   (long long)work->conv_id);
      }
   }
   session_turn_end(s);

   /* `shutdown_stop` (the daemon pulled the rug, vs a human asking for the stop) was
    * resolved with the other two signals above.  Its !user_cancelled term matters
    * here: a Cancel that lands as the daemon goes down must file as 'cancelled', not
    * 'interrupted' (which is tool-resumable) so the LLM can't quietly restart work
    * the user just stopped.  Shutting down plus no answer IS an interruption, however
    * the stop arrived. */
   if (shutdown_stop && !have_answer) {
      /* Recording this as 'cancelled' would be wrong twice over: it suppresses
       * the completion notice on the grounds that the user asked for the stop,
       * and it lands the job in a state only a human may resume.  'interrupted'
       * is what actually happened — the same disposition the boot scan assigns
       * to a worker that never got to write at all — and leaving it UNFIRED is
       * what lets the user be told.  A shutdown that arrives AFTER the answer
       * falls through to 'done' below: the work is finished either way, and
       * filing it as interrupted invites a resume that re-runs it. */
      job_manager_set_terminal(work->conv_id, work->user_id, "interrupted", "daemon shutting down",
                               now, 0);
      OLOG_INFO("job_worker: job conv %lld interrupted by shutdown", (long long)work->conv_id);
   } else if (user_cancelled) {
      /* User cancel wins over the answer/reap/failed paths below: they asked it
       * to stop, so no completion notification and no re-engagement, even if an
       * answer landed (still retrievable) or the reap also fired. shutdown_stop
       * already excludes user_cancelled, so a Cancel that raced the daemon going
       * down lands here rather than as 'interrupted'. */
      job_manager_set_terminal(work->conv_id, work->user_id, "cancelled", NULL, now, 0);
      conv_db_job_mark_fired(work->conv_id);
      OLOG_INFO("job_worker: job conv %lld cancelled%s", (long long)work->conv_id,
                have_answer ? " (answer produced before the cancel landed; kept)" : "");
   } else if (have_answer) {
      /* Includes the beat-the-reaper case: the deadline passed but the work
       * completed, so report it honestly as done rather than as a timeout. */
      job_manager_set_terminal(work->conv_id, work->user_id, "done", NULL, now, final_msg_id);
      OLOG_INFO("job_worker: job conv %lld done%s%s", (long long)work->conv_id,
                reaped ? " (finished as the runtime reap fired; kept the answer)" : "",
                truncated ? " (answer truncated at the output cap — flagged incomplete)" : "");
   } else if (reaped) {
      /* Deliberately NOT mark_fired: the monitor still owes this job's
       * on_complete (notify or reinvoke_parent).  A reaped reinvoke_parent row
       * flows through the normal reinvoke path, so conv_db_job_bump_reinvoke
       * already charges it against max_reinvokes_per_tree — a
       * timeout -> re-dispatch -> re-spawn loop cannot run forever. */
      job_manager_set_terminal(work->conv_id, work->user_id, "failed", JOB_ERR_TIMED_OUT, now, 0);
      OLOG_WARNING("job_worker: job conv %lld timed out (reaped)", (long long)work->conv_id);
   } else {
      job_manager_set_terminal(work->conv_id, work->user_id, "failed",
                               refusal[0] ? refusal : "no response from model", now, 0);
      OLOG_WARNING("job_worker: job conv %lld failed (%s)", (long long)work->conv_id,
                   refusal[0] ? refusal : "empty response");
   }
   free(response);

   /* This job left the active set; job_manager_set_terminal() already pushed the
    * job_update that tells watchers so, on every disposition above. */

   /* Wake the completion monitor to fire the follow-up (a 'cancelled' row is
    * already marked fired, so the monitor skips it). */
   job_manager_mark_dirty();

   /* cancel-then-wait teardown of the job session (frees it). */
   job_manager_end(s);
}

static void *job_worker_thread(void *arg) {
   job_work_t *work = (job_work_t *)arg;
   job_worker_run(work);
   free(work->goal);
   free(work);
   return NULL;
}

/* Static: the only sanctioned way to reach a resume is job_worker_resume(),
 * which owns the ownership check, capacity gate, atomic claim and broadcast.
 * Exporting these next to it would make the unguarded call the shorter one. */
static int job_worker_spawn_ex(int user_id, int64_t conv_id, const char *goal, bool resume);

static int job_worker_spawn_resume(int user_id, int64_t conv_id) {
   return job_worker_spawn_ex(user_id, conv_id, JOB_RESUME_DIRECTIVE, true);
}

job_resume_result_t job_worker_resume(int64_t conv_id,
                                      int user_id,
                                      job_resume_origin_t origin,
                                      char *reason,
                                      size_t reason_len) {
   if (conv_id <= 0 || user_id <= 0) {
      return JOB_RESUME_NOT_FOUND;
   }

   /* Ownership first: a job id is a guessable integer, so every surface that can
    * reach this must bind its caller's user_id (§8.2).  conv_db_job_get answers
    * FORBIDDEN for a foreign row and NOT_FOUND for a non-job conversation. */
   job_record_t rec;
   int grc = conv_db_job_get(conv_id, user_id, &rec);
   if (grc == AUTH_DB_FORBIDDEN) {
      return JOB_RESUME_FORBIDDEN;
   }
   if (grc != AUTH_DB_SUCCESS) {
      return JOB_RESUME_NOT_FOUND;
   }

   /* Fail before mutating.  job_manager_begin enforces the caps regardless, but
    * only by resetting the row and then immediately failing it, which reads to
    * the user as "resuming broke the job". */
   session_llm_config_t llm;
   if (job_selection_load(conv_id, user_id, &llm) != AUTH_DB_SUCCESS) {
      return JOB_RESUME_FAILED;
   }
   if (job_manager_capacity(user_id, job_provider_for(&llm)) != JOB_MGR_OK) {
      return JOB_RESUME_CAPACITY;
   }

   /* Same reason, for the one cap capacity() cannot see: a cancelled job holds
    * its pool slot until job_manager_end() finishes tearing it down, and Resume
    * on a cancelled job is now one click.  begin() refuses the duplicate anyway,
    * but only AFTER the claim has already reset the row — leaving a job that
    * reads 'queued' with no worker until the failure path retires it. */
   if (job_manager_conv_is_live(conv_id)) {
      return JOB_RESUME_NOT_RESUMABLE;
   }

   /* Resume is a pick the user makes now: the job's LLM is checked now.  A live
    * job says so first; a job in a state the claim refuses (done) may be told
    * about its LLM instead, harmlessly: nothing has changed yet. */
   session_llm_config_t resolved = llm;
   llm_selection_resolve(&resolved);
   if (llm_selection_problem(&resolved, reason, reason_len) != 0) {
      return JOB_RESUME_NOT_RUNNABLE;
   }

   /* There must be SOMETHING to run: either a transcript to continue, or the
    * stored goal to start from.  A pre-v74 job that never dispatched has
    * neither — its goal was only ever a `messages` row that was never written,
    * and the v74 backfill had nothing to recover.  Refusing is the whole point:
    * resuming one anyway re-engages the model with no task, and the resulting
    * empty `done` is unresumable, so a bad resume is destructive rather than
    * merely useless. */
   char *goal_probe = NULL;
   bool have_goal = (conv_db_job_get_goal(conv_id, user_id, &goal_probe) == AUTH_DB_SUCCESS);
   free(goal_probe);
   if (!have_goal) {
      size_t restored = 0;
      struct json_object *hist = memory_history_load_from_db(conv_id, user_id, &restored);
      if (hist != NULL) {
         json_object_put(hist);
      }
      if (restored == 0) {
         OLOG_WARNING("job_worker: conv %lld has no goal and no transcript — not resumable",
                      (long long)conv_id);
         return JOB_RESUME_NOTHING_TO_RUN;
      }
   }

   /* The claim.  The resumable-status test lives inside the UPDATE, so exactly
    * one of two concurrent callers (two clicks, or the tool and a browser at
    * once) proceeds to spawn a worker.  The origin widens that test to include
    * 'cancelled' for a human caller only — passed down rather than pre-checked
    * here, so the decision stays inside the same atomic statement as the rest of
    * the predicate and a tool caller cannot win a race a user started. */
   if (conv_db_job_reset_for_resume(conv_id, user_id, origin == JOB_RESUME_ORIGIN_USER) !=
       AUTH_DB_SUCCESS) {
      return JOB_RESUME_NOT_RESUMABLE;
   }

   /* Publish 'queued' before the worker exists — same ordering rule as spawn —
    * flagged so watchers release the terminal mark they hold for this job. */
   job_update_emit_ex(conv_id, user_id, true);

   if (job_worker_spawn_resume(user_id, conv_id) != SUCCESS) {
      job_manager_set_terminal(conv_id, user_id, "failed", "resume failed to start", time(NULL), 0);
      /* The reset just cleared on_complete_fired, so this row is terminal and
       * unfired.  Without waking the dirty-gated monitor it waits for an
       * unrelated job transition — on an idle daemon, forever, and across a
       * restart the boot-time guard marks it fired and suppresses the notice. */
      job_manager_mark_dirty();
      return JOB_RESUME_FAILED;
   }
   OLOG_INFO("job_worker: resumed job conv %lld for user %d", (long long)conv_id, user_id);
   return JOB_RESUME_STARTED;
}

int job_worker_spawn(int user_id, int64_t conv_id, const char *goal) {
   return job_worker_spawn_ex(user_id, conv_id, goal, false);
}

static int job_worker_spawn_ex(int user_id, int64_t conv_id, const char *goal, bool resume) {
   if (user_id <= 0 || conv_id <= 0 || goal == NULL) {
      return FAILURE;
   }
   job_work_t *work = calloc(1, sizeof(job_work_t));
   if (work == NULL) {
      return FAILURE;
   }
   work->user_id = user_id;
   work->conv_id = conv_id;
   work->resume = resume;
   work->goal = strdup(goal);
   if (work->goal == NULL) {
      free(work);
      return FAILURE;
   }

   pthread_t thread;
   pthread_attr_t attr;
   pthread_attr_init(&attr);
   pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
   int prc = pthread_create(&thread, &attr, job_worker_thread, work);
   pthread_attr_destroy(&attr);
   if (prc != 0) {
      OLOG_ERROR("job_worker: pthread_create failed (%d) for conv %lld", prc, (long long)conv_id);
      free(work->goal);
      free(work);
      return FAILURE;
   }
   return SUCCESS;
}
