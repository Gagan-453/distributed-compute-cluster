/*
 * protocol.h — protocol definitions shared by scheduler, worker and client.
 *
 * Everything that more than one program needs lives here: constants from
 * the spec, the job/worker state enums, the message type numbers and the
 * job_spec_t that a client submits. Payload layouts for each message are
 * documented in docs/PROTOCOL.md; keep that file in sync when you change
 * anything here.
 */
#ifndef OSN_PROTOCOL_H
#define OSN_PROTOCOL_H

#include <stdint.h>
#include <stddef.h>

/* ------------------------------------------------------------------ */
/* Framing: every TCP message is  [magic u32][type u32][len u32][payload] */
/* All integers on the wire are big-endian (see wire.h).               */
/* ------------------------------------------------------------------ */
#define PROTO_MAGIC          0x4F534E31u            /* "OSN1" */
#define FRAME_HDR_LEN        12u
#define MAX_FRAME_PAYLOAD    (4u * 1024u * 1024u)   /* 4 MB hard cap per frame */
#define FILE_CHUNK_SIZE      (256u * 1024u)         /* binary transfer chunk */

/* ------------------------------------------------------------------ */
/* UDP discovery (Section 2C)                                          */
/* ------------------------------------------------------------------ */
#define DEFAULT_DISCOVERY_PORT 9999
#define DISCOVERY_REQUEST      "OSN_DISCOVER_V1"
#define DISCOVERY_REPLY        "OSN_SCHEDULER_V1"   /* reply: "<REPLY> <tcp_port>" */
#define DISCOVERY_TIMEOUT_MS   2000
#define DISCOVERY_RETRIES      3

/* ------------------------------------------------------------------ */
/* Tunables straight from the spec                                     */
/* ------------------------------------------------------------------ */
#define JOB_QUEUE_CAPACITY     1024   /* 4A: bounded queue */
#define MAX_JOB_ATTEMPTS       3      /* 4C: retry limit (constant, not a flag) */
#define HEARTBEAT_INTERVAL_MS  2000   /* 4C */
#define SUSPECT_AFTER_MISSES   1      /* 4C */
#define DEAD_AFTER_MISSES      3      /* 4C: ~6 s */
#define AGING_STEP_SEC         10     /* 4B: +1 priority per 10 s waiting */
#define SCHED_TICK_MS          1000   /* 4A: schedule at least once per second */
#define LOG_TAIL_BYTES         (64 * 1024)  /* 6: keep last 64 KB per job */
#define OUTPUT_POLL_MS         500    /* 5B */
#define CHECKPOINT_POLL_MS     500    /* 14 */
#define MIGRATE_GRACE_MS       2000   /* 14: SIGTERM, then SIGKILL 2 s later */
#define DEFAULT_CACHE_MB       512    /* 13 */
#define JOB_NPROC_LIMIT        64     /* 5A step 5 */
#define QUOTA_PERCENT          50     /* 11 */

#define FIRST_WORKER_ID        1001
#define USERNAME_MAX           31
#define MAX_DEPS               64
#define MAX_JOB_ARGS           16
#define JOB_ARG_LEN            256
#define PATH_MAX_LEN           1024
#define DEPSPEC_LEN            512
#define SHA1_HEX_LEN           40

/* ------------------------------------------------------------------ */
/* State machines (Section 1). Define ALL states now, even unused ones. */
/* ------------------------------------------------------------------ */
typedef enum {
    JOB_WAITING = 0,
    JOB_QUEUED,
    JOB_RUNNING,
    JOB_COMPLETED,
    JOB_FAILED,
    JOB_CANCELLED,
    JOB_LOST,
    JOB_FAILED_PERMANENT
} job_state_t;

typedef enum {
    W_ALIVE = 0,
    W_SUSPECTED,
    W_DEAD,
    W_DRAINING
} worker_state_t;

typedef enum { ALGO_FIFO = 0, ALGO_PRIORITY } sched_algo_t;

/* ------------------------------------------------------------------ */
/* Message types. Prefix = direction: C_ client->sched, S_ sched->peer, */
/* W_ worker->sched. Payloads: docs/PROTOCOL.md                         */
/* ------------------------------------------------------------------ */
typedef enum {
    /* client -> scheduler */
    MSG_C_HELLO = 100,      /* str username */
    MSG_C_SUBMIT,           /* job_spec_t (spec_encode) */
    MSG_C_STATUS,           /* u32 job_id */
    MSG_C_NODES,            /* (empty) */
    MSG_C_LOGS,             /* u32 job_id, u8 follow */
    MSG_C_LOGS_STOP,        /* u32 job_id */
    MSG_C_CANCEL,           /* u32 job_id */
    MSG_C_MIGRATE,          /* u32 job_id */
    MSG_C_CRONS,            /* (empty) */
    MSG_C_CANCEL_CRON,      /* u32 template_id */

    /* scheduler -> client */
    MSG_S_LOGIN_OK = 200,   /* str username */
    MSG_S_SUBMIT_RESP,      /* u8 submit_result_t, u32 id, str message */
    MSG_S_TEXT,             /* blob text (reply to nodes/status/crons/...) */
    MSG_S_ERROR,            /* blob text */
    MSG_S_EVENT,            /* blob text, pushed asynchronously */
    MSG_S_LOG_DATA,         /* u32 job_id, blob bytes */
    MSG_S_LOG_END,          /* u32 job_id, str footer */

    /* worker -> scheduler */
    MSG_W_REGISTER = 300,   /* u32 cores, u32 ram_mb, u32 gpu, u32 n, n * str sha1 */
    MSG_W_HEARTBEAT,        /* see PROTOCOL.md */
    MSG_W_JOB_STARTED,      /* u32 job_id, u32 pid */
    MSG_W_JOB_OUTPUT,       /* u32 job_id, blob bytes */
    MSG_W_JOB_DONE,         /* see PROTOCOL.md */
    MSG_W_DRAIN,            /* (empty) */
    MSG_W_CACHE_INV,        /* u32 n, n * str sha1 */
    MSG_W_CACHE_MISS,       /* u32 job_id, str sha1 */
    MSG_W_CHECKPOINT,       /* u32 job_id, blob state */

    /* scheduler -> worker */
    MSG_S_REGISTER_OK = 400,/* u32 worker_id */
    MSG_S_ASSIGN,           /* see PROTOCOL.md */
    MSG_S_FILE_BEGIN,       /* str sha1, str filename, u64 size */
    MSG_S_FILE_CHUNK,       /* str sha1, blob bytes */
    MSG_S_FILE_END,         /* str sha1 */
    MSG_S_CHECKPOINT_PUT,   /* u32 job_id, blob state */
    MSG_S_KILL,             /* u32 job_id, u8 kill_reason_t */
    MSG_S_DRAIN_ACK         /* (empty) */
} msg_type_t;

typedef enum {
    SUBMIT_OK = 0,
    SUBMIT_QUEUE_FULL,
    SUBMIT_INVALID,
    SUBMIT_BAD_DEPENDENCY,
    SUBMIT_CRON_OK
} submit_result_t;

typedef enum {
    KILL_NONE = 0,
    KILL_CANCEL,     /* SIGKILL                        (5C)  */
    KILL_PREEMPT,    /* SIGKILL                        (10)  */
    KILL_MIGRATE     /* SIGTERM, then SIGKILL after 2s (14)  */
} kill_reason_t;

typedef enum {            /* ASSIGN.file_mode */
    FILE_NONE = 0,        /* run binary by name (PATH command, or unreadable) */
    FILE_SENT,            /* FILE_BEGIN/CHUNK/END for this sha1 just preceded ASSIGN */
    FILE_CACHED           /* scheduler believes the worker already has sha1 */
} file_mode_t;

typedef enum {            /* JOB_DONE.outcome */
    OUTCOME_COMPLETED = 0,
    OUTCOME_FAILED,       /* non-zero exit, signal, timeout, memory kill */
    OUTCOME_KILLED        /* worker killed it on request (cancel/preempt/migrate) */
} job_outcome_t;

/* What a client submits. Only the scheduler interprets depends_on. */
typedef struct job_spec {
    char     binary[PATH_MAX_LEN];
    uint32_t argc;                           /* extra program args (after "--") */
    char     argv[MAX_JOB_ARGS][JOB_ARG_LEN];
    uint32_t cores;
    uint32_t ram_mb;
    uint32_t time_sec;
    uint32_t prio;                           /* 1 (high) .. 3 (low) */
    uint32_t gpu;
    char     depends_on[DEPSPEC_LEN];        /* raw "1,2,g3" or "" */
    uint32_t group;                          /* 0 = no group */
    uint8_t  preemptible;
    uint32_t every_sec;                      /* 0 = not a cron template */
} job_spec_t;

/* names.c */
const char *job_state_str(job_state_t s);
const char *worker_state_str(worker_state_t s);
const char *algo_str(sched_algo_t a);
const char *msg_type_str(uint32_t t);

#endif /* OSN_PROTOCOL_H */
