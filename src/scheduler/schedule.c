/*
 * schedule.c — the scheduling pass (Section 4B + "Order of Scheduling
 * Decisions"). The control flow below already follows the spec's order;
 * fill in the TODO helpers. Don't reorder the steps.
 *
 *   before any job:  QUEUED only -> aging (PRIORITY) -> sort
 *   per job:         hold? -> quota? -> match -> choose -> (no match:
 *                    P1 preempt / FIFO stop / PRIORITY next)
 *   after choosing:  send checkpoint -> send binary or "cached" -> ASSIGN
 */
#include "sched.h"
#include "log.h"
#include "util.h"

#include <stdlib.h>

void sched_request_pass(void) { g.pass_requested = 1; }

/* ---------------- before looking at any job ---------------- */

static int collect_queued(job_t ***out)
{
    job_t **v = malloc((size_t)(g.njobs ? g.njobs : 1) * sizeof *v);
    if (!v)
        return 0;
    int n = 0;
    for (int i = 0; i < g.njobs; i++)
        if (g.jobs[i]->state == JOB_QUEUED)   /* WAITING jobs are ignored (S8) */
            v[n++] = g.jobs[i];
    *out = v;
    return n;
}

static void apply_aging(job_t **v, int n, int64_t now)
{
    (void)v; (void)n; (void)now;
    /* TODO(S4B): eff_prio = max(1, spec.prio - floor(waited_sec / AGING_STEP_SEC)).
     * Decide (and document) whether "waited" restarts when a job is requeued. */
}

static int cmp_fifo(const void *a, const void *b)
{
    (void)a; (void)b;
    /* TODO(S4B): submission order (job id / submit_ms ascending). */
    return 0;
}

static int cmp_priority(const void *a, const void *b)
{
    (void)a; (void)b;
    /* TODO(S4B): eff_prio ascending, then older submission first. */
    return 0;
}

/* ---------------- per-job checks ---------------- */

static int held_by_preemption(const job_t *j)
{
    (void)j;
    return 0; /* TODO(S10): skip while held_for_job's P1 job hasn't started. */
}

static int skip_for_quota(const job_t *j, job_t **v, int n)
{
    (void)j; (void)v; (void)n;
    /* TODO(S11): user holds > QUOTA_PERCENT % of non-DEAD cores AND another
     * not-over-quota user has a QUEUED job -> skip. Log each skip once per
     * pair per pass. Exactly 50% is NOT over quota. */
    return 0;
}

static int worker_fits(const worker_t *w, const job_t *j)
{
    return w->state == W_ALIVE && w->conn &&
           w->cores_free >= j->spec.cores &&
           w->ram_free >= j->spec.ram_mb &&
           w->gpu_free >= j->spec.gpu;
}

static worker_t *choose_worker(job_t *j)
{
    /*
     * TODO(S4B step 2-3, S4D, S13, S14):
     *   candidates = workers where worker_fits(w, j)
     *   if j->migrated_from and another candidate exists, drop that worker
     *   pick best by: idle > cached binary > lower cpu_load > fewer njobs
     *   log the decision:
     *     "Job 5 -> Worker 1002 (chosen over 1001: CPU 8% vs 61%)"
     */
    (void)j;
    (void)worker_fits;
    return NULL;
}

static int try_preempt(job_t *j)
{
    (void)j;
    /* TODO(S10): only for eff_prio == 1. Find a worker where killing
     * preemptible jobs (lowest priority first, newest first among equals)
     * frees enough; kill just enough; requeue them WITHOUT using an attempt;
     * set their held_for_job = j->id. Return 1 if preemption was started. */
    return 0;
}

static void start_job_on(job_t *j, worker_t *w)
{
    (void)j; (void)w;
    /*
     * TODO(S4B/S5/S13/S14):
     *   1. if j->ckpt: send MSG_S_CHECKPOINT_PUT
     *   2. binary: if !j->has_file -> FILE_NONE
     *              else if worker_cache_has(w, j->sha1) -> FILE_CACHED
     *              else stream FILE_BEGIN/CHUNK.../FILE_END -> FILE_SENT
     *   3. send MSG_S_ASSIGN
     *   4. reserve resources on w (cores/ram/gpu free -= ..., njobs++)
     *   5. j->worker_id = w->id; job_set_state(j, JOB_RUNNING, ...);
     *      notify_user(j->user, "Job %d RUNNING on Worker %d.", ...)
     */
}

/* ---------------- the pass ---------------- */

void schedule_pass(void)
{
    int64_t now = now_ms();
    job_t **v = NULL;
    int n = collect_queued(&v);
    if (n == 0) {
        free(v);
        return;
    }

    if (g.algo == ALGO_PRIORITY)
        apply_aging(v, n, now);
    qsort(v, (size_t)n, sizeof *v, g.algo == ALGO_FIFO ? cmp_fifo : cmp_priority);

    for (int i = 0; i < n; i++) {
        job_t *j = v[i];
        if (j->state != JOB_QUEUED)          /* may have changed during this pass */
            continue;
        if (held_by_preemption(j))
            continue;
        if (skip_for_quota(j, v, n))
            continue;

        worker_t *w = choose_worker(j);
        if (w) {
            start_job_on(j, w);
            continue;
        }

        if (j->eff_prio == 1 && try_preempt(j))
            continue;
        if (g.algo == ALGO_FIFO)
            break;                            /* oldest job blocks the rest */
        /* PRIORITY: try the next job */
    }
    free(v);
}
