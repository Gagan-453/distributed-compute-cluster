/* cron.c — recurring job templates (Section 12, Milestone 3). */
#include "sched.h"
#include "log.h"

void cron_tick(int64_t now)
{
    (void)now;
    /*
     * TODO(S12): for each template that isn't cancelled and next_ms <= now:
     *   - create a job copy (same user, spec with every_sec = 0), QUEUED
     *     (requeue-style: decide whether the 1024 cap applies to cron copies)
     *   - j->cron_id / cron_run, t->runs++, t->next_ms += every_sec * 1000
     *   - notify_user(t->user, "Cron %d injected Job %d (run #%d)", ...)
     *   - sched_request_pass()
     * The first copy goes in immediately on registration.
     */
}
