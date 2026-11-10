/*
 * session.c — registration, the worker event loop, heartbeats and the
 * handlers for messages coming from the scheduler.
 */
#include "worker.h"
#include "log.h"
#include "spec.h"
#include "util.h"

#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define LOOP_TICK_MS 100

int worker_register(void)
{
    static char hashes[4096][SHA1_HEX_LEN + 1];
    int n = cache_list(hashes, 4096);   /* Section 13: tell the scheduler what we have */

    wbuf_t b;
    wb_init(&b);
    wb_u32(&b, W.cores);
    wb_u32(&b, W.ram_mb);
    wb_u32(&b, W.gpu);
    wb_u32(&b, (uint32_t)n);
    for (int i = 0; i < n; i++)
        wb_str(&b, hashes[i]);
    int bad = conn_send_wb(W.conn, MSG_W_REGISTER, &b);
    wb_free(&b);
    if (bad || conn_flush_blocking(W.conn) < 0)
        return -1;

    msg_t m;
    if (conn_recv_blocking(W.conn, &m, 5000) != 1) {
        log_line("No registration reply from scheduler");
        return -1;
    }
    if (m.type != MSG_S_REGISTER_OK) {
        log_line("Unexpected reply to registration: %s", msg_type_str(m.type));
        msg_free(&m);
        return -1;
    }
    rbuf_t r;
    rb_init(&r, m.data, m.len);
    W.id = (int)rb_u32(&r);
    msg_free(&m);

    log_set_id(W.id);
    log_line("Registered successfully. ID: %d. Capacity: %u Cores, %uMB RAM, %u GPU.",
             W.id, W.cores, W.ram_mb, W.gpu);
    log_line("Heartbeat active. Waiting for jobs...");
    return 0;
}

static void send_heartbeat(void)
{
    wbuf_t b;
    wb_init(&b);
    wb_u32(&b, cpu_load_pct(W.cores));
    wb_u32(&b, (uint32_t)slots_active());
    wb_u32(&b, (uint32_t)slots_active());
    for (int i = 0; i < MAX_LOCAL_JOBS; i++) {
        job_slot_t *s = &W.jobs[i];
        if (!s->used || !s->pid)
            continue;
        /* Section 5D: refresh live numbers. proc_sample() is a TODO. */
        if (!s->exited)
            proc_sample(s->pid, &s->rss_kb, &s->page_faults, &s->cpu_ms);
        if (s->rss_kb > s->peak_rss_kb)
            s->peak_rss_kb = s->rss_kb;
        wb_u32(&b, s->job_id);
        wb_u64(&b, s->rss_kb);
        wb_u64(&b, s->peak_rss_kb);
        wb_u64(&b, s->page_faults);
        wb_u64(&b, s->cpu_ms);
    }
    conn_send_wb(W.conn, MSG_W_HEARTBEAT, &b);
    wb_free(&b);
}

static void begin_drain(const char *how)
{
    if (W.draining)
        return;
    W.draining = 1;
    log_line("Draining initiated %s.", how);
    conn_send_empty(W.conn, MSG_W_DRAIN);
    /* TODO(S9): refuse/ignore new ASSIGNs from now on (the scheduler
     *   shouldn't send any once it marked us DRAINING). */
}

static void handle_stdin_line(const char *line)
{
    if (!strcmp(line, "drain"))
        begin_drain("locally");
    else if (!strcmp(line, "help"))
        printf("commands: drain, help\n");
    else if (line[0])
        printf("unknown command '%s' (try: drain)\n", line);
    if (isatty(STDIN_FILENO)) {
        printf("worker> ");
        fflush(stdout);
    }
}

static void handle_sched_msg(msg_t *m)
{
    rbuf_t r;
    rb_init(&r, m->data, m->len);
    switch (m->type) {
    case MSG_S_ASSIGN: {
        uint32_t job_id = rb_u32(&r);
        job_spec_t spec;
        spec_decode(&r, &spec);            /* errors show up in r.err */
        uint8_t file_mode = rb_u8(&r);
        char sha1[SHA1_HEX_LEN + 1], fname[256];
        rb_str(&r, sha1, sizeof sha1);
        rb_str(&r, fname, sizeof fname);
        if (r.err) {
            log_line("Malformed ASSIGN");
            break;
        }
        log_line("Job %u ASSIGNED (%s, file_mode=%u)", job_id, spec.binary, file_mode);
        /*
         * TODO(S5A/S13/S14):
         *   s = slot_alloc(job_id)  (it may already exist if a checkpoint arrived first)
         *   s->spec = spec;
         *   FILE_CACHED: cache_lookup(sha1) -> if missing send MSG_W_CACHE_MISS and wait
         *   FILE_SENT:   the file was just stored by the FILE_* handlers
         *   FILE_NONE:   run spec.binary by name
         *   runner_start(s, path_or_NULL); send MSG_W_JOB_STARTED (job_id, pid)
         */
        break;
    }
    case MSG_S_FILE_BEGIN:
    case MSG_S_FILE_CHUNK:
    case MSG_S_FILE_END:
        /* TODO(S13): write into cache_dir()/<name>.<sha1>.part, verify the
         *   hash on END, rename into place, chmod 0755, enforce the size
         *   limit (LRU), send MSG_W_CACHE_INV after evicting. */
        break;
    case MSG_S_CHECKPOINT_PUT:
        /* TODO(S14): keep the bytes in slot->pending_ckpt until ASSIGN;
         *   write them to <dir>/checkpoint/state before the job starts. */
        break;
    case MSG_S_KILL:
        /* TODO(S5C/S10/S14): u32 job_id, u8 reason -> runner_kill(s, reason) */
        break;
    case MSG_S_DRAIN_ACK:
        log_line("Scheduler acknowledged drain.");
        break;
    default:
        log_line("Unexpected %s from scheduler", msg_type_str(m->type));
        break;
    }
}

int worker_session(void)
{
    linebuf_t lb = {.len = 0};
    int64_t next_hb = now_ms();          /* send one right away */
    int64_t next_poll = now_ms() + OUTPUT_POLL_MS;

    if (W.stdin_open && isatty(STDIN_FILENO)) {
        printf("worker> ");
        fflush(stdout);
    }

    for (;;) {
        struct pollfd p[2];
        p[0] = (struct pollfd){W.stdin_open ? STDIN_FILENO : -1, POLLIN, 0};
        p[1] = (struct pollfd){W.conn->fd, (short)(POLLIN | (conn_pending(W.conn) ? POLLOUT : 0)), 0};
        int pr = poll(p, 2, LOOP_TICK_MS);
        if (pr < 0 && errno != EINTR) {
            log_line("poll: %s", strerror(errno));
            return SESSION_LOST;
        }

        if (g_sigint) {
            g_sigint = 0;
            begin_drain("by Ctrl+C");
        }

        if (pr > 0 && (p[0].revents & (POLLIN | POLLHUP))) {
            int rr = linebuf_read(&lb, STDIN_FILENO);
            if (rr <= 0)
                W.stdin_open = 0;   /* EOF (e.g. started with < /dev/null) */
            char line[512];
            while (linebuf_next(&lb, line, sizeof line))
                handle_stdin_line(line);
        }

        if (pr > 0 && (p[1].revents & (POLLIN | POLLHUP | POLLERR))) {
            int rr = conn_read(W.conn);
            msg_t m;
            int rc;
            while ((rc = conn_next_msg(W.conn, &m)) == 1) {
                handle_sched_msg(&m);
                msg_free(&m);
            }
            if (rc < 0 || rr == 0 || rr == -1)
                return SESSION_LOST;
        }

        int64_t now = now_ms();
        runner_reap();                     /* waitpid(WNOHANG) for every job */
        runner_enforce_limits(now);        /* wall-clock deadline, macOS RSS, migrate SIGKILL */
        if (now >= next_poll) {
            next_poll = now + OUTPUT_POLL_MS;
            runner_poll_output();          /* 5B: ship new output, finish done jobs */
            checkpoint_poll();             /* 14 */
        }
        if (now >= next_hb) {
            next_hb = now + HEARTBEAT_INTERVAL_MS;
            send_heartbeat();
        }

        if (conn_flush(W.conn) < 0)
            return SESSION_LOST;

        if (W.draining && slots_active() == 0 && !conn_pending(W.conn)) {
            log_line("Drain complete (0 active jobs). Exiting gracefully.");
            return SESSION_DRAINED;
        }
    }
}
