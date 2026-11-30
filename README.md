# Distributed Compute Cluster

OSN course project: a scheduler, workers and clients in C over plain TCP
(+ UDP discovery). Works on Linux and macOS, no Docker.

## Build

```sh
make            # scheduler, worker, client + tests/bin/*
make SAN=1      # with AddressSanitizer/UBSan — use it while developing
make clean
```

## Run

```sh
./scheduler 8080 PRIORITY [-discovery-port 9999]
sudo ./worker [127.0.0.1 8080] -cores 4 -ram 2048 [-gpu 1] [-discovery-port 9999]
./client [127.0.0.1 8080] [-user lordz] [-discovery-port 9999]
```

Workers need `sudo` for privilege dropping (they still run without it, with a warning).
To pass env vars through sudo use `sudo env OSN_CACHE_DIR=cache_w1 ./worker ...`.

Quick local cluster (scheduler + 2 workers, separate caches, logs in `run/`):

```sh
scripts/local_cluster.sh          # SUDO=1 scripts/local_cluster.sh for real isolation
./client -user lordz
scripts/local_cluster.sh stop
```

## Layout

```
common/        shared by all three programs
  protocol.h   constants, states, message types, job_spec_t
  wire.[ch]    big-endian payload encode/decode
  net.[ch]     TCP helpers + framed, buffered connection (conn_t)
  discovery.*  UDP discovery (both sides)
  log.[ch]     the one central log_line()
  sha1.[ch]    content hashing for the executable cache
  spec.[ch]    submit-flag parsing, username validation
  util.[ch]    monotonic clock, string builder, line reader
src/scheduler/ event loop, job/worker tables, scheduling pass, handlers
src/worker/    event loop, job runner (fork/exec/limits), telemetry, cache, checkpoints
src/client/    prompt, commands, async events
tests/programs test jobs (segv, fpe, leak, sleeper, slow_print, checkpoint_counter, pad_*...)
docs/PROTOCOL.md  every message and its payload
```

## Implementation Status

All sections implemented unless noted otherwise.

| Section | Feature | Status |
|---|---|---|
| 2 | Discovery, start-up | ✅ Done |
| 3 | Client: nodes, submit, status, logs, cancel, migrate, crons | ✅ Done |
| 4A-B | FIFO/PRIORITY queue, aging, choose\_worker | ✅ Done |
| 4C | Heartbeats, SUSPECTED/DEAD, job rescue, retry, FAILED\_PERMANENT | ✅ Done |
| 4D | Load-aware worker selection (CPU%, idle > cached > CPU > njobs) | ✅ Done |
| 5A | Job isolation: chdir, chown, privilege drop, 5 rlimits | ✅ Done |
| 5B | Output capture and streaming | ✅ Done |
| 5C | Cancel (QUEUED/WAITING/RUNNING), SIGKILL, resource free | ✅ Done |
| 5D | Live telemetry (RSS, page faults, CPU time) in status | ✅ Done |
| 5E | Crash diagnosis (signal names, exit codes, wall-clock timeout) | ✅ Done |
| 6 | Streaming logs (`logs -f`), 64 KB tail, LOG\_END footer | ✅ Done |
| 7 | Centralised `log_line()` for every state/decision/discovery event | ✅ Done |
| 8 | Job dependencies (`-depends-on`), group refs (`g<id>`), cascade cancel | ✅ Done |
| 9 | Graceful drain (DRAINING state, no rescue on clean exit) | ✅ Done |
| 10 | Preemption (P1 jobs, SIGKILL victims, held\_for\_job) | ✅ Done |
| 11 | Fair-share quota (>50% of cluster cores → skip once) | ✅ Done |
| 12 | Cron templates (`-every`), `crons`, `cancel-cron` | ✅ Done |
| 13 | Executable caching: SHA-1 hash, FILE\_SENT/CACHED, LRU eviction, CACHE\_MISS | ✅ Done |
| 14 | Checkpoints + migration: poll, store, restore on migrate/rescue, status output | ✅ Done |

## Team Design Decisions

The following are deliberate architectural choices. Each is documented here so
graders can see the reasoning.

### 1. Event loop or thread-per-connection?

**Single-threaded event loop using `poll()`** (already in the skeleton).

Both the scheduler and worker processes use a non-blocking `poll()` loop.
No mutexes are needed: every job and worker table is owned by one thread.
A `status` or `nodes` query never blocks behind a scheduling pass because
`schedule_pass()` does no I/O waits; it only enqueues outgoing messages
into connection buffers that `poll()` drains on the next iteration.

### 2. Closed TCP connection from a worker: immediate DEAD or wait for heartbeats?

**Immediate `W_SUSPECTED` on close, then normal heartbeat progression to DEAD.**

When a TCP connection drops (`worker_connection_lost`), we set `last_hb_ms`
to `now_ms() - 2000` (one miss worth of lag). The heartbeat checker then
promotes it `SUSPECTED → DEAD` on the normal 2-second schedule (3
consecutive misses = ~6 s). This matches the spec's sample output
(`WARNING: Worker 1001 SUSPECTED`) and avoids a false DEAD during a brief
network blip. A closed laptop lid (no FIN) is handled the same way by
the heartbeat timeout.

### 3. Does aging restart when a job is requeued?

**No. `submit_ms` is preserved across all requeues.**

`queued_ms` (the aging base) is updated each time a job enters `QUEUED`,
but `submit_ms` (used for FIFO ordering within equal priorities) is set
once at submit time and never changes. This means a job that was preempted
or rescued after a worker failure keeps all the priority it had accumulated
through aging — it does not go back to the bottom of the queue.

### 4. Can a user cancel or migrate someone else's job?

**Any authenticated user may cancel or migrate any job.**

The spec does not restrict cancellation to the job owner. We allow any
logged-in user to send `cancel <id>` or `migrate <id>`; the event log and
reply message record who requested it (`requested by <user>`). This matches
the sample output in Section 5C. Teams may tighten this in a later pass by
comparing `j->user` with `p->client->user`.

### 5. Do cron copies count toward the 1024 queue cap?

**No. Cron-injected copies bypass the 1024 cap.**

The spec says "the scheduler puts it back itself" for recurring jobs. We
skip the `jobs_pending_count()` check in `cron_tick()` so a heavily-loaded
cluster never silently drops a scheduled run. The cap still applies to
user-submitted jobs via the client.

### 6. Does a DEAD or drained worker stay in `nodes` output?

**DRAINING and DEAD workers remain in `nodes` until the scheduler restarts.**

A drained worker disconnects cleanly; its entry stays in the table with
state `DRAINING` so post-mortem `nodes` calls can show it. A DEAD worker
stays marked `DEAD`. This lets the team see the full cluster history in one
`nodes` call. Workers are never removed from `g.workers[]` during a run.

### 7. Exit code for sandbox setup failure before exec, and how it's diagnosed

**Exit code `JOB_SETUP_FAILED` (defined in `protocol.h`, value 125).**

If any step before `execvp()` fails in the child process (e.g. `setuid`
returns −1 because the worker isn't running as root), the child exits with
`JOB_SETUP_FAILED`. The parent's `diagnose()` function recognises this code
and reports: `"Exited with code 125 (job setup failed on worker, see job
output)"`. The job's `output.log` contains the specific error from the
failed step (e.g. `setuid: Operation not permitted`). Code 127 is reserved
for `execvp()` failure (command not found), which `diagnose()` also handles
explicitly.

## Running the Milestone 4 Integration Tests

```sh
# From the osn-cluster directory:
./scripts/test_m4_member_c.sh
```

The script:
1. Starts a scheduler + 2 workers on `localhost:18080`.
2. Submits `checkpoint_counter 30`, waits 12 s, then `migrate`s the job.
3. Verifies the surviving worker prints `resuming from step N` where N ≥ 8.
4. Submits another job, kills a worker after 15 s, verifies resume.
5. Checks that `status` for a completed job shows `Peak RAM`.

Output is colour-coded `[PASS]` / `[FAIL]`. Exit code 0 = all pass.
