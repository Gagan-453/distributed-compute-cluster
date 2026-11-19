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

void workers_check_heartbeats(int64_t now)
{
    (void)now;
    /*
     * TODO(S4C, Milestone 2):
     *   for each worker not DEAD:
     *     missed = (now - last_hb_ms) / HEARTBEAT_INTERVAL_MS
     *     ALIVE     and missed >= SUSPECT_AFTER_MISSES -> SUSPECTED
     *     SUSPECTED and missed >= DEAD_AFTER_MISSES    -> DEAD (+ rescue jobs)
     *   (the "heartbeat arrives -> ALIVE" edge lives in the heartbeat handler)
     *   Decide what DRAINING workers do when they miss heartbeats.
     *   Request a scheduling pass after any rescue.
     */
}

void worker_connection_lost(worker_t *w)
{
    log_line("Worker %d connection closed", w->id);
    if (w->state == W_DRAINING) {
        worker_set_state(w, W_DEAD, "drained cleanly");
    }
    /*
     * TODO(S4C / S9): a closed TCP connection is a strong signal.
     *   - DRAINING worker that finished its jobs: a clean exit, nothing to
     *     rescue. Mark it DEAD (or remove it from `nodes`) — your call.
     *   - Otherwise: either declare it DEAD right away and rescue its jobs,
     *     or leave it to the heartbeat timeout. Document which you chose.
     *   Either way, w->conn becomes NULL after this returns: never send to it.
     */
    w->conn = NULL;
}
