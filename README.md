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

## Status

Working: build, discovery + fallback, worker registration/IDs/capacity
clamping, login, `nodes`, `submit` (queued + hashed), `status` (basic),
heartbeat sending, Ctrl+C/`drain` on the worker side, logging.

Everything else is marked `TODO(S<section>)` in the code — `grep -rn "TODO(S" src common`.
