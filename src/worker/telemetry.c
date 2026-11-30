/* telemetry.c — CPU load (4D) and per-process numbers (5D). */
#include "worker.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifdef __APPLE__
#include <libproc.h>
#include <mach/mach_time.h>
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
    char path[64], buf[1024];

    /* statm: size resident ... (in pages) */
    snprintf(path, sizeof path, "/proc/%d/statm", (int)pid);
    FILE *f = fopen(path, "r");
    if (!f)
        return -1;
    unsigned long vsz, res;
    int ok = fscanf(f, "%lu %lu", &vsz, &res) == 2;
    fclose(f);
    if (!ok)
        return -1;

    /* stat: skip past "(comm)" using the LAST ')' */
    snprintf(path, sizeof path, "/proc/%d/stat", (int)pid);
    f = fopen(path, "r");
    if (!f)
        return -1;
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = '\0';
    char *p = strrchr(buf, ')');
    if (!p)
        return -1;

    /* from field 3 (state): skip 3-9, read 10 minflt, skip 11, 12 majflt, skip 13, 14 utime, 15 stime */
    unsigned long minflt, majflt, ut, st;
    if (sscanf(p + 2, "%*c %*d %*d %*d %*d %*d %*u %lu %*u %lu %*u %lu %lu",
               &minflt, &majflt, &ut, &st) != 4)
        return -1;

    *rss_kb = (uint64_t)res * (uint64_t)sysconf(_SC_PAGESIZE) / 1024;
    *faults = minflt + majflt;
    *cpu_ms = (uint64_t)(ut + st) * 1000 / (uint64_t)sysconf(_SC_CLK_TCK);
    return 0;

#elif defined(__APPLE__)
    struct proc_taskinfo ti;
    if (proc_pidinfo(pid, PROC_PIDTASKINFO, 0, &ti, sizeof ti) != (int)sizeof ti)
        return -1;   /* gone, or not allowed (needs same uid or root) */

    // CPU times are in Mach ticks; on Apple Silicon 1 tick != 1 ns 
    static mach_timebase_info_data_t tb;
    if (tb.denom == 0)
        mach_timebase_info(&tb);
    uint64_t ns = (ti.pti_total_user + ti.pti_total_system) * tb.numer / tb.denom;

    *rss_kb = ti.pti_resident_size / 1024;
    *faults = (uint64_t)ti.pti_faults;
    *cpu_ms = ns / 1000000;
    return 0;
#else
    (void)pid; (void)rss_kb; (void)faults; (void)cpu_ms;
    return -1;
#endif
}