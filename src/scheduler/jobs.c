/* jobs.c — job table. Jobs are never freed; jobs[id-1] is job `id`. */
#include "sched.h"
#include "log.h"
#include "util.h"

#include <stdlib.h>
#include <string.h>

job_t *job_create(const char *user, const job_spec_t *spec, job_state_t initial)
{
    if (g.njobs == g.cap_jobs) {
        int nc = g.cap_jobs ? g.cap_jobs * 2 : 64;
        job_t **nj = realloc(g.jobs, (size_t)nc * sizeof *nj);
        if (!nj)
            return NULL;
        g.jobs = nj;
        g.cap_jobs = nc;
    }
    job_t *j = calloc(1, sizeof *j);
    if (!j)
        return NULL;
    j->id = g.njobs + 1;
    str_copy(j->user, sizeof j->user, user);
    j->spec = *spec;
    j->state = initial;
    j->worker_id = -1;
    j->eff_prio = (int)spec->prio;
    j->submit_ms = now_ms();
    j->queued_ms = j->submit_ms;
    g.jobs[g.njobs++] = j;
    return j;
}

job_t *job_get(int id)
{
    if (id < 1 || id > g.njobs)
        return NULL;
    return g.jobs[id - 1];
}

/* Jobs that occupy the bounded queue (4A). Compare with JOB_QUEUE_CAPACITY
 * before accepting a NEW submission. Jobs the scheduler requeues itself
 * (LOST -> QUEUED, preemption, migration) must bypass this check. */
int jobs_pending_count(void)
{
    int n = 0;
    for (int i = 0; i < g.njobs; i++)
        if (g.jobs[i]->state == JOB_QUEUED || g.jobs[i]->state == JOB_WAITING)
            n++;
    return n;
}

void job_set_state(job_t *j, job_state_t to, const char *detail)
{
    job_state_t from = j->state;
    j->state = to;
    if (to == JOB_QUEUED)
        j->queued_ms = now_ms();
    log_line("Job %d %s -> %s%s%s%s", j->id, job_state_str(from), job_state_str(to),
             detail ? " (" : "", detail ? detail : "", detail ? ")" : "");
    /*
     * TODO(S3 events): the owner must get an [Event] for RUNNING, COMPLETED,
     *   FAILED (+reason), CANCELLED, requeue, FAILED_PERMANENT. Either do it
     *   here with notify_user(j->user, ...) or at each call site where you
     *   know the right wording.
     * TODO(S8): when a job reaches a terminal state, wake up / cascade-cancel
     *   jobs that depend on it.
     * TODO(S10): when a P1 job reaches RUNNING (or is cancelled/fails before
     *   starting), release jobs whose held_for_job == j->id.
     */
}

void job_append_output(job_t *j, const uint8_t *d, size_t n)
{
    if (n >= LOG_TAIL_BYTES) {
        d += n - LOG_TAIL_BYTES;
        n = LOG_TAIL_BYTES;
    }
    if (!j->tail) {
        j->tail = malloc(LOG_TAIL_BYTES);
        if (!j->tail)
            return;
        j->tail_len = 0;
    }
    if (j->tail_len + n > LOG_TAIL_BYTES) {
        size_t drop = j->tail_len + n - LOG_TAIL_BYTES;
        memmove(j->tail, j->tail + drop, j->tail_len - drop);
        j->tail_len -= drop;
    }
    memcpy(j->tail + j->tail_len, d, n);
    j->tail_len += n;
}
