# Wire protocol

All TCP traffic is a sequence of frames:

```
+-----------+-----------+-----------+-------------------+
| magic u32 | type  u32 | len   u32 | payload (len B)   |
+-----------+-----------+-----------+-------------------+
  0x4F534E31  msg_type_t  <= 4 MB
```

* Integers are **big-endian**, written field by field with `wb_*` and read with `rb_*` (`common/wire.h`). Never `memcpy` a struct onto the wire.
* `str` and `blob` = `u32 length` + bytes (no NUL on the wire).
* Message numbers live in `common/protocol.h`. **If you change a payload, change this file in the same commit.**
* A connection's role is set by its first message: `C_HELLO` = client, `W_REGISTER` = worker. Anything else is dropped.

Fields marked *(impl)* are already encoded/decoded by the skeleton. Everything else is the agreed format for you to implement.

## UDP discovery (Section 2C)

| Direction | Datagram |
|---|---|
| worker/client → broadcast | `OSN_DISCOVER_V1` |
| scheduler → sender | `OSN_SCHEDULER_V1 <tcp_port>` (IP = reply's source address) |

## Client → Scheduler

| Message | Payload | Reply |
|---|---|---|
| `C_HELLO` *(impl)* | `str username` | `S_LOGIN_OK str username`, or `S_ERROR` |
| `C_SUBMIT` *(impl)* | job_spec (below) | `S_SUBMIT_RESP` |
| `C_STATUS` *(impl)* | `u32 job_id` | `S_TEXT` or `S_ERROR` |
| `C_NODES` *(impl)* | — | `S_TEXT` |
| `C_LOGS` | `u32 job_id, u8 follow` | `S_LOG_DATA`* then `S_LOG_END` (follow: `LOG_END` when job finishes) |
| `C_LOGS_STOP` | `u32 job_id` | none (client already back at prompt) |
| `C_CANCEL` | `u32 job_id` | `S_TEXT` or `S_ERROR` |
| `C_MIGRATE` | `u32 job_id` | `S_TEXT` or `S_ERROR` |
| `C_CRONS` | — | `S_TEXT` |
| `C_CANCEL_CRON` | `u32 template_id` | `S_TEXT` or `S_ERROR` |

**job_spec** (`spec_encode`): `str binary, u32 argc, argc×str arg, u32 cores, u32 ram_mb, u32 time_sec, u32 prio, u32 gpu, str depends_on, u32 group, u8 preemptible, u32 every_sec`

## Scheduler → Client

| Message | Payload | Notes |
|---|---|---|
| `S_LOGIN_OK` | `str username` | |
| `S_SUBMIT_RESP` | `u8 code, u32 id, str msg` | code: `SUBMIT_OK`, `QUEUE_FULL`, `INVALID`, `BAD_DEPENDENCY`, `CRON_OK` (id = template id). `msg` is appended to "Job submitted", e.g. `(WAITING on Job 1)` |
| `S_TEXT` | `blob text` | reply to a request; client prints it and shows the prompt |
| `S_ERROR` | `blob text` | client prints `[Client] Error: …`, ends any follow |
| `S_EVENT` | `blob text` | async, any time; full line e.g. `[Event] Job 2 RUNNING on Worker 1001.` |
| `S_LOG_DATA` | `u32 job_id, blob bytes` | raw output |
| `S_LOG_END` | `u32 job_id, str footer` | e.g. `-- Job 5 finished --` (may be empty) |

## Worker → Scheduler

| Message | Payload |
|---|---|
| `W_REGISTER` *(impl)* | `u32 cores, u32 ram_mb, u32 gpu, u32 n, n×str sha1` (cached binaries) |
| `W_HEARTBEAT` *(impl)* | `u32 cpu_load_pct, u32 running_jobs, u32 n, n×{u32 job_id, u64 rss_kb, u64 peak_rss_kb, u64 page_faults, u64 cpu_ms}` — every 2 s |
| `W_JOB_STARTED` | `u32 job_id, u32 pid` |
| `W_JOB_OUTPUT` *(sched side impl)* | `u32 job_id, blob bytes` — every ~500 ms while running |
| `W_JOB_DONE` | `u32 job_id, u8 outcome (0 completed / 1 failed / 2 killed-on-request), i32 exit_code (-1 if signalled), i32 signal (0 if exited), u8 kill_reason, str diagnosis, u64 peak_rss_kb` — sent **after** the last `W_JOB_OUTPUT` |
| `W_DRAIN` | — |
| `W_CACHE_INV` | `u32 n, n×str sha1` — full list after an eviction |
| `W_CACHE_MISS` | `u32 job_id, str sha1` — "you said I had it, I don't" |
| `W_CHECKPOINT` | `u32 job_id, blob state` |

## Scheduler → Worker

| Message | Payload |
|---|---|
| `S_REGISTER_OK` *(impl)* | `u32 worker_id` |
| `S_CHECKPOINT_PUT` | `u32 job_id, blob state` — sent **before** the binary/ASSIGN |
| `S_FILE_BEGIN` | `str sha1, str filename, u64 size` |
| `S_FILE_CHUNK` | `str sha1, blob bytes` (≤ 256 KB each) |
| `S_FILE_END` | `str sha1` |
| `S_ASSIGN` *(worker decode impl)* | `u32 job_id, job_spec, u8 file_mode, str sha1, str filename` |
| `S_KILL` | `u32 job_id, u8 kill_reason` (`CANCEL`/`PREEMPT` → SIGKILL, `MIGRATE` → SIGTERM then SIGKILL after 2 s) |
| `S_DRAIN_ACK` | — |

`file_mode`: `FILE_NONE` run by name · `FILE_SENT` the `FILE_*` messages just preceded this ASSIGN · `FILE_CACHED` scheduler thinks you have it.

### Start-a-job sequence (spec "After a worker is chosen")

```
sched                                worker
  |-- S_CHECKPOINT_PUT (if any) ------>|  keep until ASSIGN
  |-- S_FILE_BEGIN/CHUNK*/END -------->|  only if not cached; store in cache/
  |-- S_ASSIGN (file_mode) ----------->|
  |                                    |  FILE_CACHED but missing?
  |<--------------- W_CACHE_MISS ------|
  |-- S_FILE_* ... S_ASSIGN(FILE_SENT)->|  (not a failed attempt)
  |<--------------- W_JOB_STARTED -----|
  |<--------------- W_JOB_OUTPUT* -----|  every ~500 ms
  |<--------------- W_JOB_DONE --------|
```
