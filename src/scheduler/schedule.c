/*
 * schedule.c — the scheduling pass (Section 4B + "Order of Scheduling
 * Decisions"). The control flow below already follows the spec's order;
 * Don't reorder the steps.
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
static void start_job_on(job_t *j, worker_t *w);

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
        if (new_eff < 1) new_eff = 1;

        if (new_eff < job->eff_prio) {
            log_line("Job %d aged: priority %d -> %d", job->id, job->eff_prio, new_eff);
            job->eff_prio = new_eff;
        }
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
    if (j->kill_ack_worker != 0)
        return 1;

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
        ((job_t *)j)->last_quota_skip_job = 0;
        return 0;
    }

    for (int k = 0; k < n; k++) 
    {
        job_t *other_job = v[k];

        if (strcmp(other_job->user, j->user) == 0) continue;
        /* v was collected before the pass; skip jobs already started/cancelled since */
        if (other_job->state != JOB_QUEUED) continue;

        uint32_t other_cores = user_running_cores(other_job->user);
        if (other_cores * 2 <= total_cluster_cores) 
        {
            if (j->last_quota_skip_job != other_job->id) {
                log_line("Skipping Job %d (user %s, quota exceeded) in favor of Job %d (user %s)", j->id, j->user, other_job->id, other_job->user);
                ((job_t *)j)->last_quota_skip_job = other_job->id;
            }
            return 1;
        }
    }

    ((job_t *)j)->last_quota_skip_job = 0;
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

    int other_fits = 0;
    if (j->migrated_from > 0) 
    {
        for (int i = 0; i < g.nworkers; i++) 
        {
            worker_t *w = g.workers[i];
            if (w->id != j->migrated_from && worker_fits(w, j)) 
            {
                other_fits = 1;
                break;
            }
        }
    }

    for (int i = 0; i < g.nworkers; i++) {
        worker_t *w = g.workers[i];

        if (!worker_fits(w, j)) continue;

        if (other_fits && w->id == j->migrated_from) continue;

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
            if (!runner_up || w->cpu_load < runner_up->cpu_load) {
                runner_up = w;
                str_copy(winning_reason, sizeof winning_reason, reason);
            }
        }
    }

    if (best) {
        if (runner_up)
            log_line("Job %d -> Worker %d (chosen over %d: %s)",
                     j->id, best->id, runner_up->id,
                     winning_reason[0] ? winning_reason
                                       : "tie on idle/cache/CPU/jobs, earlier registered");
        else
            log_line("Job %d -> Worker %d (only qualifying worker, CPU %u%%)",
                     j->id, best->id, best->cpu_load);
        return best;
    }

    return NULL;
}

static int cmp_victim(const void *a, const void *b)
{
    const job_t *j1 = *(const job_t **)a;
    const job_t *j2 = *(const job_t **)b;

    if (j1->spec.prio != j2->spec.prio) return (int)j2->spec.prio - (int)j1->spec.prio;

    if (j1->submit_ms < j2->submit_ms) return 1;
    if (j1->submit_ms > j2->submit_ms) return -1;
    return j2->id - j1->id;
}

static int try_preempt(job_t *j)
{
    if (j->spec.prio != 1) return 0;   /* submitted P1 only; aging doesn't grant preemption */

    for (int i = 0; i < g.nworkers; i++) 
    {
        worker_t *w = g.workers[i];
        if (w->state != W_ALIVE || !w->conn) continue;


        if (w->cores_total < j->spec.cores || w->ram_total < j->spec.ram_mb || w->gpu_total < j->spec.gpu) continue;

        job_t *candidates[64];
        int ncand = 0;

        for (int k = 0; k < g.njobs; k++) 
        {
            job_t *cand = g.jobs[k];
            
            if (cand->worker_id == w->id && cand->state == JOB_RUNNING && cand->spec.preemptible) 
            {
                if (ncand < 64) candidates[ncand++] = cand;
            }
        }

        if (ncand == 0) continue;

        qsort(candidates, (size_t)ncand, sizeof *candidates, cmp_victim);

        uint32_t sim_cores = w->cores_free;
        uint32_t sim_ram   = w->ram_free;
        uint32_t sim_gpu   = w->gpu_free;
        int nvictims = 0;

        for (int k = 0; k < ncand; k++) 
        {
            sim_cores += candidates[k]->spec.cores;
            sim_ram   += candidates[k]->spec.ram_mb;
            sim_gpu   += candidates[k]->spec.gpu;
            nvictims++;

            if (sim_cores >= j->spec.cores && sim_ram   >= j->spec.ram_mb && sim_gpu   >= j->spec.gpu) 
            {
                break;
            }
        }

        if (sim_cores < j->spec.cores || sim_ram   < j->spec.ram_mb || sim_gpu   < j->spec.gpu) {
            continue;
        }

        for (int k = 0; k < nvictims; k++) {
            job_t *victim = candidates[k];

            wbuf_t b;
            wb_init(&b);
            wb_u32(&b, (uint32_t)victim->id);
            wb_u8(&b, KILL_PREEMPT);
            conn_send_wb(w->conn, MSG_S_KILL, &b);
            wb_free(&b);

            w->cores_free += victim->spec.cores;
            w->ram_free   += victim->spec.ram_mb;
            w->gpu_free   += victim->spec.gpu;
            w->njobs--;

            victim->worker_id = -1;
            victim->held_for_job = j->id;
            victim->kill_ack_worker = w->id;
            job_set_state(victim, JOB_QUEUED, "preempted");
            notify_user(victim->user, "[Event] Job %d preempted, moved back to QUEUED.", victim->id);
        }

        log_line("Job %d -> Worker %d (preempted %d job(s))", j->id, w->id, nvictims);
        start_job_on(j, w);
        return 1;
    }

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
    if (j->ckpt && j->ckpt_len > 0) 
    {
        wbuf_t b;
        wb_init(&b);
        wb_u32(&b, (uint32_t)j->id);
        wb_blob(&b, j->ckpt, j->ckpt_len);
        conn_send_wb(w->conn, MSG_S_CHECKPOINT_PUT, &b);
        wb_free(&b);
        log_line("Sent checkpoint #%d (%u B) for Job %d to Worker %d",j->ckpt_seq, j->ckpt_len, j->id, w->id);
    }

    j->migrated_from = 0;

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

    for (int i = 0; i < g.njobs; i++) 
    {
        if (g.jobs[i]->held_for_job == j->id) 
        {
            g.jobs[i]->held_for_job = 0;
        }
    }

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
    
    if (j->attempts >= 1) 
    {
        notify_user(j->user, "[Event] Job %d (attempt %d) RUNNING on Worker %d.", j->id, j->attempts + 1, w->id);
    } 
    
    else 
    {
        notify_user(j->user, "[Event] Job %d RUNNING on Worker %d.", j->id, w->id);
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

        if (j->spec.prio == 1 && try_preempt(j))
            continue;
        if (g.algo == ALGO_FIFO)
            break;                            /* oldest job blocks the rest */
        /* PRIORITY: try the next job */
    }
    free(v);
}