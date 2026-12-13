#!/usr/bin/env bash
# pin-vcpus.sh - give each QEMU vCPU thread of the ota-qemu container its own
# host core, and put the servo's vCPU (CPU 0) alone on the last core at nice -20.
#
# usage: docker/pin-vcpus.sh FIRST_HOST_CORE [NUM_VCPUS] [RT_HOST_CORE]
#   defaults 3, 7 and 11: vCPU1-6 -> host 3..8, vCPU0 -> host 11 (alone in its
#   own L3 complex on a Ryzen 3900X), QEMU's other threads -> 3-8.
#   vCPU k>=1 goes to host core FIRST+k-1; without RT_HOST_CORE (and with
#   non-default FIRST/N) vCPU0 takes FIRST+N-1. The 4-vCPU setup of
#   results/qnx-run2 was `pin-vcpus.sh 8 4`.
#
# Why: on a shared KVM host a vCPU thread is an ordinary Linux thread. If the
# servo's vCPU shares host cores with QEMU's I/O thread, the other vCPUs or
# other host work, it gets descheduled for milliseconds, which the QNX guest
# can only see as late timer pulses. Measured on GPU TY (60 s, 1 kHz, 500 us
# deadline): with the container merely cpuset to 8-11, 75-263 misses per
# minute; with this pinning, 0-7. Uses `docker exec --privileged` because
# taskset/renice on the container's root-owned threads need CAP_SYS_NICE.
set -euo pipefail
FIRST=${1:-3}
N=${2:-7}
RTC=${3:-$([ "$FIRST" = 3 ] && [ "$N" = 7 ] && echo 11 || echo $((FIRST + N - 1)))}
NAME=${QNX_CONTAINER:-ota-qemu}
# QNX_RT_PRIO=P additionally makes every vCPU thread host SCHED_FIFO P, so busy host
# processes (CFS, any cgroup weight) can no longer delay a guest timer interrupt.
# Only sensible with QNX_CPU_PM=0 and a guest that is not 100% busy.
docker exec --privileged -i "$NAME" sh -s "$FIRST" "$N" "$RTC" "${QNX_RT_PRIO:-0}" <<'IN'
F=$1; N=$2; RT=$3; RTP=$4; REST="$F-$((F + N - 2))"
P=$(pgrep -x qemu-system-x86 | head -1)
for t in /proc/$P/task/*; do
  tid=${t##*/}; name=$(cat "$t/comm")
  case "$name" in
    "CPU 0/KVM") taskset -pc "$RT" "$tid" >/dev/null; renice -n -20 -p "$tid" >/dev/null ;;
    "CPU "*"/KVM") k=${name#CPU }; k=${k%/KVM}; taskset -pc "$((F + k - 1))" "$tid" >/dev/null ;;
    *) taskset -pc "$REST" "$tid" >/dev/null ;;
  esac
  # with RT: QEMU's main loop / I/O threads hold the big QEMU lock that a vCPU
  # needs on every device exit, so they get SCHED_FIFO too (one ABOVE the vCPUs: at
  # the same or lower priority on a shared core a busy vCPU starves the lock holder
  # and the guest hangs, which we hit)
  if [ "$RTP" -gt 0 ]; then
    case "$name" in "CPU "*"/KVM") chrt -f -p "$RTP" "$tid" ;; *) chrt -f -p "$((RTP + 1))" "$tid" ;; esac
  fi
done
echo "pinned (host SCHED_FIFO ${RTP}): vCPU0 -> host cpu$RT (nice -20), vCPU1-$((N - 1)) -> host $REST, other QEMU threads -> $REST"
IN
