/* cron.c — recurring job templates (Section 12, Milestone 3). */
#include "sched.h"
#include "log.h"
#include "sha1.h"

void cron_tick(int64_t now)
{
    for (int i = 0; i < g.ncrons; i++) 
    {
        cron_tmpl_t *t = g.crons[i];
        
        if (t->cancelled) continue;

        if (t->next_ms <= now) 
        {
            job_spec_t child_spec = t->spec;
            child_spec.every_sec = 0;

            job_t *j = job_create(t->user, &child_spec, JOB_QUEUED);

            if (j) 
            {
                j->has_file = sha1_file_hex(child_spec.binary, j->sha1, &j->file_size) == 0;
                j->cron_id = t->id;
                j->cron_run = ++t->runs;

                t->next_ms = now + (int64_t)t->spec.every_sec * 1000;

                notify_user(t->user, "[Event] Cron %d injected Job %d (run #%d).", t->id, j->id, t->runs);
                sched_request_pass();
            }
        }
    }
}
