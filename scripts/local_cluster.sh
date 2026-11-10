#!/usr/bin/env bash
# Start a scheduler + two workers on THIS machine, each worker with its own
# cache folder (Section 13 warns that a shared one hides bugs).
#
#   scripts/local_cluster.sh            # start (no sudo: jobs run as you)
#   SUDO=1 scripts/local_cluster.sh     # workers under sudo (privilege drop)
#   scripts/local_cluster.sh stop
#
# Then in another terminal:   ./client -user lordz -discovery-port $DPORT
# Logs go to run/*.log  (tail -f run/scheduler.log)
set -euo pipefail
cd "$(dirname "$0")/.."

PORT=${PORT:-8080}
DPORT=${DPORT:-9999}
ALGO=${ALGO:-PRIORITY}
mkdir -p run

if [[ "${1:-}" == "stop" ]]; then
    if [[ -f run/pids ]]; then
        # shellcheck disable=SC2046
        kill $(cat run/pids) 2>/dev/null || true
        [[ -n "${SUDO:-}" ]] && sudo pkill -f "./worker 127.0.0.1 $PORT" || true
        rm -f run/pids
    fi
    echo "stopped"
    exit 0
fi

make -s

RUN=""
[[ -n "${SUDO:-}" ]] && RUN="sudo"
# NOTE: plain `sudo VAR=x ./worker` is often refused by sudoers env_reset;
#       `sudo env VAR=x ./worker` always works.

./scheduler "$PORT" "$ALGO" -discovery-port "$DPORT" > run/scheduler.log 2>&1 &
echo $! > run/pids
sleep 0.5

for i in 1 2; do
    $RUN env OSN_CACHE_DIR="run/cache_w$i" OSN_CACHE_SIZE_MB="${OSN_CACHE_SIZE_MB:-512}" \
        ./worker 127.0.0.1 "$PORT" -cores 2 -ram 1024 -discovery-port "$DPORT" \
        < /dev/null > "run/worker$i.log" 2>&1 &
    echo $! >> run/pids
done

sleep 1
echo "scheduler on :$PORT ($ALGO), discovery on udp :$DPORT, 2 workers"
echo "logs: run/scheduler.log run/worker1.log run/worker2.log"
echo "connect: ./client -user lordz -discovery-port $DPORT"
echo "stop:    scripts/local_cluster.sh stop"
