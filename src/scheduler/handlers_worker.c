/* handlers_worker.c — everything a worker tells the scheduler. */
#include "sched.h"
#include "log.h"
#include "util.h"

#include <string.h>

void on_worker_register(peer_t *p, msg_t *m)
{
    rbuf_t r;
    rb_init(&r, m->data, m->len);
    uint32_t cores = rb_u32(&r), ram = rb_u32(&r), gpu = rb_u32(&r);
    uint32_t ncached = rb_u32(&r);
    if (r.err || cores == 0 || ram == 0) {
        log_line("Bad registration from %s; dropping", p->addr);
        p->conn->closed = 1;
        return;
    }
    worker_t *w = worker_create(p->conn, p->addr, cores, ram, gpu);
    if (!w) {
        p->conn->closed = 1;
        return;
    }
    for (uint32_t i = 0; i < ncached && !r.err; i++) {
        char h[SHA1_HEX_LEN + 8];
        if (rb_str(&r, h, sizeof h) == 0)
            worker_cache_add(w, h);
    }
    p->kind = PEER_WORKER;
    p->worker = w;

    wbuf_t b;
    wb_init(&b);
    wb_u32(&b, (uint32_t)w->id);
    conn_send_wb(p->conn, MSG_S_REGISTER_OK, &b);
    wb_free(&b);

    log_line("Worker %d connected. Cores: %u, RAM: %uMB, GPU: %u (from %s, %d cached binaries)",
             w->id, cores, ram, gpu, p->addr, w->ncached);
    sched_request_pass();
}

static void on_heartbeat(worker_t *w, msg_t *m)
{
    rbuf_t r;
    rb_init(&r, m->data, m->len);
    w->cpu_load = rb_u32(&r);
    w->njobs = rb_u32(&r);   /* TODO: decide whether you trust this or your own count */
    uint32_t n = rb_u32(&r);
    for (uint32_t i = 0; i < n && !r.err; i++) {
        uint32_t job_id = rb_u32(&r);
        uint64_t rss = rb_u64(&r), peak = rb_u64(&r), faults = rb_u64(&r), cpu = rb_u64(&r);
        job_t *j = job_get((int)job_id);
        if (j && j->worker_id == w->id) {
            j->rss_kb = rss;
            j->peak_rss_kb = peak;
            j->page_faults = faults;
            j->cpu_ms = cpu;
        }
    }
    w->last_hb_ms = now_ms();
    w->missed = 0;
    /* TODO(S4C): SUSPECTED -> ALIVE when a heartbeat arrives (not DRAINING/DEAD). */
    sched_request_pass();
}

void handle_worker_msg(peer_t *p, msg_t *m)
{
    worker_t *w = p->worker;
    switch (m->type) {
    case MSG_W_HEARTBEAT:
        on_heartbeat(w, m);
        break;
    case MSG_W_JOB_STARTED:
        /* Optional ack (u32 job_id, u32 pid). Useful for logs/debugging. */
        break;
    case MSG_W_JOB_OUTPUT: {
        rbuf_t r;
        rb_init(&r, m->data, m->len);
        uint32_t job_id = rb_u32(&r), n;
        const uint8_t *d = rb_blob(&r, &n);
        job_t *j = job_get((int)job_id);
        if (j && d)
            job_append_output(j, d, n);
        /* TODO(S6): forward (job_id, bytes) as MSG_S_LOG_DATA to every
         *   client whose follow_job == job_id. */
        break;
    }
    case MSG_W_JOB_DONE:
        /* TODO(S4B/S5E): decode (see PROTOCOL.md), free the job's resources
         *   on w, set COMPLETED / FAILED (+diagnosis) / or handle KILLED
         *   according to why you killed it (cancel/preempt/migrate), send
         *   the owner's [Event], end log-follows, trigger S8 dependents,
         *   sched_request_pass(). */
        log_line("TODO: JOB_DONE from worker %d not handled yet", w->id);
        break;
    case MSG_W_DRAIN:
        /* TODO(S9): worker_set_state(w, W_DRAINING, "drain requested locally");
         *   reply MSG_S_DRAIN_ACK. */
        log_line("TODO: DRAIN from worker %d not handled yet", w->id);
        break;
    case MSG_W_CACHE_INV:
        /* TODO(S13): replace w's cached set with the list in the message. */
        break;
    case MSG_W_CACHE_MISS:
        /* TODO(S13): worker_cache_remove(w, sha1); resend full file, then
         *   ASSIGN again with FILE_SENT. Not a failed attempt. */
        break;
    case MSG_W_CHECKPOINT:
        /* TODO(S14): store latest checkpoint for the job (ckpt, ckpt_len,
         *   ckpt_seq++, ckpt_ms = now). */
        break;
    default:
        log_line("Worker %d sent unexpected %s", w->id, msg_type_str(m->type));
        break;
    }
}
