/* diagnose.c — turn a wait status into plain words (Section 5E). */
#include "worker.h"

#include <signal.h>
#include <stdio.h>
#include <sys/wait.h>

const char *signal_description(int sig)
{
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

void diagnose(const job_slot_t *s, char *out, size_t n)
{
    (void)s;
    /*
     * TODO(S5E). Order matters:
     *   1. s->kill_reason set -> the worker knows why:
     *        KILL_TIMEOUT -> "Wall-clock timeout exceeded (%us limit)"
     *        KILL_MEMORY  -> "Memory limit exceeded (%u MB)"
     *        KILL_CANCEL / KILL_PREEMPT / KILL_MIGRATE -> say so
     *   2. WIFSIGNALED: SIGXCPU also means "Wall-clock timeout exceeded"
     *      (spec 5A step 3); otherwise
     *      "Terminated by signal %d (%s)" with signal_description()
     *   3. WIFEXITED and code != 0: "Exited with code %d", and for 127
     *      add " (command not found)"
     *   4. exit 0: "Completed successfully"
     * Hint: a job that dies from RLIMIT_AS usually just fails malloc and
     * exits/aborts itself — whatever it does, report what you see.
     */
    snprintf(out, n, "TODO: diagnosis not implemented");
}
