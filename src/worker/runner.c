/*
 * runner.c — starting, limiting, watching and killing job processes
 * (Section 5). Only fork() + execvp(); never system().
 */
#include "worker.h"
#include "log.h"
#include "util.h"

#include <errno.h>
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

/* ---------------- starting a job ---------------- */

/*
 * cached_binary: path of the cached copy (Section 13) or NULL to run
 * s->spec.binary by name (PATH command / scheduler couldn't read it).
 */
int runner_start(job_slot_t *s, const char *cached_binary)
{
    /* Parent-side prep you may want here (before fork):
     *   - look up "nobody" once: getpwnam("nobody") -> uid/gid
     *   - TODO(S14): if s->pending_ckpt, it must end up in
     *     <dir>/checkpoint/state before the job starts. */

    pid_t pid = fork();
    if (pid < 0) {
        log_line("fork failed for job %u: %s", s->job_id, strerror(errno));
        return -1;
    }

    if (pid == 0) {
        /* ======================= CHILD ======================= */

        /* Leave the worker's process group: otherwise Ctrl+C in the
         * worker's terminal (= drain!) would also SIGINT every job.
         * Bonus: kill(-pid, SIGKILL) now kills the job's whole group. */
        setpgid(0, 0);

        /* exec keeps ignored signals ignored: undo what the worker set. */
        signal(SIGPIPE, SIG_DFL);
        signal(SIGINT, SIG_DFL);
        sigset_t none;
        sigemptyset(&none);
        sigprocmask(SIG_SETMASK, &none, NULL);

        /* The spec's five steps, IN THIS ORDER (Section 5A):
         *
         * TODO 1. mkdir /tmp/osn_job_<id> (s->dir), chdir into it. If
         *         cached_binary != NULL, copy it in (chmod 0755). Create
         *         <dir>/checkpoint (OSN_CHECKPOINT_DIR, Section 14).
         *         If root: chown -R the dir to nobody.
         * TODO 2. If root: setgid(nobody_gid) THEN setuid(nobody_uid).
         *         Check both return values; on failure _exit() without
         *         exec (pick an exit code and diagnose it). Consider
         *         setgroups(0, NULL) before setgid so root's supplementary
         *         groups don't leak.
         * TODO 3. setrlimit(RLIMIT_CPU, {time, time})
         * TODO 4. setrlimit(RLIMIT_AS,  {ram*1024*1024, same})   (ignored on macOS)
         * TODO 5. setrlimit(RLIMIT_NPROC, {JOB_NPROC_LIMIT, same})
         *
         * TODO 5B: open <dir>/output.log, dup2 onto STDOUT and STDERR.
         *          Do this early enough that failures in later steps are
         *          visible in the log. Close stdin (or point it at /dev/null).
         */

        char ckdir[PATH_MAX_LEN + 16];
        snprintf(ckdir, sizeof ckdir, "%s/checkpoint", s->dir);
        setenv("OSN_CHECKPOINT_DIR", ckdir, 1);

        /* argv: [program, extra args..., NULL]. A copied binary must be
         * run as "./name" — without a slash execvp() searches PATH. */
        char prog[PATH_MAX_LEN + 4];
        if (cached_binary) {
            const char *base = strrchr(s->spec.binary, '/');
            snprintf(prog, sizeof prog, "./%s", base ? base + 1 : s->spec.binary);
        } else {
            str_copy(prog, sizeof prog, s->spec.binary);
        }
        char *av[MAX_JOB_ARGS + 2];
        int ac = 0;
        av[ac++] = prog;
        for (uint32_t i = 0; i < s->spec.argc; i++)
            av[ac++] = s->spec.argv[i];
        av[ac] = NULL;

        execvp(av[0], av);
        /* Only reached if exec failed. 127 = "command not found" (5E). */
        fprintf(stderr, "exec %s: %s\n", av[0], strerror(errno));
        _exit(127);
    }

    /* ======================= PARENT ======================= */
    s->pid = pid;
    s->start_ms = now_ms();
    s->deadline_ms = s->start_ms + (int64_t)s->spec.time_sec * 1000;
    log_line("Job %u started (pid %d)", s->job_id, (int)pid);
    return 0;
}

/* ---------------- watching ---------------- */

void runner_reap(void)
{
    for (int i = 0; i < MAX_LOCAL_JOBS; i++) {
        job_slot_t *s = &W.jobs[i];
        if (!s->used || !s->pid || s->exited)
            continue;
        int st;
        pid_t r = waitpid(s->pid, &st, WNOHANG);
        if (r == s->pid) {
            s->exited = 1;
            s->wstatus = st;
            /* Don't report yet: runner_poll_output() sends the last bytes
             * of output first, then JOB_DONE (Section 5B ordering). */
        }
    }
}

void runner_enforce_limits(int64_t now)
{
    (void)now;
    /*
     * TODO(S5A): for each running slot:
     *   - now >= deadline_ms -> kill_reason = KILL_TIMEOUT; kill(-pid, SIGKILL)
     *   - macOS only (#ifdef __APPLE__): RSS > ram -> KILL_MEMORY; SIGKILL
     *   - TODO(S14): sigkill_at_ms set and passed -> SIGKILL (migrate grace over)
     * Log "Job %u killed: <reason>" for each.
     */
}

void runner_poll_output(void)
{
    /*
     * TODO(S5B/S6): for each slot with a pid:
     *   - open out_path, lseek to out_sent, read what's new, send
     *     MSG_W_JOB_OUTPUT (u32 job_id, blob) in <= FILE_CHUNK_SIZE pieces,
     *     advance out_sent
     *   - if s->exited and everything has been sent:
     *       diagnose(s, ...); send MSG_W_JOB_DONE (PROTOCOL.md);
     *       rm -rf s->dir (5A cleanup); slot_release(s)
     */
}

void runner_kill(job_slot_t *s, int reason)
{
    (void)s; (void)reason;
    /*
     * TODO(S5C/S10/S14):
     *   s->kill_reason = reason;
     *   KILL_CANCEL / KILL_PREEMPT: kill(-s->pid, SIGKILL)  (reaped by runner_reap)
     *   KILL_MIGRATE: kill(-s->pid, SIGTERM); s->sigkill_at_ms = now + MIGRATE_GRACE_MS
     */
}

void runner_kill_all(void)
{
    /* TODO(S2B): after losing the scheduler, SIGKILL every job, reap it
     *   (blocking waitpid is fine here), clean up its dir, release slots. */
}
