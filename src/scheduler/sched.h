/*
 * sched.h — scheduler-wide data structures.
 *
 * Concurrency model: single-threaded EVENT LOOP (poll). One thread owns
 * every table below, so no mutexes are needed, and a status/nodes query
 * can never wait behind a scheduling decision (Section 4A) as long as
 * nothing in the loop blocks. Rules that keep it that way:
 *   - never call a blocking send/recv on a peer socket (use conn_send);
 *   - never sleep();
 *   - keep schedule_pass() O(jobs * workers), no I/O waits inside.
 *
 * Structs carry fields for EVERY section (deps, preemption, cron, cache,
 * checkpoints) so you don't need to reopen them later (spec, Section 1).
 */
#ifndef OSN_SCHED_H
#define OSN_SCHED_H

#include <stdint.h>
#include "protocol.h"
#include "net.h"

typedef struct job {
    int          id;
    char         user[USERNAME_MAX + 1];
    job_spec_t   spec;
    job_state_t  state;
    int          worker_id;          /* -1 = not assigned */
    int          attempts;           /* fault-retry attempts used (4C) */
    int          eff_prio;           /* after aging (4B) */
    int64_t      submit_ms;          /* monotonic; submission order */
    int64_t      queued_ms;          /* when it last entered QUEUED (aging base) */

    /* Section 8 */
    int          deps[MAX_DEPS];
    int          ndeps;

    /* result / diagnosis (5E) */
    int          exit_code;
    char         reason[256];

    /* Section 5C */
    char         cancel_user[USERNAME_MAX + 1];

    /* Section 6: last LOG_TAIL_BYTES of output */
    char        *tail;
    size_t       tail_len;

    /* Section 5D telemetry, refreshed by heartbeats */
    uint64_t     rss_kb, peak_rss_kb, page_faults, cpu_ms;

    /* Section 13 */
    int          has_file;           /* scheduler could read & hash the binary */
    char         sha1[SHA1_HEX_LEN + 1];
    uint64_t     file_size;

    /* Section 10 */
    int          held_for_job;       /* != 0: preempted, waiting for that P1 job to start */
    int          kill_ack_worker;    /* != 0: waiting for worker JOB_DONE after preempt kill */

    /* Section 11 */
    int          last_quota_skip_job; /* suppress duplicate skip logs across ticks */

    /* Section 14 */
    int          migrating;          /* != 0: waiting for worker JOB_DONE(KILL_MIGRATE) */
    int          migrated_from;      /* worker id to avoid, 0 = none */
    uint8_t     *ckpt;
    uint32_t     ckpt_len;
    int          ckpt_seq;
    int64_t      ckpt_ms;

    /* Section 12 */
    int          cron_id, cron_run;
} job_t;

typedef struct worker {
    int             id;
    conn_t         *conn;            /* NULL once disconnected */
    worker_state_t  state;
    char            addr[64];
    uint32_t        cores_total, cores_free;
    uint32_t        ram_total, ram_free;
    uint32_t        gpu_total, gpu_free;
    uint32_t        cpu_load;        /* percent, from heartbeat (4D) */
    uint32_t        njobs;           /* running jobs */
    int64_t         last_hb_ms;
    int             missed;          /* consecutive missed heartbeats */

    /* Section 13: hashes this worker has in its cache */
    char          (*cached)[SHA1_HEX_LEN + 1];
    int             ncached, cap_cached;
} worker_t;

typedef struct client {
    char user[USERNAME_MAX + 1];
    int  follow_job;                 /* 0 = not following logs */
} client_t;

typedef enum { PEER_UNKNOWN = 0, PEER_CLIENT, PEER_WORKER } peer_kind_t;

/* One per TCP connection. Its role is decided by the first message. */
typedef struct peer {
    conn_t      *conn;
    peer_kind_t  kind;
    client_t    *client;   /* when kind == PEER_CLIENT (owned) */
    worker_t    *worker;   /* when kind == PEER_WORKER (not owned) */
    char         addr[64];
} peer_t;

typedef struct cron_tmpl {          /* Section 12 */
    int        id;
    char       user[USERNAME_MAX + 1];
    job_spec_t spec;
    int        runs;
    int        cancelled;
    int64_t    next_ms;
} cron_tmpl_t;

typedef struct sched {
    sched_algo_t algo;
    uint16_t     port, disc_port;
    int          listen_fd, udp_fd;

    job_t      **jobs;      int njobs,    cap_jobs;     /* jobs[id-1] */
    worker_t   **workers;   int nworkers, cap_workers;  /* kept even when DEAD */
    peer_t     **peers;     int npeers,   cap_peers;
    cron_tmpl_t **crons;    int ncrons,   cap_crons;    /* crons[id-1] */

    int          next_worker_id;
    int          pass_requested;
    int64_t      last_pass_ms, last_hb_check_ms, last_cron_ms;
} sched_t;

extern sched_t g;

/* jobs.c */
job_t *job_create(const char *user, const job_spec_t *spec, job_state_t initial);
job_t *job_get(int id);
int    jobs_pending_count(void);
void   job_set_state(job_t *j, job_state_t to, const char *detail);
void   job_append_output(job_t *j, const uint8_t *data, size_t n);

/* workers.c */
worker_t *worker_create(conn_t *c, const char *addr, uint32_t cores, uint32_t ram, uint32_t gpu);
worker_t *worker_get(int id);
void      worker_set_state(worker_t *w, worker_state_t to, const char *why);
void      worker_cache_add(worker_t *w, const char *sha1);
int       worker_cache_has(const worker_t *w, const char *sha1);
void      worker_cache_remove(worker_t *w, const char *sha1);
void      worker_cache_clear(worker_t *w);
void      workers_check_heartbeats(int64_t now);
void      worker_connection_lost(worker_t *w);

/* notify.c */
void notify_user(const char *user, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void reply_text(conn_t *c, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void reply_error(conn_t *c, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void reply_textbuf(conn_t *c, const char *text, size_t len);
void notify_log_data(int job_id, const uint8_t *data, size_t len);
void notify_log_end(int job_id, const char *footer);

/* schedule.c */
void sched_request_pass(void);
void schedule_pass(void);
void stream_binary_to_worker(worker_t *w, job_t *j, const char *fname);

/* cron.c */
void cron_tick(int64_t now);

/* handlers_client.c / handlers_worker.c */
void on_client_hello(peer_t *p, msg_t *m);
void handle_client_msg(peer_t *p, msg_t *m);
void on_worker_register(peer_t *p, msg_t *m);
void handle_worker_msg(peer_t *p, msg_t *m);

/* server.c */
void server_run(void);

#endif /* OSN_SCHED_H */
