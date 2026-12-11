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
 * After an SMTP send: its copy filed in the account's Sent folder and a reply's
 * original marked \Answered, on one IMAP login, on a thread of its own, so the
 * user hears "sent" as soon as SMTP took the mail.  Best effort: the mail is
 * already sent, so what fails is only logged.  The email tool's stop waits for
 * these (cancelling their transfers).
 */

#define _GNU_SOURCE /* strcasestr */

#include <pthread.h>
#include <sodium.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "logging.h"
#include "tools/email_client.h"
#include "tools/email_fanout.h"
#include "tools/email_service.h"
#include "tools/email_service_internal.h"
#include "tools/email_transfer.h"

typedef struct {
   email_account_t acct;
   email_conn_t conn;
   char *message; /* NULL: no copy to file */
   char folder[128];
   uint32_t uid;
   uint32_t uidvalidity;
} sent_job_t;

static pthread_mutex_t s_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t s_idle = PTHREAD_COND_INITIALIZER;
static int s_running;
static atomic_bool s_cancel; /* set by the stop: running transfers end */

static void job_free(sent_job_t *job) {
   free(job->message);
   sodium_memzero(job, sizeof(*job));
   free(job);
}

/* The filing, under the account's lease (waited for as every other email
 * operation does: nobody waits on this thread, and the stop's cancel ends it). */
static void run_job(sent_job_t *job) {
   const atomic_bool *saved = email_transfer_scope_cancel(&s_cancel);
   email_svc_lease_t lease;
   email_err_t err = EMAIL_ERR_NONE;
   if (email_svc_lease_begin(&job->acct, NULL, EMAIL_LEASE_WAIT_SEC, &lease, &err) != EMAIL_RC_OK) {
      OLOG_WARNING("email: sent; no Sent copy or answered mark (%s)", email_error_name(err));
   } else {
      email_imap_after_send(&job->conn, job->message, job->folder, job->uid, job->uidvalidity);
      email_svc_lease_end(&lease);
   }
   email_transfer_scope_cancel(saved);
}

static void *job_thread(void *arg) {
   sent_job_t *job = arg;
   run_job(job);
   job_free(job);
   pthread_mutex_lock(&s_mutex);
   if (--s_running == 0)
      pthread_cond_broadcast(&s_idle);
   pthread_mutex_unlock(&s_mutex);
   return NULL;
}

void email_svc_after_send(const email_account_t *acct,
                          const email_conn_t *conn,
                          char *message,
                          const char *reply_id) {
   sent_job_t *job = calloc(1, sizeof(*job));
   if (!job) {
      free(message);
      return;
   }
   job->acct = *acct;
   job->conn = *conn;
   /* Gmail's SMTP files what it sends in the mailbox's Sent itself; another
    * relay doesn't, whatever the IMAP server. */
   if (strcasestr(acct->smtp_server, "gmail.com"))
      free(message);
   else
      job->message = message;
   if (!reply_id || !reply_id[0] ||
       !email_svc_parse_imap_id(reply_id, job->folder, sizeof(job->folder), &job->uid,
                                &job->uidvalidity, false))
      job->folder[0] = '\0';
   if (!job->message && !job->folder[0]) {
      job_free(job);
      return;
   }

   pthread_mutex_lock(&s_mutex);
   const bool stopping = atomic_load(&s_cancel);
   if (!stopping)
      s_running++;
   pthread_mutex_unlock(&s_mutex);
   if (stopping) {
      job_free(job);
      return;
   }
   pthread_attr_t attr;
   pthread_t thread;
   bool started = false;
   if (pthread_attr_init(&attr) == 0) {
      pthread_attr_setstacksize(&attr, EMAIL_WORKER_STACK_BYTES);
      pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
      started = pthread_create(&thread, &attr, job_thread, job) == 0;
      pthread_attr_destroy(&attr);
   }
   if (!started) {
      OLOG_WARNING("email: sent; filing it here (no thread)");
      job_thread(job); /* frees the job and counts it done */
   }
}

void email_service_stop(void) {
   pthread_mutex_lock(&s_mutex);
   atomic_store(&s_cancel, true);
   while (s_running > 0)
      pthread_cond_wait(&s_idle, &s_mutex);
   pthread_mutex_unlock(&s_mutex);
}
