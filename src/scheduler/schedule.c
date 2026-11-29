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
#include "spec.h"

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
    for (int i = 0; i < n; i++) 
    {
        job_t *job = v[i];
        int64_t waited_sec = (now - job->queued_ms) / 1000;
        
        if (waited_sec < 0) waited_sec = 0;

        int bonus = (int)(waited_sec / AGING_STEP_SEC);
        int new_eff = (int)job->spec.prio - bonus;

        if (new_eff < 1) job->eff_prio = 1;
        else job->eff_prio = new_eff;
    }
}

static int cmp_fifo(const void *a, const void *b)
{
    const job_t *j1 = *(const job_t **)a;
    const job_t *j2 = *(const job_t **)b;

    if (j1->submit_ms < j2->submit_ms) return -1;
    if (j1->submit_ms > j2->submit_ms) return 1;

    return j1->id - j2->id;
}

static int cmp_priority(const void *a, const void *b)
{
    const job_t *j1 = *(const job_t **)a;
    const job_t *j2 = *(const job_t **)b;

    if (j1->eff_prio < j2->eff_prio) return -1;
    if (j1->eff_prio > j2->eff_prio) return 1;

    return cmp_fifo(a, b);
}

/* ---------------- per-job checks ---------------- */

static int held_by_preemption(const job_t *j)
{
    if (j->held_for_job == 0) return 0;

    job_t *p1 = job_get(j->held_for_job);

    if (!p1 || p1->state == JOB_RUNNING || p1->state == JOB_COMPLETED || p1->state == JOB_FAILED || p1->state == JOB_CANCELLED || p1->state == JOB_FAILED_PERMANENT) 
    {
        ((job_t *)j)->held_for_job = 0;
        return 0;
    }

    return 1;
}

static uint32_t user_running_cores(const char *user)
{
    uint32_t cores = 0;
    for (int i = 0; i < g.njobs; i++) {
        job_t *job = g.jobs[i];
        if (job->state == JOB_RUNNING && strcmp(job->user, user) == 0) {
            cores += job->spec.cores;
        }
    }
    return cores;
}

static int skip_for_quota(const job_t *j, job_t **v, int n)
{
    uint32_t total_cluster_cores = 0;

    for (int i = 0; i < g.nworkers; i++) 
    {
        if (g.workers[i]->state != W_DEAD) 
        {
            total_cluster_cores += g.workers[i]->cores_total;
        }
    }

    if (total_cluster_cores == 0) return 0;

    uint32_t my_cores = user_running_cores(j->user);
    if (my_cores * 2 <= total_cluster_cores) 
    {
        return 0;
    }

    for (int k = 0; k < n; k++) 
    {
        job_t *other_job = v[k];

        if (strcmp(other_job->user, j->user) == 0) continue;

        uint32_t other_cores = user_running_cores(other_job->user);
        if (other_cores * 2 <= total_cluster_cores) 
        {
            log_line("Skipping Job %d (user %s, quota exceeded) in favor of Job %d (user %s)", j->id, j->user, other_job->id, other_job->user);
            return 1;
        }
    }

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
    worker_t *best = NULL;
    worker_t *runner_up = NULL;

    for (int i = 0; i < g.nworkers; i++) 
    {
        worker_t *w = g.workers[i];

        if (!worker_fits(w, j)) continue;

        if (!best) 
        {
            best = w;
            continue;
        }

        int w_is_better = 0;

        if (w->cpu_load < best->cpu_load) 
        {
            w_is_better = 1;
        }

        else if (w->cpu_load == best->cpu_load) 
        {
            if (w->njobs < best->njobs) 
            {
                w_is_better = 1;
            }
        }

        if (w_is_better) 
        {
            runner_up = best;
            best = w;
        } 
        
        else 
        {
            if (!runner_up) 
            {
                runner_up = w;
            }
        }
    }

    if (best) 
    {
        if (runner_up) 
        {
            log_line("Job %d -> Worker %d (chosen over %d: CPU %u%% vs %u%%)",j->id, best->id, runner_up->id, best->cpu_load, runner_up->cpu_load);
        } 
        
        else 
        {
            log_line("Job %d -> Worker %d (CPU %u%%)", j->id, best->id, best->cpu_load);
        }

        return best;
    }
    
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
    w->cores_free -= j->spec.cores;
    w->ram_free   -= j->spec.ram_mb;
    w->gpu_free   -= j->spec.gpu;
    w->njobs++;

    j->worker_id = w->id;
    job_set_state(j, JOB_RUNNING, NULL);

    notify_user(j->user, "[Event] Job %d RUNNING on Worker %d.", j->id, w->id);

    uint8_t file_mode = j->has_file ? FILE_SENT : FILE_NONE;

    wbuf_t b;
    wb_init(&b);
    wb_u32(&b, (uint32_t)j->id);
    spec_encode(&b, &j->spec);
    wb_u8(&b, file_mode);
    wb_str(&b, j->has_file ? j->sha1 : "");
    wb_str(&b, j->spec.binary);

    conn_send_wb(w->conn, MSG_S_ASSIGN, &b);
    wb_free(&b);

    for (int i = 0; i < g.njobs; i++) 
    {
        if (g.jobs[i]->held_for_job == j->id) 
        {
            g.jobs[i]->held_for_job = 0;
        }
    }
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
