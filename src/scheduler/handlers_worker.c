/* handlers_worker.c — everything a worker tells the scheduler. */
#include "sched.h"
#include "log.h"
#include "util.h"
#include "spec.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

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
    uint32_t reported_njobs = rb_u32(&r);
    (void)reported_njobs; /* scheduler maintains authoritative w->njobs */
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
    
    if (w->state == W_SUSPECTED)
    {
        worker_set_state(w,W_ALIVE,"heartbeat received");
    }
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
        if (j && d && n > 0)
            job_append_output(j, d, n);
        if (d && n > 0)
            notify_log_data((int)job_id, d, n);
        break;
    }
    case MSG_W_JOB_DONE: {
        rbuf_t r;
        rb_init(&r, m->data, m->len);

        uint32_t job_id = rb_u32(&r);
        uint8_t outcome = rb_u8(&r);
        int32_t exit_code = rb_i32(&r);
        int32_t sig = rb_i32(&r);
        uint8_t kill_reason = rb_u8(&r);
        char diag[256];
        rb_str(&r, diag, sizeof diag);
        uint64_t peak_rss = rb_u64(&r);

        if (r.err) 
        {
            log_line("ERROR: Malformed MSG_W_JOB_DONE from Worker %d", w->id);
            break;
        }

        (void)sig;

        job_t *j = job_get((int)job_id);
        if (!j) 
        {
            log_line("Worker %d reported unknown job %u done", w->id, job_id);
            break;
        }

        if (j->kill_ack_worker == w->id)
        {
            j->kill_ack_worker = 0;
            sched_request_pass();
            break;
        }

        if (j->worker_id != w->id) 
        {
            break;
        }

        if (j->state != JOB_RUNNING) 
        {
            log_line("WARNING: Worker %d reported Job %u done, but job is in state %s",
            w->id, job_id, job_state_str(j->state));
            break;
        }

        w->cores_free += j->spec.cores;
        w->ram_free   += j->spec.ram_mb;
        w->gpu_free   += j->spec.gpu;
        if (w->njobs > 0) w->njobs--;

        j->exit_code   = exit_code;
        j->peak_rss_kb = peak_rss;
        str_copy(j->reason, sizeof j->reason, diag);

        if ((outcome == OUTCOME_KILLED && kill_reason == KILL_CANCEL) || j->cancel_user[0])
        {
            j->migrating = 0;
            char detail[128];
            snprintf(detail, sizeof detail, "requested by %s", j->cancel_user[0] ? j->cancel_user : "user");
            if (j->cancel_user[0])
                notify_user(j->user, "[Event] Job %d RUNNING -> CANCELLED (requested by %s).", j->id, j->cancel_user);
            else
                notify_user(j->user, "[Event] Job %d RUNNING -> CANCELLED.", j->id);
            job_set_state(j, JOB_CANCELLED, detail);
            char footer[128];
            snprintf(footer, sizeof footer, "-- Job %u finished --", j->id);
            notify_log_end(j->id, footer);
        }
        else if (j->migrating || (outcome == OUTCOME_KILLED && kill_reason == KILL_MIGRATE))
        {
            j->migrating = 0;
            j->migrated_from = w->id;
            j->worker_id = -1;
            job_set_state(j, JOB_QUEUED, "migrated");
            notify_user(j->user, "[Event] Job %d stopped on Worker %d and moved back to QUEUED; it resumes from checkpoint #%d.",
                        j->id, w->id, j->ckpt_seq);
        }
        else if (outcome == OUTCOME_COMPLETED) 
        {
            notify_user(j->user, "[Event] Job %d COMPLETED successfully.", j->id);
            job_set_state(j, JOB_COMPLETED, "exit 0");
            char footer[128];
            snprintf(footer, sizeof footer, "-- Job %u finished --", j->id);
            notify_log_end(j->id, footer);
        } 
        else 
        {
            notify_user(j->user, "[Event] Job %d FAILED. Reason: %s.", j->id, diag);
            job_set_state(j, JOB_FAILED, diag);
            char footer[128];
            snprintf(footer, sizeof footer, "-- Job %u finished --", j->id);
            notify_log_end(j->id, footer);
        }

        sched_request_pass();
        break;
    }
    case MSG_W_DRAIN:
        worker_set_state(w, W_DRAINING, "drain requested locally");
        conn_send_empty(w->conn, MSG_S_DRAIN_ACK);
        break;
    case MSG_W_CACHE_INV: {
        rbuf_t r;
        rb_init(&r, m->data, m->len);
        uint32_t n = rb_u32(&r);
        worker_cache_clear(w);
        for (uint32_t i = 0; i < n && !r.err; i++) {
            char sha1[SHA1_HEX_LEN + 1];
            rb_str(&r, sha1, sizeof sha1);
            if (!r.err && sha1[0])
                worker_cache_add(w, sha1);
        }
        log_line("Worker %d cache inventory updated: %d binaries", w->id, w->ncached);
        break;
    }
    case MSG_W_CACHE_MISS: {
        rbuf_t r;
        rb_init(&r, m->data, m->len);
        uint32_t job_id = rb_u32(&r);
        char sha1[SHA1_HEX_LEN + 1];
        rb_str(&r, sha1, sizeof sha1);
        if (r.err) break;
        log_line("Worker %d reported cache miss for Job %u (sha1 %s)", w->id, job_id, sha1);
        worker_cache_remove(w, sha1);
        job_t *j = job_get((int)job_id);
        if (j && j->state == JOB_RUNNING && j->worker_id == w->id && j->has_file) {
            const char *fname = strrchr(j->spec.binary, '/');
            fname = fname ? fname + 1 : j->spec.binary;
            if (!*fname) fname = "binary";

            stream_binary_to_worker(w, j, fname);
            worker_cache_add(w, j->sha1);

            wbuf_t b;
            wb_init(&b);
            wb_u32(&b, (uint32_t)j->id);
            spec_encode(&b, &j->spec);
            wb_u8(&b, FILE_SENT);
            wb_str(&b, j->sha1);
            wb_str(&b, fname);
            conn_send_wb(w->conn, MSG_S_ASSIGN, &b);
            wb_free(&b);
            log_line("Job %d: resent binary '%s' (sha1 %.8s...) to Worker %d after cache miss",
                     j->id, fname, j->sha1, w->id);
        }
        break;
    }
    case MSG_W_CHECKPOINT: {

        rbuf_t r;
        rb_init(&r, m->data, m->len);

        uint32_t job_id = rb_u32(&r);
        uint32_t len = 0;
        const uint8_t *blob = rb_blob(&r, &len);

        if (r.err || !blob) break;

        job_t *j = job_get((int)job_id);
        if (!j) break;

        free(j->ckpt);
        j->ckpt = malloc(len > 0 ? len : 1);
        if (j->ckpt && len > 0) 
        {
            memcpy(j->ckpt, blob, len);
        }

        j->ckpt_len = len;
        j->ckpt_seq++;
        j->ckpt_ms  = now_ms();

        log_line("Job %d saved checkpoint #%d (%u bytes)", j->id, j->ckpt_seq, len);
        break;
    }
    default:
        log_line("Worker %d sent unexpected %s", w->id, msg_type_str(m->type));
        break;
    }
}
