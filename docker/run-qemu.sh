#!/usr/bin/env bash
# run-qemu.sh - boot the ota-swap QNX 8.0 x86_64 image under KVM inside Docker.
#
# usage: docker/run-qemu.sh IMAGE_OUTPUT_DIR [extra qemu args...]
#   IMAGE_OUTPUT_DIR is the output/ directory written by mkqnximage
#   (image-cfg/make-image.sh).
#
# QEMU arguments mirror the SDP's own launcher (mkqnximage/qemu/runimage):
# IFS via -kernel, IDE disk, virtio-net with the MAC mkqnximage baked in. The
# one change is networking: QEMU user networking with guest :22 forwarded to
# 127.0.0.1:$SSH_PORT, so no root or host bridge is needed.
#
# Env overrides:
#   OTA_CONTAINER container name (default ota-qemu)
#   QNX_SMP   vCPUs (default 2)          QNX_MEM  RAM (default 2G)
#   SSH_PORT  host port -> guest :22 (default 2227)
#   QNX_CPUSET  host cores (default 1-2); vCPUs are pinned one per core by
#             docker/pin-vcpus.sh after boot (QNX_PIN=0 skips that)
#   HEADLESS  1 = run detached, serial console to IMAGE_OUTPUT_DIR/qemu.out
# -overcommit cpu-pm=on keeps idle vCPUs in the guest's HLT instead of exiting
# to KVM, which removes ms-scale wake-up delays (but each vCPU thread then uses
# 100% of its host core: `docker rm -f ota-qemu` when done).
set -euo pipefail
OUT=$(readlink -f "${1:?mkqnximage output dir}"); shift
IMAGE=${QNX_QEMU_IMAGE:-cartertech/qnx-qemu}
NAME=${OTA_CONTAINER:-ota-qemu}
SMP=${QNX_SMP:-2}
MEM=${QNX_MEM:-2G}
SSH_PORT=${SSH_PORT:-2227}
HEADLESS=${HEADLESS:-0}
CPUSET=${QNX_CPUSET:-1-2}
PIN=${QNX_PIN:-1}
CPU=${QNX_CPU:-host,+invtsc}
# QNX_CPU_PM=0 drops -overcommit cpu-pm=on: idle vCPUs then sleep on the host, which is
# what you want together with QNX_RT_PRIO (host SCHED_FIFO vCPU threads, see pin-vcpus.sh)
CPU_PM=${QNX_CPU_PM:-1}
PM_ARGS=(); [ "$CPU_PM" = 1 ] && PM_ARGS=(-overcommit cpu-pm=on)

[ -e /dev/kvm ] || { echo "/dev/kvm missing" >&2; exit 1; }
[ -f "$OUT/ifs.bin" ] && [ -f "$OUT/disk-qemu.vmdk" ] || { echo "$OUT has no ifs.bin/disk-qemu.vmdk" >&2; exit 1; }
MAC=$(sed -n "s/^OPT_MACADDR='\(.*\)'/\1/p" "$OUT/options")
[ -n "$MAC" ] || { echo "no OPT_MACADDR in $OUT/options" >&2; exit 1; }
docker image inspect "$IMAGE" >/dev/null 2>&1 || \
  docker build -t "$IMAGE" -f "$(dirname "$0")/Dockerfile.qemu" "$(dirname "$0")"

if [ "$HEADLESS" = 1 ]; then
  rm -f "$OUT/qemu.out"
  run=(docker run -d --name "$NAME")
  console=(-serial file:/work/qemu.out -display none -monitor none)
else
  run=(docker run --rm -it --name "$NAME")
  console=(-nographic -serial mon:stdio)
fi
[ -n "$CPUSET" ] && run+=(--cpuset-cpus "$CPUSET")
# Maximum CPU weight: the default (100, shared by every vCPU thread) lets busy
# host services preempt a vCPU for milliseconds, which the guest sees as late
# timers (measured: 2.4% misses in the clean scenario at 100, 0.02% at max).
run+=(--cpu-shares "${QNX_CPU_SHARES:-262144}")
if [ "$PIN" = 1 ] && [ -n "$CPUSET" ]; then
  ( sleep 5; QNX_RT_PRIO=${QNX_RT_PRIO:-} QNX_CONTAINER=$NAME "$(dirname "$0")/pin-vcpus.sh" "${CPUSET%%[-,]*}" "$SMP" >&2 ) &
fi
exec "${run[@]}" --device /dev/kvm \
  -p "127.0.0.1:${SSH_PORT}:${SSH_PORT}" \
  -v "$OUT":/work \
  "$IMAGE" \
  -enable-kvm -cpu "$CPU" -smp "$SMP" -m "$MEM" \
  "${PM_ARGS[@]}" -name ota-qnx,debug-threads=on \
  -kernel /work/ifs.bin \
  -drive file=/work/disk-qemu.vmdk,if=ide,id=drv0 \
  -netdev "user,id=net0,hostfwd=tcp:0.0.0.0:${SSH_PORT}-:22" \
  -device "virtio-net-pci,netdev=net0,mac=$MAC" \
  -object rng-random,filename=/dev/urandom,id=rng0 -device virtio-rng-pci,rng=rng0 \
  "${console[@]}" "$@"
