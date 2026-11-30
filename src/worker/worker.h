/*
 * worker.h — worker-wide state.
 *
 * Model: single-threaded event loop (poll over stdin + scheduler socket,
 * 100 ms tick). Children are reaped with waitpid(WNOHANG) every tick, so
 * no SIGCHLD handler is needed. Timers (heartbeat 2 s, output 500 ms,
 * checkpoint 500 ms, wall-clock deadlines) all run from the tick.
 */
#ifndef OSN_WORKER_H
#define OSN_WORKER_H

#include <signal.h>
#include <stdint.h>
#include <sys/types.h>
#include "protocol.h"
#include "net.h"

#define MAX_LOCAL_JOBS 64
#define KILL_TIMEOUT   100   /* worker-internal kill reason: wall-clock deadline */
#define KILL_MEMORY    101   /* worker-internal kill reason: macOS RSS limit    */
#define JOB_SETUP_FAILED 125 /* child exit code when sandbox setup fails (5A) */

typedef struct job_slot {
    int        used;
    uint32_t   job_id;
    job_spec_t spec;
    pid_t      pid;              /* 0 = not started yet */
    int        exited;           /* waitpid() collected it */
    int        wstatus;
    int        kill_reason;      /* 0, KILL_CANCEL/PREEMPT/MIGRATE, KILL_TIMEOUT, KILL_MEMORY */
    int64_t    start_ms;
    int64_t    deadline_ms;      /* wall-clock limit (5A) */
    int64_t    sigkill_at_ms;    /* migrate: SIGKILL 2 s after SIGTERM (14) */
    char       dir[PATH_MAX_LEN];       /* /tmp/osn_job_<id> */
    char       out_path[PATH_MAX_LEN];  /* <dir>/output.log */
    long long  out_sent;                /* bytes of output.log already sent */
    char       sha1[SHA1_HEX_LEN + 1];
    int64_t    ckpt_mtime_ns;           /* last seen checkpoint/state mtime */
    uint8_t   *pending_ckpt;            /* CHECKPOINT_PUT that arrived before ASSIGN */
    uint32_t   pending_ckpt_len;
    uint64_t   rss_kb, peak_rss_kb, page_faults, cpu_ms;
    int        transfer_retries;        /*re-requests after a failed transfer */
} job_slot_t;

typedef struct wstate {
    int        id;                 /* -1 until registered */
    conn_t    *conn;
    uint32_t   cores, ram_mb, gpu;
    uint16_t   disc_port;
    char       fb_ip[64];
    uint16_t   fb_port;
    int        have_fb;
    int        is_root;
    int        draining;
    int        stdin_open;
    job_slot_t jobs[MAX_LOCAL_JOBS];
} wstate_t;

extern wstate_t W;
extern volatile sig_atomic_t g_sigint;

/* session.c */
enum { SESSION_LOST = 0, SESSION_DRAINED = 1 };
int  worker_register(void);
int  worker_session(void);

/* runner.c */
job_slot_t *slot_alloc(uint32_t job_id);
job_slot_t *slot_find(uint32_t job_id);
void        slot_release(job_slot_t *s);
int         slots_active(void);
int         runner_start(job_slot_t *s, const char *cached_binary);
void        runner_reap(void);
void        runner_enforce_limits(int64_t now);
void        runner_poll_output(void);
void        runner_kill(job_slot_t *s, int reason);
void        runner_kill_all(void);

/* diagnose.c */
const char *signal_description(int sig);
void        diagnose(const job_slot_t *s, char *out, size_t n);

/* telemetry.c */
uint32_t cpu_load_pct(uint32_t cores);
int      proc_sample(pid_t pid, uint64_t *rss_kb, uint64_t *faults, uint64_t *cpu_ms);

/* cache.c */
const char *cache_dir(void);
uint64_t    cache_limit_bytes(void);
int         cache_init(void);
int         cache_list(char (*out)[SHA1_HEX_LEN + 1], int max);
int         cache_lookup(const char *sha1, char *path_out, size_t n);
void cache_touch(const char *path);
int cache_evict(const char *keep_sha1);
int is_sha1_hex(const char *s);
const char *sha1_from_name(const char *name);

/* checkpoint.c */
void checkpoint_poll(void);
void checkpoint_check(job_slot_t *s);
int  checkpoint_keep(uint32_t job_id, const uint8_t *data, uint32_t len);
int  checkpoint_install(job_slot_t *s);

#define MAX_CKPT_BYTES (64 * 1024)

/* A file's mtime in nanoseconds (cache LRU, checkpoints). Needs <sys/stat.h>. */
#ifdef __APPLE__
#define ST_MTIME_NS(st) ((int64_t)(st).st_mtimespec.tv_sec * 1000000000LL + (st).st_mtimespec.tv_nsec)
#else
#define ST_MTIME_NS(st) ((int64_t)(st).st_mtim.tv_sec * 1000000000LL + (st).st_mtim.tv_nsec)
#endif

#endif /* OSN_WORKER_H */
