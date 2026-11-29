/* diagnose.c — turn a wait status into plain words (Section 5E). */
#include "worker.h"

#include <signal.h>
#include <stdio.h>
#include <sys/wait.h>

const char *signal_description(int sig) {
    switch (sig) {
    case SIGSEGV: return "SIGSEGV - Segmentation Fault";
    case SIGFPE:  return "SIGFPE - Floating Point Exception";
    case SIGABRT: return "SIGABRT - Aborted";
    case SIGBUS:  return "SIGBUS - Bus Error";
    case SIGILL:  return "SIGILL - Illegal Instruction";
    case SIGKILL: return "SIGKILL - Killed";
    case SIGTERM: return "SIGTERM - Terminated";
    case SIGXCPU: return "SIGXCPU - CPU Time Limit Exceeded";
    case SIGXFSZ: return "SIGXFSZ - File Size Limit Exceeded";
    case SIGPIPE: return "SIGPIPE - Broken Pipe";
    case SIGINT:  return "SIGINT - Interrupted";
    case SIGHUP:  return "SIGHUP - Hangup";
    case SIGTRAP: return "SIGTRAP - Trace/Breakpoint Trap";
    case SIGSYS:  return "SIGSYS - Bad System Call";
    }
    return "unknown signal";
}

void diagnose(const job_slot_t *s, char *out, size_t n) {
    if (!s || !out || n == 0)
        return;

    // 1. Worker internal kill reasons
    if (s->kill_reason == KILL_TIMEOUT) {
        snprintf(out, n, "Wall-clock timeout exceeded (%us limit)", s->spec.time_sec);
        return;
    }
    if (s->kill_reason == KILL_MEMORY) {
        snprintf(out, n, "Memory limit exceeded (%u MB)", s->spec.ram_mb);
        return;
    }
    if (s->kill_reason == KILL_CANCEL) {
        snprintf(out, n, "Cancelled on request");
        return;
    }
    if (s->kill_reason == KILL_PREEMPT) {
        snprintf(out, n, "Preempted by higher priority process");
        return;
    }
    if (s->kill_reason == KILL_MIGRATE) {
        snprintf(out, n, "Migrated to another worker");
        return;
    }

    // 2. Signals
    if (WIFSIGNALED(s->wstatus)) {
        int sig = WTERMSIG(s->wstatus);
        if (sig == SIGXCPU) {
            snprintf(out, n, "Wall-clock timeout exceeded (%us limit)", s->spec.time_sec);
        } 
        else {
            snprintf(out, n, "Terminated by signal %d (%s)", sig, signal_description(sig));
        }
        return;
    }

    // 3. Exit status
    if (WIFEXITED(s->wstatus)) {
        int code = WEXITSTATUS(s->wstatus);
        if (code == 0) {
            snprintf(out, n, "Completed successfully");
        }
        else if (code == 127) {
            snprintf(out, n, "Exited with code 127 (command not found)");
        }
        else if (code == JOB_SETUP_FAILED) {
            snprintf(out, n, "Exited with code %d (job setup failed on worker, see job output)",
                     JOB_SETUP_FAILED);
        }
        else {
            snprintf(out, n, "Exited with code %d", code);
        }
        return;
    }

    snprintf(out, n, "Unknown status");
}
