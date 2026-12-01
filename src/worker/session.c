/*
 * session.c — registration, the worker event loop, heartbeats and the
 * handlers for messages coming from the scheduler.
 */
#include "worker.h"
#include "log.h"
#include "spec.h"
#include "util.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#include "sha1.h"

#define LOOP_TICK_MS 100

static struct {
    int in_progress;
    int fd;
    char sha1[SHA1_HEX_LEN + 1];
    char fname[256];
    char part_path[PATH_MAX_LEN];
    char final_path[PATH_MAX_LEN];
    uint64_t expected_size;
    uint64_t received_size;
    int failed;
    sha1_ctx_t ctx;
} g_file_rx;

int worker_register(void)
{
    static char hashes[4096][SHA1_HEX_LEN + 1];
    cache_evict(NULL);//trim first if the limit shrank since last run 
    int n = cache_list(hashes, 4096); // tell the scheduler what we have 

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
        // Section 5D: refresh live numbers.
        if (!s->exited) {
            proc_sample(s->pid, &s->rss_kb, &s->page_faults, &s->cpu_ms);
        }
            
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

// tell the scheduler which programs this worker still has.
static void send_cache_inventory(void)
{
    static char hashes[4096][SHA1_HEX_LEN + 1];
    int n = cache_list(hashes, 4096);

    wbuf_t b;
    wb_init(&b);
    wb_u32(&b, (uint32_t)n);
    for (int i = 0; i < n; i++)
        wb_str(&b, hashes[i]);
    conn_send_wb(W.conn, MSG_W_CACHE_INV, &b);
    wb_free(&b);
    log_line("Cache: sent inventory to scheduler (%d programs)", n);
}

static void send_cache_miss(uint32_t job_id, const char *sha1)
{
    wbuf_t b;
    wb_init(&b);
    wb_u32(&b, job_id);
    wb_str(&b, sha1);
    conn_send_wb(W.conn, MSG_W_CACHE_MISS, &b);
    wb_free(&b);
}

/* The job could not be started at all: report it as FAILED so the scheduler
 * frees its resources instead of thinking it's RUNNING forever.
 * Same JOB_DONE layout as runner_poll_output() (PROTOCOL.md). */
static void report_start_failure(job_slot_t *s, const char *why)
{
    wbuf_t b;
    wb_init(&b);
    wb_u32(&b, s->job_id);
    wb_u8(&b, OUTCOME_FAILED);
    wb_i32(&b, -1);          /* exit_code: never ran */
    wb_i32(&b, 0);           /* signal: none */
    wb_u8(&b, KILL_NONE);
    wb_str(&b, why);
    wb_u64(&b, 0);           /* peak RSS */
    conn_send_wb(W.conn, MSG_W_JOB_DONE, &b);
    wb_free(&b);
    log_line("Job %u FAILED: %s", s->job_id, why);
    slot_release(s);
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
        /* A job sent just before the scheduler processed our drain request is
         * already marked RUNNING here, so run it instead of dropping it
         * (refusing would leave it RUNNING forever); the drain waits for it. */
        if (W.draining)
            log_line("Job %u was assigned before the drain took effect; running it", job_id);
        log_line("Job %u ASSIGNED (%s, file_mode=%u)", job_id, spec.binary, file_mode);

        job_slot_t *s = slot_alloc(job_id);
        if (!s) {
            log_line("Job %u: no free slots available", job_id);
            break;
        }
        s->spec = spec;
        str_copy(s->sha1, sizeof s->sha1, sha1);

        char bin_path[PATH_MAX_LEN];
        const char *exec_path = NULL;

        if (file_mode == FILE_SENT || file_mode == FILE_CACHED) {
            if (cache_lookup(sha1, bin_path, sizeof bin_path) == 0) {
                exec_path = bin_path;
            } else if (file_mode == FILE_CACHED) {
                /* scheduler thought we had it, but it's gone */
                log_line("Cache miss for Job %u (sha1 %s)", job_id, sha1);
                send_cache_miss(job_id, sha1);
                break;
            } else if (s->transfer_retries == 0) {
                /* just sent, but not stored, ask once more */
                s->transfer_retries = 1;
                log_line("Job %u: program not stored after transfer, asking for it again", job_id);
                send_cache_miss(job_id, sha1);
                break;
            } else {
                // failed twice
                report_start_failure(s, "Program transfer failed twice (file not stored on worker)");
                break;
            }
        }

        if (runner_start(s, exec_path) == 0) {
            if (exec_path)
                cache_touch(exec_path);
            wbuf_t wb;
            wb_init(&wb);
            wb_u32(&wb, job_id);
            wb_u32(&wb, (uint32_t)s->pid);
            conn_send_wb(W.conn, MSG_W_JOB_STARTED, &wb);
            wb_free(&wb);
        } else {
            report_start_failure(s, "Worker could not start the job (see worker log)");
        }
        break;
    }
    case MSG_S_FILE_BEGIN: {
        char sha1[SHA1_HEX_LEN + 1];
        char fname[256];
        rb_str(&r, sha1, sizeof sha1);
        rb_str(&r, fname, sizeof fname);
        uint64_t size = rb_u64(&r);
        if (r.err) {
            log_line("Malformed FILE_BEGIN");
            break;
        }
        if (!is_sha1_hex(sha1)) {
            log_line("FILE_BEGIN with invalid sha1, ignored");
            break;
        }

        /* Clean up any interrupted previous transfer */
        if (g_file_rx.in_progress) {
            if (g_file_rx.fd >= 0)
                close(g_file_rx.fd);
            unlink(g_file_rx.part_path);
            memset(&g_file_rx, 0, sizeof g_file_rx);
            g_file_rx.fd = -1;
        }

        cache_init();

        const char *base = strrchr(fname, '/');
        base = base ? base + 1 : fname;
        if (!*base)
            base = "binary";

        snprintf(g_file_rx.part_path, sizeof g_file_rx.part_path, "%s/%s.%s.part",
                 cache_dir(), base, sha1);
        snprintf(g_file_rx.final_path, sizeof g_file_rx.final_path, "%s/%s.%s",
                 cache_dir(), base, sha1);

        g_file_rx.fd = open(g_file_rx.part_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (g_file_rx.fd < 0) {
            log_line("Failed to create '%s': %s", g_file_rx.part_path, strerror(errno));
            break;
        }

        str_copy(g_file_rx.sha1, sizeof g_file_rx.sha1, sha1);
        str_copy(g_file_rx.fname, sizeof g_file_rx.fname, base);
        g_file_rx.expected_size = size;
        g_file_rx.received_size = 0;
        g_file_rx.failed = 0;
        g_file_rx.in_progress = 1;
        sha1_init(&g_file_rx.ctx);

        log_line("Receiving binary '%s' (%s, %llu B)", base, sha1, (unsigned long long)size);
        break;
    }
    case MSG_S_FILE_CHUNK: {
        char sha1[SHA1_HEX_LEN + 1];
        rb_str(&r, sha1, sizeof sha1);
        uint32_t chunk_len = 0;
        const uint8_t *chunk_data = rb_blob(&r, &chunk_len);
        if (r.err || !chunk_data) {
            log_line("Malformed FILE_CHUNK");
            break;
        }

        if (g_file_rx.in_progress && g_file_rx.failed)
            break;            /* already gave up on this file; skip the rest quietly */
        if (!g_file_rx.in_progress || strcmp(g_file_rx.sha1, sha1) != 0 || g_file_rx.fd < 0) {
            log_line("Ignored unexpected FILE_CHUNK for sha1 %s", sha1);
            break;
        }

        size_t written = 0;
        while (written < chunk_len) {
            ssize_t nw = write(g_file_rx.fd, chunk_data + written, chunk_len - written);
            if (nw < 0 && errno == EINTR)
                continue;
            if (nw <= 0) {
                log_line("Error writing to '%s': %s", g_file_rx.part_path, strerror(errno));
                g_file_rx.failed = 1;     /* the file on disk is now incomplete */
                close(g_file_rx.fd);
                g_file_rx.fd = -1;
                unlink(g_file_rx.part_path);
                break;
            }
            written += (size_t)nw;
        }
        if (g_file_rx.failed)
            break; 

        sha1_update(&g_file_rx.ctx, chunk_data, chunk_len);
        g_file_rx.received_size += chunk_len;
        break;
    }
    case MSG_S_FILE_END: {
        char sha1[SHA1_HEX_LEN + 1];
        rb_str(&r, sha1, sizeof sha1);
        if (r.err) {
            log_line("Malformed FILE_END");
            break;
        }

        if (!g_file_rx.in_progress || strcmp(g_file_rx.sha1, sha1) != 0) {
            log_line("Ignored unexpected FILE_END for sha1 %s", sha1);
            break;
        }

        if (g_file_rx.fd >= 0) {
            close(g_file_rx.fd);
            g_file_rx.fd = -1;
        }
        g_file_rx.in_progress = 0;

        if (g_file_rx.failed || g_file_rx.received_size != g_file_rx.expected_size) {
            log_line("Transfer of '%s' failed (%llu of %llu B), discarded", g_file_rx.fname,
                     (unsigned long long)g_file_rx.received_size,
                     (unsigned long long)g_file_rx.expected_size);
            unlink(g_file_rx.part_path);
            g_file_rx.failed = 0;
            break;
        }

        uint8_t digest[20];
        sha1_final(&g_file_rx.ctx, digest);
        char hex[SHA1_HEX_LEN + 1];
        sha1_hex(digest, hex);

        if (strcasecmp(hex, sha1) != 0) {
            log_line("SHA-1 mismatch for '%s': expected %s, got %s",
                     g_file_rx.fname, sha1, hex);
            unlink(g_file_rx.part_path);
            break;
        }

        if (rename(g_file_rx.part_path, g_file_rx.final_path) < 0) {
            log_line("Failed to rename '%s' to '%s': %s",
                     g_file_rx.part_path, g_file_rx.final_path, strerror(errno));
            unlink(g_file_rx.part_path);
            break;
        }

        chmod(g_file_rx.final_path, 0755);
        log_line("Verified SHA-1 and stored binary '%s' (%s, %llu B)",
                 g_file_rx.fname, sha1, (unsigned long long)g_file_rx.received_size);

        /* keep the cache under its limit; never evict the file just stored */
        if (cache_evict(sha1) > 0)
            send_cache_inventory();
        break;
    }
    case MSG_S_CHECKPOINT_PUT: {
        uint32_t job_id = rb_u32(&r);
        uint32_t len = 0;
        const uint8_t *data = rb_blob(&r, &len);
        if (r.err || !data) {
            log_line("Malformed CHECKPOINT_PUT");
            break;
        }
        checkpoint_keep(job_id, data, len);
        break;
    }
    case MSG_S_KILL: {
        uint32_t job_id = rb_u32(&r);
        uint8_t reason = rb_u8(&r);
        if (r.err) {
            log_line("Malformed KILL");
            break;
        }
        if (reason != KILL_CANCEL && reason != KILL_PREEMPT && reason != KILL_MIGRATE) {
            log_line("KILL for Job %u with unknown reason %u", job_id, reason);
            break;
        }
        job_slot_t *s = slot_find(job_id);
        if (!s || !s->pid) {
            log_line("KILL for Job %u, but it isn't running here", job_id);
            break;
        }
        runner_kill(s, reason);
        break;
    }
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
        int reaped = runner_reap();        /* waitpid(WNOHANG) for every job */
        runner_enforce_limits(now);        /* wall-clock deadline, macOS RSS, migrate SIGKILL */
        if (reaped) {
            checkpoint_poll();             /* capture any final checkpoint on exit */
            runner_poll_output();          /* flush output & report JOB_DONE right away */
        }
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
