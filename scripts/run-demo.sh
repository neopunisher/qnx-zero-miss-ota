#!/usr/bin/env bash
# run-demo.sh - run all scenarios on the booted guest and copy the results back.
# usage: scripts/run-demo.sh results/runN [SCENARIOS]   (default: all)
# Records the host's state (other VMs, load) next to the results, since the
# guest shares a loaded host.
set -euo pipefail
cd "$(dirname "$0")/.."
OUT=${1:?results dir}; SC=${2:-all}
NAME=$(basename "$OUT")
mkdir -p "$OUT"
host_state() {
  { echo "## $1 $(date -Is)"; uptime; echo "QEMU containers:";
    docker ps --format '{{.Names}}' | grep -i qemu | while read -r c; do
      echo "  $c cpuset=$(docker inspect "$c" --format '{{.HostConfig.CpusetCpus}}')"; done
    mpstat -P ALL 2 1 | awk '/Average/ {print "  "$2, "usr+sys="$3+$5, "guest="$10, "idle="$12}'; } >> "$OUT/host.txt"
}
host_state before
scripts/qssh "rm -rf /data/ota/$NAME; ota-demo $SC /data/ota/$NAME" | tee "$OUT/console.txt"
host_state after
for f in $(scripts/qssh "ls /data/ota/$NAME"); do scripts/qssh "cat /data/ota/$NAME/$f" > "$OUT/$f"; done
gzip -f "$OUT"/*.csv
ls -la "$OUT"
