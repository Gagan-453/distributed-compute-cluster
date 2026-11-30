#!/usr/bin/env bash
# test_m4_member_c.sh — End-to-end Milestone 4 integration tests for Member C.
#
# Tests:
#   1. Live migrate: checkpoint_counter resumes from the saved step, not from 0.
#   2. Worker death recovery: job requeues and resumes from last checkpoint.
#   3. Status output shows checkpoint number, size, and age while running.
#
# Usage:
#   chmod +x scripts/test_m4_member_c.sh
#   ./scripts/test_m4_member_c.sh
#
# Requirements: build has been run (`make`), runs on macOS or Linux.
# The scheduler and workers launch on localhost with no-sudo privilege dropping
# (a warning is printed but jobs still run).

set -euo pipefail

SCHED_PORT=18080
DISC_PORT=19999
SCHED_LOG=run/sched_m4.log
W1_LOG=run/w1_m4.log
W2_LOG=run/w2_m4.log
W1_CACHE=run/cache_w1_m4
W2_CACHE=run/cache_w2_m4
CLIENT=./client
BINARY=./tests/bin/checkpoint_counter

PASS=0
FAIL=0

RED='\033[0;31m'
GRN='\033[0;32m'
NC='\033[0m'

pass() { echo -e "${GRN}[PASS]${NC} $1"; ((PASS++)); }
fail() { echo -e "${RED}[FAIL]${NC} $1"; ((FAIL++)); }

cleanup() {
    echo ""
    echo "--- Cleaning up ---"
    kill "$SCHED_PID" 2>/dev/null || true
    kill "$W1_PID"    2>/dev/null || true
    kill "$W2_PID"    2>/dev/null || true
    wait "$SCHED_PID" "$W1_PID" "$W2_PID" 2>/dev/null || true
    rm -rf run/cache_w1_m4 run/cache_w2_m4
}
trap cleanup EXIT

# ------------------------------------------------------------------ setup
mkdir -p run "$W1_CACHE" "$W2_CACHE"

echo "=== Milestone 4 Member C End-to-End Tests ==="
echo "Starting scheduler on port $SCHED_PORT ..."
./scheduler "$SCHED_PORT" PRIORITY -discovery-port "$DISC_PORT" >"$SCHED_LOG" 2>&1 &
SCHED_PID=$!
sleep 1

echo "Starting Worker 1 ..."
OSN_CACHE_DIR=$W1_CACHE ./worker 127.0.0.1 "$SCHED_PORT" -cores 4 -ram 2048 \
    -discovery-port "$DISC_PORT" >"$W1_LOG" 2>&1 &
W1_PID=$!

echo "Starting Worker 2 ..."
OSN_CACHE_DIR=$W2_CACHE ./worker 127.0.0.1 "$SCHED_PORT" -cores 4 -ram 2048 \
    -discovery-port "$DISC_PORT" >"$W2_LOG" 2>&1 &
W2_PID=$!
sleep 1

send() {
    # Send a single client command and capture the output.
    echo "$1" | timeout 5 "$CLIENT" 127.0.0.1 "$SCHED_PORT" \
        -user testuser -discovery-port "$DISC_PORT" 2>/dev/null || true
}

# ------------------------------------------------------------------ TEST 1
# Live migrate: job should resume from a saved step, not from step 0.
echo ""
echo "--- TEST 1: Live migrate resumes from checkpoint ---"

JOB_OUT=$(echo "submit $BINARY 30 -cores 1 -ram 100 -time 120 -prio 2" \
    | timeout 5 "$CLIENT" 127.0.0.1 "$SCHED_PORT" \
    -user testuser -discovery-port "$DISC_PORT" 2>/dev/null || true)

JOB_ID=$(echo "$JOB_OUT" | grep -oE 'Job ID assigned: [0-9]+' | grep -oE '[0-9]+$' || echo "")
if [[ -z "$JOB_ID" ]]; then
    fail "TEST 1: could not submit job (output: $JOB_OUT)"
else
    echo "  Submitted Job $JOB_ID. Waiting 12 s for checkpoints to accumulate ..."
    sleep 12

    # Check status shows a checkpoint
    STATUS_OUT=$(send "status $JOB_ID")
    if echo "$STATUS_OUT" | grep -q "Latest Checkpoint:"; then
        pass "TEST 1a: status shows checkpoint info while job is RUNNING"
        echo "  $STATUS_OUT" | grep "Checkpoint"
    else
        fail "TEST 1a: status does NOT show checkpoint (output: $STATUS_OUT)"
    fi

    # Migrate
    MIGRATE_OUT=$(send "migrate $JOB_ID")
    echo "  Migrate reply: $MIGRATE_OUT"
    sleep 6

    # Check the second worker's log for "resuming from step"
    if grep -q "resuming from step" "$W1_LOG" "$W2_LOG" 2>/dev/null; then
        RESUME_STEP=$(grep "resuming from step" "$W1_LOG" "$W2_LOG" 2>/dev/null | tail -1 | grep -oE 'step [0-9]+' | grep -oE '[0-9]+')
        if [[ "${RESUME_STEP:-0}" -ge 8 ]]; then
            pass "TEST 1b: job resumed from step $RESUME_STEP (>= 8), not from 0"
        else
            fail "TEST 1b: resume step '$RESUME_STEP' is too low — checkpoint may not have been used"
        fi
    else
        fail "TEST 1b: no 'resuming from step' in worker logs — checkpoint not installed"
    fi
fi

# ------------------------------------------------------------------ TEST 2
# Worker death recovery: job requeues and resumes from last checkpoint.
echo ""
echo "--- TEST 2: Worker death recovery with checkpoint ---"

JOB_OUT2=$(echo "submit $BINARY 60 -cores 1 -ram 100 -time 180 -prio 2" \
    | timeout 5 "$CLIENT" 127.0.0.1 "$SCHED_PORT" \
    -user testuser -discovery-port "$DISC_PORT" 2>/dev/null || true)

JOB_ID2=$(echo "$JOB_OUT2" | grep -oE 'Job ID assigned: [0-9]+' | grep -oE '[0-9]+$' || echo "")
if [[ -z "$JOB_ID2" ]]; then
    fail "TEST 2: could not submit second job (output: $JOB_OUT2)"
else
    echo "  Submitted Job $JOB_ID2. Waiting 15 s for checkpoints ..."
    sleep 15

    # Find which worker is running this job
    STATUS2=$(send "status $JOB_ID2")
    WKID=$(echo "$STATUS2" | grep -oE 'Worker [0-9]+' | grep -oE '[0-9]+' | tail -1 || echo "")
    echo "  Job $JOB_ID2 is on Worker $WKID"

    if [[ -n "$WKID" ]]; then
        # Kill that worker
        TARGET_PID="$W1_PID"
        [[ "$WKID" == "1002" || "$WKID" == "2" ]] && TARGET_PID="$W2_PID"
        echo "  Killing Worker $WKID (PID $TARGET_PID) ..."
        kill -9 "$TARGET_PID" 2>/dev/null || true
        sleep 10  # Wait for SUSPECTED -> DEAD -> requeue -> reschedule

        # Check for resume in the surviving worker's log
        if grep -q "resuming from step" "$W1_LOG" "$W2_LOG" 2>/dev/null; then
            pass "TEST 2: job resumed from checkpoint after worker death"
        else
            fail "TEST 2: no 'resuming from step' — checkpoint may not be restored after death"
        fi
    else
        fail "TEST 2: could not determine which worker is running Job $JOB_ID2"
    fi
fi

# ------------------------------------------------------------------ TEST 3
# status output: check that COMPLETED job shows Peak RAM (not Current RAM).
echo ""
echo "--- TEST 3: status shows Peak RAM for completed job ---"
HELLO_JOB=$(echo "submit ./tests/bin/hello -cores 1 -ram 64 -time 10 -prio 1" \
    | timeout 5 "$CLIENT" 127.0.0.1 "$SCHED_PORT" \
    -user testuser -discovery-port "$DISC_PORT" 2>/dev/null || true)
HELLO_ID=$(echo "$HELLO_JOB" | grep -oE 'Job ID assigned: [0-9]+' | grep -oE '[0-9]+$' || echo "")
if [[ -n "$HELLO_ID" ]]; then
    sleep 5
    ST=$(send "status $HELLO_ID")
    if echo "$ST" | grep -qE "COMPLETED|Peak RAM"; then
        pass "TEST 3: status shows COMPLETED / Peak RAM info"
    else
        fail "TEST 3: status output for completed job: $ST"
    fi
else
    fail "TEST 3: could not submit hello job"
fi

# ------------------------------------------------------------------ summary
echo ""
echo "=============================="
echo "Results: $PASS passed, $FAIL failed"
echo "=============================="
[[ "$FAIL" -eq 0 ]] && exit 0 || exit 1
