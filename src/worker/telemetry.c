/* telemetry.c — CPU load (4D) and per-process numbers (5D). */
#include "worker.h"

#include <stdlib.h>

#ifdef __APPLE__
#include <libproc.h>
#include <sys/proc_info.h>
#endif

uint32_t cpu_load_pct(uint32_t cores)
{
    double avg[1];
    if (cores == 0 || getloadavg(avg, 1) != 1)
        return 0;
    double pct = avg[0] / cores * 100.0;
    if (pct > 100.0)
        pct = 100.0;
    if (pct < 0)
        pct = 0;
    return (uint32_t)(pct + 0.5);
}

/*
 * Fill current RSS (KB), page faults and CPU time (ms) for a RUNNING pid.
 * Return 0 on success, -1 if the process is gone / unreadable.
 * getrusage(RUSAGE_CHILDREN) does NOT work here (only exited children).
 */
int proc_sample(pid_t pid, uint64_t *rss_kb, uint64_t *faults, uint64_t *cpu_ms)
{
    (void)pid; (void)rss_kb; (void)faults; (void)cpu_ms;
#ifdef __linux__
    /*
     * TODO(S5D, Linux):
     *   /proc/<pid>/statm : 2nd field = resident pages  -> * page size / 1024
     *   /proc/<pid>/stat  : field 10 = minflt, 12 = majflt,
     *                       14 = utime, 15 = stime (clock ticks, sysconf(_SC_CLK_TCK))
     *   Careful: field 2 (comm) is in parentheses and may contain spaces —
     *   parse from the LAST ')' onwards.
     */
#elif defined(__APPLE__)
    /*
     * TODO(S5D, macOS):
     *   struct proc_taskinfo ti;
     *   proc_pidinfo(pid, PROC_PIDTASKINFO, 0, &ti, sizeof ti)
     *     ti.pti_resident_size (bytes), ti.pti_faults,
     *     ti.pti_total_user + ti.pti_total_system (Mach absolute time units:
     *     convert with mach_timebase_info on Apple Silicon!)
     *   proc_pidinfo needs the same uid as the target, or root.
     */
#endif
    return -1;
}
