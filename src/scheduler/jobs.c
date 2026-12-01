/* jobs.c — job table. Jobs are never freed; jobs[id-1] is job `id`. */
#include "sched.h"
#include "log.h"
#include "util.h"

#include <stdio.h>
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

static void jobs_check_dependencies(job_t *target)
{
    if (target->state != JOB_COMPLETED && target->state != JOB_FAILED &&
        target->state != JOB_FAILED_PERMANENT && target->state != JOB_CANCELLED) {
        return;
    }

    for (int i = 0; i < g.njobs; i++) {
        job_t *w = g.jobs[i];
        if (w->state != JOB_WAITING)
            continue;

        int depends_on_target = 0;
        for (int k = 0; k < w->ndeps; k++) {
            if (w->deps[k] == target->id) {
                depends_on_target = 1;
                break;
            }
        }
        if (!depends_on_target)
            continue;

        if (target->state == JOB_FAILED || target->state == JOB_FAILED_PERMANENT || target->state == JOB_CANCELLED) {
            /* Cascade cancel */
            char detail[128];
            snprintf(detail, sizeof detail, "dependency %s",
                     target->state == JOB_CANCELLED ? "cancelled" : "failed");
            job_set_state(w, JOB_CANCELLED, detail);
            notify_user(w->user, "[Event] Job %d WAITING -> CANCELLED (%s).", w->id, detail);
            notify_log_end(w->id, "-- Job cancelled --");
        } else if (target->state == JOB_COMPLETED) {
            /* Check if all dependencies are now COMPLETED */
            int all_done = 1;
            for (int k = 0; k < w->ndeps; k++) {
                job_t *dj = job_get(w->deps[k]);
                if (!dj || dj->state != JOB_COMPLETED) {
                    all_done = 0;
                    break;
                }
            }
            if (all_done) {
                job_set_state(w, JOB_QUEUED, "dependency satisfied");
                notify_user(w->user, "[Event] Job %d moved from WAITING to QUEUED (dependency satisfied).", w->id);
                sched_request_pass();
            }
        }
    }
}

void job_set_state(job_t *j, job_state_t to, const char *detail)
{
    job_state_t from = j->state;
    j->state = to;
    if (to == JOB_QUEUED) {
        j->queued_ms = now_ms();
        j->eff_prio = (int)j->spec.prio;   /* aging restarts whenever it re-enters the queue */
    }
    log_line("Job %d %s -> %s%s%s%s", j->id, job_state_str(from), job_state_str(to), detail ? " (" : "", detail ? detail : "", detail ? ")" : "");

    /* Section 8: wake up or cascade-cancel dependent jobs */
    if (to == JOB_COMPLETED || to == JOB_FAILED || to == JOB_FAILED_PERMANENT || to == JOB_CANCELLED) {
        jobs_check_dependencies(j);
    }
    /*
     * TODO(S3 events): the owner must get an [Event] for RUNNING, COMPLETED,
     *   FAILED (+reason), CANCELLED, requeue, FAILED_PERMANENT. Either do it
     *   here with notify_user(j->user, ...) or at each call site where you
     *   know the right wording.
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
