/* checkpoint.c — watching and shipping job checkpoints (Section 14). */
#include "worker.h"
#include "log.h"
#include "wire.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>

#define MAX_CKPT_BYTES (64 * 1024)   /* spec: checkpoints stay small, a few KB */

/* If this job's checkpoint/state changed since we last sent it, send it now. */
void checkpoint_check(job_slot_t *s)
{
    char path[PATH_MAX_LEN + 32];
    snprintf(path, sizeof path, "%s/checkpoint/state", s->dir);

    /* O_NOFOLLOW: the job could make "state" a symlink to a file it can't read
     * (e.g. /etc/shadow); the worker runs as root and would send it out.
     * O_NONBLOCK: a FIFO named "state" must not freeze the worker on open. */
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0)
        return;                          /* no checkpoint yet */
    struct stat st;
    if (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode)) {
        close(fd);
        return;                          /* only a plain file counts */
    }
    int64_t mtime = ST_MTIME_NS(st);
    if (mtime == s->ckpt_mtime_ns) {
        close(fd);
        return;                          /* unchanged since the last send */
    }
    if (st.st_size > MAX_CKPT_BYTES) {
        log_line("Job %u: checkpoint too large (%lld B), not sent",
                 s->job_id, (long long)st.st_size);
        s->ckpt_mtime_ns = mtime;        /* don't log this every 500 ms */
        close(fd);
        return;
    }

    static uint8_t buf[MAX_CKPT_BYTES];
    size_t len = 0;
    while (len < sizeof buf) {
        ssize_t n = read(fd, buf + len, sizeof buf - len);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            break;                       /* end of file (or error) */
        len += (size_t)n;
    }
    close(fd);

    /* PROTOCOL.md: W_CHECKPOINT = u32 job_id, blob state */
    wbuf_t b;
    wb_init(&b);
    wb_u32(&b, s->job_id);
    wb_blob(&b, buf, (uint32_t)len);
    if (conn_send_wb(W.conn, MSG_W_CHECKPOINT, &b) == 0) {
        s->ckpt_mtime_ns = mtime;        /* remember only once it's really queued */
        log_line("Job %u: checkpoint sent (%zu B)", s->job_id, len);
    }
    wb_free(&b);
}

/* Called every 500 ms from the event loop. */
void checkpoint_poll(void)
{
    for (int i = 0; i < MAX_LOCAL_JOBS; i++) {
        job_slot_t *s = &W.jobs[i];
        if (s->used && s->pid && !s->exited)
            checkpoint_check(s);
    }
}