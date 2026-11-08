/* checkpoint.c — watching and shipping job checkpoints (Section 14). */
#include "worker.h"

void checkpoint_poll(void)
{
    /*
     * TODO(S14): for each running slot:
     *   stat("<dir>/checkpoint/state"); compare mtime (seconds + nanoseconds:
     *   st_mtim on Linux, st_mtimespec on macOS) with s->ckpt_mtime_ns.
     *   If newer: read it (it's small; cap at a few KB/64 KB), send
     *   MSG_W_CHECKPOINT (u32 job_id, blob), remember the mtime.
     * Also do one last check when the job exits (after a migrate SIGTERM
     * the job writes its final checkpoint just before dying).
     */
}
