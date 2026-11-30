/* cron.c — recurring job templates (Section 12, Milestone 3). */
#include "sched.h"
#include "log.h"
#include "sha1.h"

/*
 * Called once per scheduler tick (every ~1 s from server.c).
 * For each active (non-cancelled) template whose next_ms has arrived,
 * enqueue a fresh copy of the job.  The queue cap (JOB_QUEUE_CAPACITY)
 * is intentionally bypassed for cron copies so they are never silently
 * dropped — matching the spec's "scheduler puts it back itself" rule.
 */#include "sha1.h"

void cron_tick(int64_t now)
{
    for (int i = 0; i < g.ncrons; i++) {
        cron_tmpl_t *t = g.crons[i];
        if (!t || t->cancelled)
            continue;
        if (t->next_ms > now)
            continue;

        /* Build a one-shot copy of the spec (every_sec = 0 so it won't
         * recurse when the scheduler re-reads it). */
        job_spec_t sp = t->spec;
        sp.every_sec = 0;

        job_t *j = job_create(t->user, &sp, JOB_QUEUED);
        if (!j) {
            log_line("Cron %d: failed to create job (out of memory)", t->id);
            /* Skip this tick; try again next second. */
            t->next_ms += (int64_t)t->spec.every_sec * 1000;
            continue;
        }

        /* Link the job back to its template so status can show it. */
        j->cron_id  = t->id;
        j->cron_run = t->runs + 1;

        /* Hash the binary once so the scheduler can cache-transfer it. */
        j->has_file = sha1_file_hex(sp.binary, j->sha1, &j->file_size) == 0;

        t->runs++;
        t->next_ms += (int64_t)t->spec.every_sec * 1000;

        notify_user(t->user, "[Event] Cron %d injected Job %d (run #%d).",
                    t->id, j->id, j->cron_run);
        log_line("Cron %d injected Job %d (run #%d) for user %s",
                 t->id, j->id, j->cron_run, t->user);

        sched_request_pass();
    }
}
