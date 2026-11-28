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

#include <stdio.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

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
     * Section 4D / 13:
     * Full tiebreaker order at step 3:
     *   idle > cached binary > lowest CPU% > fewest running jobs
     * Log the decision:
     *   "Job 2 -> Worker 1001 (chosen over 1002: binary cached vs not cached, both idle)"
     *   "Job 4 -> Worker 1002 (chosen over 1001: idle vs busy)"
     *   "Job 5 -> Worker 1002 (chosen over 1001: CPU 8% vs 61%)"
     */
    worker_t *best = NULL;
    worker_t *runner_up = NULL;
    char winning_reason[128] = "";

    for (int i = 0; i < g.nworkers; i++) {
        worker_t *w = g.workers[i];

        if (!worker_fits(w, j)) continue;

        if (!best) {
            best = w;
            continue;
        }

        int w_idle = (w->njobs == 0);
        int best_idle = (best->njobs == 0);
        int w_cached = (j->has_file && worker_cache_has(w, j->sha1));
        int best_cached = (j->has_file && worker_cache_has(best, j->sha1));

        int w_is_better = 0;
        char reason[128] = "";

        if (w_idle != best_idle) {
            if (w_idle > best_idle) {
                w_is_better = 1;
            }
            snprintf(reason, sizeof reason, "idle vs busy");
        } else if (w_cached != best_cached) {
            if (w_cached > best_cached) {
                w_is_better = 1;
            }
            snprintf(reason, sizeof reason, "binary cached vs not cached, %s",
                     w_idle ? "both idle" : "both busy");
        } else if (w->cpu_load != best->cpu_load) {
            if (w->cpu_load < best->cpu_load) {
                w_is_better = 1;
                snprintf(reason, sizeof reason, "CPU %u%% vs %u%%", w->cpu_load, best->cpu_load);
            } else {
                snprintf(reason, sizeof reason, "CPU %u%% vs %u%%", best->cpu_load, w->cpu_load);
            }
        } else if (w->njobs != best->njobs) {
            if (w->njobs < best->njobs) {
                w_is_better = 1;
                snprintf(reason, sizeof reason, "%u jobs vs %u jobs", w->njobs, best->njobs);
            } else {
                snprintf(reason, sizeof reason, "%u jobs vs %u jobs", best->njobs, w->njobs);
            }
        }

        if (w_is_better) {
            runner_up = best;
            best = w;
            str_copy(winning_reason, sizeof winning_reason, reason);
        } else {
            if (!runner_up) {
                runner_up = w;
                str_copy(winning_reason, sizeof winning_reason, reason);
            }
        }
    }

    if (best) {
        if (runner_up && winning_reason[0]) {
            log_line("Job %d -> Worker %d (chosen over %d: %s)",
                     j->id, best->id, runner_up->id, winning_reason);
        } else {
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

void stream_binary_to_worker(worker_t *w, job_t *j, const char *fname)
{
    int fd = open(j->spec.binary, O_RDONLY);
    if (fd < 0) {
        log_line("Failed to open binary '%s' for streaming to Worker %d: %s",
                 j->spec.binary, w->id, strerror(errno));
        return;
    }

    /* MSG_S_FILE_BEGIN: str sha1, str filename, u64 size */
    wbuf_t b;
    wb_init(&b);
    wb_str(&b, j->sha1);
    wb_str(&b, fname);
    wb_u64(&b, j->file_size);
    conn_send_wb(w->conn, MSG_S_FILE_BEGIN, &b);
    wb_free(&b);

    /* MSG_S_FILE_CHUNK: str sha1, blob bytes (<= 256 KB) */
    uint8_t *buf = malloc(FILE_CHUNK_SIZE);
    if (buf) {
        ssize_t nr;
        while ((nr = read(fd, buf, FILE_CHUNK_SIZE)) > 0) {
            wb_init(&b);
            wb_str(&b, j->sha1);
            wb_blob(&b, buf, (uint32_t)nr);
            conn_send_wb(w->conn, MSG_S_FILE_CHUNK, &b);
            wb_free(&b);
        }
        free(buf);
    }
    close(fd);

    /* MSG_S_FILE_END: str sha1 */
    wb_init(&b);
    wb_str(&b, j->sha1);
    conn_send_wb(w->conn, MSG_S_FILE_END, &b);
    wb_free(&b);

    log_line("Streamed binary '%s' (%s, %llu B) to Worker %d",
             fname, j->sha1, (unsigned long long)j->file_size, w->id);
}

static void start_job_on(job_t *j, worker_t *w)
{
    const char *fname = strrchr(j->spec.binary, '/');
    fname = fname ? fname + 1 : j->spec.binary;
    if (!*fname)
        fname = "binary";

    /* If j->has_file == 1, stream MSG_S_FILE_BEGIN, chunks, and MSG_S_FILE_END */
    uint8_t file_mode = FILE_NONE;
    if (j->has_file) {
        if (worker_cache_has(w, j->sha1)) {
            file_mode = FILE_CACHED;
            log_line("Job %d: %s already cached (sha1 %.8s...) on Worker %d, not sending",
                     j->id, j->spec.binary, j->sha1, w->id);
        } else {
            stream_binary_to_worker(w, j, fname);
            worker_cache_add(w, j->sha1);
            file_mode = FILE_SENT;
            log_line("Job %d: sent %s (%llu bytes, sha1 %.8s...) -> Worker %d",
                     j->id, j->spec.binary, (unsigned long long)j->file_size, j->sha1, w->id);
        }
    }

    /* Send MSG_S_ASSIGN */
    wbuf_t b;
    wb_init(&b);
    wb_u32(&b, (uint32_t)j->id);
    spec_encode(&b, &j->spec);
    wb_u8(&b, file_mode);
    wb_str(&b, j->has_file ? j->sha1 : "");
    wb_str(&b, fname);
    conn_send_wb(w->conn, MSG_S_ASSIGN, &b);
    wb_free(&b);

    /* Deduct worker resources */
    if (w->cores_free >= j->spec.cores)
        w->cores_free -= j->spec.cores;
    else
        w->cores_free = 0;

    if (w->ram_free >= j->spec.ram_mb)
        w->ram_free -= j->spec.ram_mb;
    else
        w->ram_free = 0;

    if (w->gpu_free >= j->spec.gpu)
        w->gpu_free -= j->spec.gpu;
    else
        w->gpu_free = 0;

    w->njobs++;

    /* Mark job RUNNING */
    j->worker_id = w->id;
    job_set_state(j, JOB_RUNNING, "assigned to worker");
    notify_user(j->user, "[Event] Job %d RUNNING on Worker %d.", j->id, w->id);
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
