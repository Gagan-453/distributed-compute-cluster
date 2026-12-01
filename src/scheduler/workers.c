/* workers.c — worker table, state changes, heartbeat bookkeeping. */
#include "sched.h"
#include "log.h"
#include "util.h"

#include <stdlib.h>
#include <string.h>

worker_t *worker_create(conn_t *c, const char *addr, uint32_t cores, uint32_t ram, uint32_t gpu)
{
    if (g.nworkers == g.cap_workers) {
        int nc = g.cap_workers ? g.cap_workers * 2 : 8;
        worker_t **nw = realloc(g.workers, (size_t)nc * sizeof *nw);
        if (!nw)
            return NULL;
        g.workers = nw;
        g.cap_workers = nc;
    }
    worker_t *w = calloc(1, sizeof *w);
    if (!w)
        return NULL;
    w->id = g.next_worker_id++;
    w->conn = c;
    w->state = W_ALIVE;
    str_copy(w->addr, sizeof w->addr, addr);
    w->cores_total = w->cores_free = cores;
    w->ram_total = w->ram_free = ram;
    w->gpu_total = w->gpu_free = gpu;
    w->last_hb_ms = now_ms();
    g.workers[g.nworkers++] = w;
    return w;
}

worker_t *worker_get(int id)
{
    for (int i = 0; i < g.nworkers; i++)
        if (g.workers[i]->id == id)
            return g.workers[i];
    return NULL;
}

void worker_set_state(worker_t *w, worker_state_t to, const char *why)
{
    if (w->state == to)
        return;
    log_line("Worker %d %s -> %s%s%s%s", w->id, worker_state_str(w->state), worker_state_str(to),
             why ? " (" : "", why ? why : "", why ? ")" : "");
    w->state = to;
    /* TODO(S3 events): warn the owners of jobs running on this worker
     *   ("[Event] WARNING: Worker 1001 SUSPECTED (missed heartbeat).").
     * TODO(S4C): on DEAD, rescue its jobs: RUNNING -> LOST -> QUEUED, or
     *   FAILED_PERMANENT once MAX_JOB_ATTEMPTS is used up. */
}

/* ---- Section 13: which binaries each worker has cached ---- */

int worker_cache_has(const worker_t *w, const char *sha1)
{
    for (int i = 0; i < w->ncached; i++)
        if (!strcmp(w->cached[i], sha1))
            return 1;
    return 0;
}

void worker_cache_add(worker_t *w, const char *sha1)
{
    if (strlen(sha1) != SHA1_HEX_LEN || worker_cache_has(w, sha1))
        return;
    if (w->ncached == w->cap_cached) {
        int nc = w->cap_cached ? w->cap_cached * 2 : 16;
        void *p = realloc(w->cached, (size_t)nc * sizeof *w->cached);
        if (!p)
            return;
        w->cached = p;
        w->cap_cached = nc;
    }
    str_copy(w->cached[w->ncached++], SHA1_HEX_LEN + 1, sha1);
}

void worker_cache_remove(worker_t *w, const char *sha1)
{
    for (int i = 0; i < w->ncached; i++) {
        if (!strcmp(w->cached[i], sha1)) {
            memcpy(w->cached[i], w->cached[w->ncached - 1], SHA1_HEX_LEN + 1);
            w->ncached--;
            return;
        }
    }
}

void worker_cache_clear(worker_t *w) { w->ncached = 0; }

/* ---- Section 4C ---- */

/* ---- Section 4C: Heartbeat checker ---- */

void workers_check_heartbeats(int64_t now)
{
    int need_pass = 0;

    // Step 1: Loop Through All Workers
    for (int i = 0; i < g.nworkers; i++) 
    {
        worker_t *w = g.workers[i];
        if (w->state == W_DEAD) continue;

        int64_t diff = now - w->last_hb_ms - 500;
        int missed = (diff > 0) ? (int)((diff) / HEARTBEAT_INTERVAL_MS) : 0;
        w->missed = missed;

        // Step 2: Transition ALIVE -> SUSPECTED 
        if (w->state == W_ALIVE && missed >= SUSPECT_AFTER_MISSES) 
        {
            worker_set_state(w, W_SUSPECTED, "missed heartbeat");

            for (int k = 0; k < g.njobs; k++) 
            {
                job_t *j = g.jobs[k];

                if (j->worker_id == w->id && j->state == JOB_RUNNING) 
                {
                    notify_user(j->user, "[Event] WARNING: Worker %d SUSPECTED (missed heartbeat).", w->id);
                }
            }
        }

        // Step 3: Transition SUSPECTED -> DEAD
        else if (w->state == W_SUSPECTED && missed >= DEAD_AFTER_MISSES) 
        {
            worker_set_state(w, W_DEAD, "3 missed heartbeats");
            need_pass = 1;
            w->cores_free = 0;
            w->ram_free = 0;
            w->gpu_free = 0;
            w->njobs = 0;

            for (int k = 0; k < g.njobs; k++) 
            {
                job_t *j = g.jobs[k];

                if (j->kill_ack_worker == w->id) {
                    j->kill_ack_worker = 0;
                }

                if (j->worker_id == w->id && j->state == JOB_RUNNING) 
                {
                    notify_user(j->user, "[Event] WARNING: Worker %d DEAD.", w->id);

                    if (j->migrating)
                    {
                        j->migrating = 0;
                        j->migrated_from = w->id;
                        j->worker_id = -1;
                        job_set_state(j, JOB_QUEUED, "migrated");
                        notify_user(j->user, "[Event] Job %d stopped on Worker %d and moved back to QUEUED; it resumes from checkpoint #%d.",
                                    j->id, w->id, j->ckpt_seq);
                        continue;
                    }

                    job_set_state(j, JOB_LOST, "worker DEAD");

                    j->attempts++;

                    if (j->attempts >= MAX_JOB_ATTEMPTS) 
                    {
                        job_set_state(j, JOB_FAILED_PERMANENT, "exceeded retry limit");
                        notify_user(j->user, "[Event] Job %d FAILED_PERMANENT.", j->id);
                    }
                    
                    else 
                    {
                        j->worker_id = -1;
                        job_set_state(j, JOB_QUEUED, "rescued");
                        notify_user(j->user, "[Event] Job %d (attempt %d) moved back to QUEUED.",j->id, j->attempts);
                    }
                }
            }
        }
    }

    // Step 4: Reschedule Rescued Jobs
    if (need_pass) 
    {
        sched_request_pass();
    }
}

void worker_connection_lost(worker_t *w)
{
    log_line("Worker %d connection closed", w->id);

    // Scenario A: Clean Exit
    if (w->state == W_DRAINING && w->njobs == 0) 
    {
        worker_set_state(w, W_DEAD, "drain complete");
        return;
    }

    // Scenario B: Sudden Crash
    if (w->state != W_DEAD) 
    {
        if (w->state == W_ALIVE) 
        {
            worker_set_state(w, W_SUSPECTED, "connection closed unexpectedly");

            for (int k = 0; k < g.njobs; k++) 
            {
                job_t *j = g.jobs[k];
                if (j->worker_id == w->id && j->state == JOB_RUNNING) 
                {
                    notify_user(j->user, "[Event] WARNING: Worker %d SUSPECTED (missed heartbeat).", w->id);
                }
            }
        }

        w->last_hb_ms = now_ms() - (DEAD_AFTER_MISSES * HEARTBEAT_INTERVAL_MS);
    }
    w->conn = NULL;
}
