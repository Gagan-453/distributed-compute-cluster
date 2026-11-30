/* checkpoint.c — watching and shipping job checkpoints (Section 14). */
#include "worker.h"
#include "log.h"
#include "wire.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>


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

/* 14: S_CHECKPOINT_PUT arrives before ASSIGN. Keep a copy in the job's
 * slot until the job starts. */
int checkpoint_keep(uint32_t job_id, const uint8_t *data, uint32_t len)
{
    if (len > MAX_CKPT_BYTES) {
        log_line("Job %u: checkpoint from scheduler too large (%u B), ignored", job_id, len);
        return -1;
    }
    job_slot_t *s = slot_alloc(job_id);     /* ASSIGN will find this same slot */
    if (!s) {
        log_line("Job %u: no free slot for its checkpoint", job_id);
        return -1;
    }
    if (s->pid) {
        log_line("Job %u: checkpoint arrived but the job is already running, ignored", job_id);
        return -1;
    }
    uint8_t *copy = malloc(len ? len : 1);   /* the message buffer is freed after this */
    if (!copy)
        return -1;
    if (len)
        memcpy(copy, data, len);
    free(s->pending_ckpt);                   /* a newer one replaces an older one */
    s->pending_ckpt = copy;
    s->pending_ckpt_len = len;
    log_line("Job %u: checkpoint received (%u B), will install before start", job_id, len);
    return 0;
}

int checkpoint_install(job_slot_t *s)
{
    if (!s->pending_ckpt)
        return 0; 

    char ckdir[PATH_MAX_LEN + 16], tmp[PATH_MAX_LEN + 32], state[PATH_MAX_LEN + 32];
    snprintf(ckdir, sizeof ckdir, "%s/checkpoint", s->dir);
    snprintf(tmp, sizeof tmp, "%s/state.tmp", ckdir);
    snprintf(state, sizeof state, "%s/state", ckdir);

    if ((mkdir(s->dir, 0755) < 0 && errno != EEXIST) ||
        (mkdir(ckdir, 0755) < 0 && errno != EEXIST)) {
        log_line("Job %u: cannot create %s: %s", s->job_id, ckdir, strerror(errno));
        return -1;
    }

    // write a temp file, then rename(): nobody ever sees half a checkpoint 
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0644);
    if (fd < 0) {
        log_line("Job %u: cannot write checkpoint: %s", s->job_id, strerror(errno));
        return -1;
    }
    size_t done = 0;
    while (done < s->pending_ckpt_len) {
        ssize_t n = write(fd, s->pending_ckpt + done, s->pending_ckpt_len - done);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0) {
            log_line("Job %u: cannot write checkpoint: %s", s->job_id, strerror(errno));
            close(fd);
            unlink(tmp);
            return -1;
        }
        done += (size_t)n;
    }
    close(fd);
    if (rename(tmp, state) < 0) {
        log_line("Job %u: cannot install checkpoint: %s", s->job_id, strerror(errno));
        unlink(tmp);
        return -1;
    }

    /* remember its timestamp so checkpoint_check() doesn't send it straight back */
    struct stat st;
    if (stat(state, &st) == 0)
        s->ckpt_mtime_ns = ST_MTIME_NS(st);

    log_line("Job %u: installed checkpoint (%u B)", s->job_id, s->pending_ckpt_len);
    free(s->pending_ckpt);
    s->pending_ckpt = NULL;
    s->pending_ckpt_len = 0;
    return 0;
}