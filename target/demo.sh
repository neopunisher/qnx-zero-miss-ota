#!/bin/sh
# ota-demo - run the measurement scenarios on the QNX 8.0 target.
#
# usage: ota-demo SCENARIO [OUTDIR] [COUNT]
#   A  baseline: v1 alone for 60 s, under load (loadgen: 2 threads, 50% duty, SCHED_FIFO 10)
#   B  COUNT (default 100) live updates v1 -> v2 -> v1 ... under load
#   C  COUNT (default 10) updates to the faulty v3 (overrun bug) + 1 with the NaN bug: automatic rollback
#   D  COUNT (default 10) naive stop-and-restart updates, for comparison
#   all  A, B, C, D
# Results: OUTDIR (default /data/ota/run1)/<S>.csv (+ .marks, .log)
#
# Copyright (c) 2026 Carter Cole. MIT licensed.
S=${1:?scenario A|B|C|D|all}
OUT=${2:-/data/ota/run1}
COUNT=$3
mkdir -p "$OUT"
BIN=${OTA_BIN:-/system/bin}     # installed system
PKG=${OTA_PKG:-/system/ota}     # "downloaded" update packages
export PATH=$BIN:$PATH

begin() {   # $1 = name, $2 = duration (0 = until stopped)
    LOG=$OUT/$1.log
    : > "$LOG"
    slay -f -Q actuator accd-v1 accd-v2 accd-v3bad loadgen >/dev/null 2>&1
    sleep 1
    actuator --csv "$OUT/$1.csv" --duration-s "$2" >> "$LOG" 2>&1 &
    APID=$!
    while [ ! -e /dev/brake ]; do sleep 0.1; done
    loadgen --threads 2 --prio 10 --duty 50 >> "$LOG" 2>&1 &
    LPID=$!
    swapd --log "$LOG" start $BIN/accd-v1 | tee -a "$LOG"
    sleep 2
}

end() {
    sleep 2
    kill "$LPID" 2>/dev/null
    kill -INT "$APID" 2>/dev/null
    wait "$APID" 2>/dev/null
    sleep 0.5
    grep -h "SUMMARY" "$LOG"
}

run_A() {
    echo "=== A: baseline, accd-v1 alone, 60 s, loadgen at prio 10 ==="
    begin A 0
    sleep 60
    end
}

run_B() {
    N=${COUNT:-100}
    echo "=== B: $N live updates (v1 <-> v2) under load ==="
    begin B 0
    i=1
    while [ $i -le $N ]; do
        if [ $((i % 2)) = 1 ]; then NEW=$PKG/accd-v2; else NEW=$BIN/accd-v1; fi
        echo "--- swap $i/$N -> $(basename $NEW)" | tee -a "$LOG"
        swapd --log "$LOG" --shadow 300 --probation 500 update $NEW | tee -a "$LOG" | grep -E "RESULT|phase (HANDOFF|COMMIT)"
        sleep 0.3
        i=$((i + 1))
    done
    echo "--- swap while the lead car brakes hard -> accd-v2" | tee -a "$LOG"
    [ "$(basename $NEW)" = accd-v2 ] && { swapd --log "$LOG" --shadow 300 --probation 500 update $BIN/accd-v1 >> "$LOG"; }
    swapd waitphase 8.2 | tee -a "$LOG"
    swapd --log "$LOG" --shadow 300 --probation 500 update $PKG/accd-v2 | tee -a "$LOG" | grep -E "RESULT|phase (HANDOFF|COMMIT)"
    end
}

run_C() {
    N=${COUNT:-10}
    echo "=== C: $N updates to the faulty v3 (overrun), 1 with NaN: automatic rollback ==="
    begin C 0
    i=1
    while [ $i -le $N ]; do
        echo "--- bad update $i/$N (overrun bug)" | tee -a "$LOG"
        swapd --log "$LOG" --shadow 500 --probation 3000 update $PKG/accd-v3bad --bug overrun --bug-after 1000 | tee -a "$LOG"
        sleep 1
        i=$((i + 1))
    done
    echo "--- bad update (NaN bug)" | tee -a "$LOG"
    swapd --log "$LOG" --shadow 500 --probation 3000 update $PKG/accd-v3bad --bug nan --bug-after 1000 | tee -a "$LOG"
    end
}

run_D() {
    N=${COUNT:-10}
    echo "=== D: $N naive stop-and-restart updates (v1 <-> v2) under load ==="
    begin D 0
    i=1
    while [ $i -le $N ]; do
        if [ $((i % 2)) = 1 ]; then NEW=$PKG/accd-v2; else NEW=$BIN/accd-v1; fi
        echo "--- naive $i/$N -> $(basename $NEW)" | tee -a "$LOG"
        swapd --log "$LOG" naive $NEW | tee -a "$LOG" | grep -E "RESULT"
        sleep 1.5
        i=$((i + 1))
    done
    echo "--- naive restart while the lead car brakes hard -> accd-v2" | tee -a "$LOG"
    [ "$(basename $NEW)" = accd-v2 ] && { swapd --log "$LOG" naive $BIN/accd-v1 >> "$LOG"; sleep 1; }
    swapd waitphase 8.5 | tee -a "$LOG"
    swapd --log "$LOG" naive $PKG/accd-v2 | tee -a "$LOG" | grep -E "RESULT"
    end
}

case "$S" in
    A) run_A ;;
    B) run_B ;;
    C) run_C ;;
    D) run_D ;;
    all) run_A; run_B; run_C; run_D ;;
    *) echo "unknown scenario $S" >&2; exit 2 ;;
esac
