/*
 * runner.c — starting, limiting, watching and killing job processes
 * (Section 5). Only fork() + execvp(); never system().
 */
#define _GNU_SOURCE
#include "worker.h"
#include "log.h"
#include "util.h"
#include "wire.h"

#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <grp.h>
#include <pwd.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#ifdef __APPLE__
#include <libproc.h>
#endif

#define POLL_BUDGET (64 * 1024)

/* ---------------- slots ---------------- */

job_slot_t *slot_find(uint32_t job_id)
{
    for (int i = 0; i < MAX_LOCAL_JOBS; i++)
        if (W.jobs[i].used && W.jobs[i].job_id == job_id)
            return &W.jobs[i];
    return NULL;
}

job_slot_t *slot_alloc(uint32_t job_id)
{
    job_slot_t *s = slot_find(job_id);
    if (s)
        return s;
    for (int i = 0; i < MAX_LOCAL_JOBS; i++) {
        if (!W.jobs[i].used) {
            s = &W.jobs[i];
            memset(s, 0, sizeof *s);
            s->used = 1;
            s->job_id = job_id;
            snprintf(s->dir, sizeof s->dir, "/tmp/osn_job_%u", job_id);
            snprintf(s->out_path, sizeof s->out_path, "/tmp/osn_job_%u/output.log", job_id);
            return s;
        }
    }
    return NULL;
}

void slot_release(job_slot_t *s)
{
    free(s->pending_ckpt);
    memset(s, 0, sizeof *s);
}

int slots_active(void)
{
    int n = 0;
    for (int i = 0; i < MAX_LOCAL_JOBS; i++)
        if (W.jobs[i].used && W.jobs[i].pid)
            n++;
    return n;
}

/* ---------------- helpers ---------------- */

/* Child only: write the error to output.log and exit without running the job. */
static void child_die(const char *what)
{
    fprintf(stderr, "[worker] job setup failed at %s: %s\n", what, strerror(errno));
    _exit(JOB_SETUP_FAILED);
}

/* Copy src to dst and set its mode. */
static int copy_file(const char *src, const char *dst, mode_t mode)
{
    int in = open(src, O_RDONLY);
    if (in < 0)
        return -1;

    unlink(dst);
    
    int out = open(dst, O_WRONLY | O_CREAT | O_TRUNC, mode);
    if (out < 0) {
        close(in);
        return -1;
    }
    char buf[8192];
    ssize_t n;
    while ((n = read(in, buf, sizeof buf)) > 0) {
        for (char *p = buf; n > 0;) {
            ssize_t w = write(out, p, (size_t)n);
            if (w < 0) {
                if (errno == EINTR)
                    continue;
                close(in);
                close(out);
                return -1;
            }
            p += w;
            n -= w;
        }
    }
    close(in);
    if (fchmod(out, mode) < 0) { // umask may have removed the x bits
        close(out);
        return -1;
    }
    return close(out);
}

/* setrlimit that never tries to raise the hard limit. */
static int set_limit(int res, rlim_t soft, rlim_t hard)
{
    struct rlimit cur;
    if (getrlimit(res, &cur) == 0 && cur.rlim_max != RLIM_INFINITY && hard > cur.rlim_max)
        hard = cur.rlim_max;
    if (soft > hard)
        soft = hard;
    struct rlimit rl = { .rlim_cur = soft, .rlim_max = hard };
    return setrlimit(res, &rl);
}

/* Close every fd above stderr (e.g. the scheduler socket). */
static void close_inherited_fds(void)
{
    long max = sysconf(_SC_OPEN_MAX);
    if (max < 0 || max > 4096)
        max = 4096;
    for (int fd = STDERR_FILENO + 1; fd < max; fd++)
        close(fd);
}

/* nftw callback: delete one entry. */
static int rm_cb(const char *p, const struct stat *sb, int flag, struct FTW *f)
{
    (void)sb;
    (void)flag;
    (void)f;
    remove(p);
    return 0;
}

/* rm -rf a job directory. */
static void rm_job_dir(const char *dir)
{
    if (strncmp(dir, "/tmp/osn_job_", 13) != 0) // safety: only ever delete job dirs
        return;
    nftw(dir, rm_cb, 16, FTW_DEPTH | FTW_PHYS); // children first; don't follow symlinks
}

/* ---------------- starting a job ---------------- */

/*
 * cached_binary: path of the cached copy (Section 13) or NULL to run
 * s->spec.binary by name (PATH command / scheduler couldn't read it).
 */
int runner_start(job_slot_t *s, const char *cached_binary)
{
    // anything that may allocate is done before fork
    int as_root = (geteuid() == 0);
    uid_t nob_uid = 0;
    gid_t nob_gid = 0;
    if (as_root) {
        struct passwd *pw = getpwnam("nobody");
        if (!pw) {
            log_line("Job %u: user 'nobody' not found, refusing to run", s->job_id);
            return -1;
        }
        nob_uid = pw->pw_uid;
        nob_gid = pw->pw_gid;
    }
    char abs_bin[PATH_MAX_LEN];
    if (cached_binary) {
        if (!realpath(cached_binary, abs_bin)) {
            log_line("Job %u: cached binary %s missing: %s",
                     s->job_id, cached_binary, strerror(errno));
            return -1;
        }
        cached_binary = abs_bin;
    }
    const char *base = strrchr(s->spec.binary, '/');
    base = base ? base + 1 : s->spec.binary;

    rm_job_dir(s->dir);

    if (checkpoint_install(s) < 0)
        return -1;

    pid_t pid = fork();
    if (pid < 0) {
        log_line("fork failed for job %u: %s", s->job_id, strerror(errno));
        return -1;
    }

    if (pid == 0) {
        /* ======================= CHILD ======================= */
        setpgid(0, 0); // own group: worker's Ctrl+C (drain) must not reach the job
        signal(SIGPIPE, SIG_DFL); // ignored signals stay ignored across exec
        signal(SIGINT, SIG_DFL);
        sigset_t none;
        sigemptyset(&none);
        sigprocmask(SIG_SETMASK, &none, NULL);

        // 1. private working directory
        if (mkdir(s->dir, 0755) < 0 && errno != EEXIST)
            child_die("mkdir job dir");
        if (chdir(s->dir) < 0)
            child_die("chdir");

        // redirect output first so later failures show up in the log
        int lfd = open("output.log", O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (lfd < 0)
            child_die("open output.log");
        if (dup2(lfd, STDOUT_FILENO) < 0 || dup2(lfd, STDERR_FILENO) < 0)
            child_die("dup2 output.log");
        if (lfd > STDERR_FILENO)
            close(lfd);
        int nfd = open("/dev/null", O_RDONLY); // job must not read the worker's stdin
        if (nfd < 0 || dup2(nfd, STDIN_FILENO) < 0)
            child_die("stdin");
        if (nfd > STDERR_FILENO)
            close(nfd);

        if (mkdir("checkpoint", 0755) < 0 && errno != EEXIST)
            child_die("mkdir checkpoint");
        if (cached_binary && copy_file(cached_binary, base, 0755) < 0)
            child_die("copy binary");

        if (as_root) {
            if (chown(".", nob_uid, nob_gid) < 0 ||
                chown("checkpoint", nob_uid, nob_gid) < 0 ||
                chown("output.log", nob_uid, nob_gid) < 0 ||
                (cached_binary && chown(base, nob_uid, nob_gid) < 0))
                child_die("chown");
            if (chown("checkpoint/state", nob_uid, nob_gid) < 0 && errno != ENOENT)
                child_die("chown checkpoint"); /* ENOENT = no checkpoint: fine */
        }

        // drop privileges: groups, then gid, then uid
        if (as_root) {
            if (setgroups(0, NULL) < 0)
                child_die("setgroups");
            if (setgid(nob_gid) < 0)
                child_die("setgid");
            if (setuid(nob_uid) < 0)
                child_die("setuid");
            if (setuid(0) == 0) { // must not be able to get root back
                errno = EPERM;
                child_die("privilege drop");
            }
        }

        // CPU time: SIGXCPU at soft limit (soft == hard would send SIGKILL instead)
        if (set_limit(RLIMIT_CPU, (rlim_t)s->spec.time_sec, (rlim_t)s->spec.time_sec + 1) < 0)
            child_die("RLIMIT_CPU");

        // address space
        rlim_t bytes = (rlim_t)s->spec.ram_mb * 1024 * 1024;
#ifdef __APPLE__
        (void)set_limit(RLIMIT_AS, bytes, bytes); // not enforced on macOS; RSS checked in runner_enforce_limits
#else
        if (set_limit(RLIMIT_AS, bytes, bytes) < 0)
            child_die("RLIMIT_AS");
#endif

        // fork-bomb guard
        if (set_limit(RLIMIT_NPROC, JOB_NPROC_LIMIT, JOB_NPROC_LIMIT) < 0)
            child_die("RLIMIT_NPROC");

        close_inherited_fds();

        char ckdir[PATH_MAX_LEN + 16];
        snprintf(ckdir, sizeof ckdir, "%s/checkpoint", s->dir);
        setenv("OSN_CHECKPOINT_DIR", ckdir, 1);

        // a copied binary must be run as ./name, otherwise execvp searches PATH
        char prog[PATH_MAX_LEN + 4];
        if (cached_binary)
            snprintf(prog, sizeof prog, "./%s", base);
        else
            str_copy(prog, sizeof prog, s->spec.binary);
        char *av[MAX_JOB_ARGS + 2];
        int ac = 0;
        av[ac++] = prog;
        for (uint32_t i = 0; i < s->spec.argc; i++)
            av[ac++] = s->spec.argv[i];
        av[ac] = NULL;

        execvp(av[0], av);
        fprintf(stderr, "exec %s: %s\n", av[0], strerror(errno));
        _exit(127); // command not found (5E)
    }

    /* ======================= PARENT ======================= */
    setpgid(pid, pid); // set from both sides so kill(-pid) works immediately
    s->pid = pid;
    s->start_ms = now_ms();
    s->deadline_ms = s->start_ms + (int64_t)s->spec.time_sec * 1000;
    log_line("Job %u started (pid %d)", s->job_id, (int)pid);
    return 0;
}

/* ---------------- watching ---------------- */

int runner_reap(void)
{
    int reaped = 0;
    for (int i = 0; i < MAX_LOCAL_JOBS; i++) {
        job_slot_t *s = &W.jobs[i];
        if (!s->used || !s->pid || s->exited)
            continue;
        int st;
        pid_t r = waitpid(s->pid, &st, WNOHANG);
        if (r == s->pid) {
            s->exited = 1;
            s->wstatus = st;
            reaped = 1;
        }
    }
    return reaped;
}

void runner_enforce_limits(int64_t now)
{
    for (int i = 0; i < MAX_LOCAL_JOBS; i++) {
        job_slot_t *s = &W.jobs[i];
        if (!s->used || !s->pid || s->exited)
            continue;

        /* a migrated job got SIGTERM; if it is still alive 2 s later, force it */
        if (s->kill_reason == KILL_MIGRATE && s->sigkill_at_ms && now >= s->sigkill_at_ms) {
            kill(-s->pid, SIGKILL);
            s->sigkill_at_ms = 0;              /* only once */
            log_line("Job %u still running %d ms after SIGTERM: sent SIGKILL",
                     s->job_id, MIGRATE_GRACE_MS);
            continue;
        }
        if (s->kill_reason)
            continue; 

        if (now >= s->deadline_ms) {
            s->kill_reason = KILL_TIMEOUT;
            kill(-s->pid, SIGKILL); // whole process group
            log_line("Job %u killed: wall-clock timeout (%us)", s->job_id, s->spec.time_sec);
            continue;
        }

#ifdef __APPLE__
        struct proc_taskinfo ti;
        if (proc_pidinfo(s->pid, PROC_PIDTASKINFO, 0, &ti, sizeof ti) == (int)sizeof ti &&
            ti.pti_resident_size > (uint64_t)s->spec.ram_mb * 1024 * 1024) {
            s->kill_reason = KILL_MEMORY;
            kill(-s->pid, SIGKILL);
            log_line("Job %u killed: memory limit exceeded (%uMB)", s->job_id, s->spec.ram_mb);
            continue;
        }
#endif

    }
}


/* Send new output of every job; when a job is done and flushed, report and clean up. */
void runner_poll_output(void)
{
    static uint8_t buf[FILE_CHUNK_SIZE];

    for (int i = 0; i < MAX_LOCAL_JOBS; i++) {
        job_slot_t *s = &W.jobs[i];
        if (!s->used || !s->pid)
            continue;

        // sample every 500 ms so a short spike still counts to the peak 
        if (!s->exited &&
            proc_sample(s->pid, &s->rss_kb, &s->page_faults, &s->cpu_ms) == 0 &&
            s->rss_kb > s->peak_rss_kb)
            s->peak_rss_kb = s->rss_kb;

        int was_exited = s->exited;
        int at_eof = 0;

        int fd = open(s->out_path, O_RDONLY);
        if (fd < 0) {
            if (errno != ENOENT)
                continue;
            at_eof = 1; // log not created yet, or child died before creating it
        } else {
            size_t sent = 0;
            while (sent < POLL_BUDGET) { // cap per tick so heartbeats aren't starved
                ssize_t n = pread(fd, buf, sizeof buf, (off_t)s->out_sent);
                if (n < 0) {
                    if (errno == EINTR)
                        continue;
                    break;
                }
                if (n == 0) {
                    at_eof = 1;
                    break;
                }
                wbuf_t b;
                wb_init(&b);
                wb_u32(&b, s->job_id);
                wb_blob(&b, buf, (uint32_t)n);
                int rc = b.err ? -1 : conn_send_wb(W.conn, MSG_W_JOB_OUTPUT, &b); 
                wb_free(&b);
                if (rc < 0)
                    break;
                s->out_sent += (uint64_t)n;
                sent += (size_t)n;
            }
            close(fd);
        }

        if (!(was_exited && at_eof))
            continue;

        checkpoint_check(s);

        char reason[256];
        diagnose(s, reason, sizeof reason);
        
        int ok = !s->kill_reason && WIFEXITED(s->wstatus) && WEXITSTATUS(s->wstatus) == 0;
        uint8_t outcome;
        if (s->kill_reason == KILL_CANCEL || s->kill_reason == KILL_PREEMPT ||
            s->kill_reason == KILL_MIGRATE)
            outcome = OUTCOME_KILLED;
        else
            outcome = ok ? OUTCOME_COMPLETED : OUTCOME_FAILED;
        int32_t exit_code = WIFEXITED(s->wstatus) ? WEXITSTATUS(s->wstatus) : -1;
        int32_t sig = WIFSIGNALED(s->wstatus) ? WTERMSIG(s->wstatus) : 0;
        wbuf_t b;
        wb_init(&b);
        wb_u32(&b, s->job_id);
        wb_u8(&b, outcome);
        wb_i32(&b, exit_code);
        wb_i32(&b, sig);
        wb_u8(&b, (uint8_t)s->kill_reason);
        wb_str(&b, reason);
        wb_u64(&b, s->peak_rss_kb);
        if (!b.err)
            conn_send_wb(W.conn, MSG_W_JOB_DONE, &b);
        wb_free(&b);

        log_line("Job %u %s: %s (peak RAM %llu KB)", s->job_id, ok ? "COMPLETED" : "FAILED", reason, (unsigned long long)s->peak_rss_kb);
        rm_job_dir(s->dir);
        slot_release(s);
    }
}

/*
 * Kill a job because the scheduler asked (cancel / preempt / migrate).
 * runner_reap() collects it with waitpid(), then runner_poll_output()
 * sends the last output and JOB_DONE with OUTCOME_KILLED.
 */
void runner_kill(job_slot_t *s, int reason)
{
    if (!s || !s->pid || s->exited || s->kill_reason) return;   /* not started, already dead, or already being killed */

    s->kill_reason = reason;
    if (reason == KILL_MIGRATE){
        kill(-s->pid, SIGTERM);
        s->sigkill_at_ms = now_ms() + MIGRATE_GRACE_MS;
        log_line("Job %u sent SIGTERM (migrate), SIGKILL in %d ms", s->job_id, MIGRATE_GRACE_MS);
    } else {
        kill(-s->pid, SIGKILL);   /* whole process group */
        log_line("Job %u killed (%s)", s->job_id,
                 reason == KILL_PREEMPT ? "preempted" : "cancelled");
    }
}

/* Kill and clean up every job after losing the scheduler. */
void runner_kill_all(void)
{
    for (int i = 0; i < MAX_LOCAL_JOBS; i++) {
        job_slot_t *s = &W.jobs[i];
        if (!s->used)
            continue;
        if (s->pid && !s->exited) {
            kill(-s->pid, SIGKILL); // whole process group
            while (waitpid(s->pid, NULL, 0) < 0 && errno == EINTR) // blocking is fine: SIGKILL can't be ignored
                ;
            log_line("Job %u killed: lost connection to scheduler", s->job_id);
        }
        rm_job_dir(s->dir);
        slot_release(s);
    }
}