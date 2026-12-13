#!/usr/bin/env bash
# make-image.sh - build the QNX 8.0 x86_64 QEMU image for ota-swap with the
# SDP's mkqnximage: the stock QNX 8.0 image (instrumented kernel procnto-smp-instr,
# tracelogger, sshd) plus /system/bin/{actuator,accd-v1,swapd,loadgen,ota-demo} and the update packages /system/ota/{accd-v2,accd-v3bad}.
#
# usage: image-cfg/make-image.sh [IMAGE_DIR] [SDP_DIR]
#   IMAGE_DIR default ./image (gitignored); boot it with docker/run-qemu.sh IMAGE_DIR/output
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
IMG=$(mkdir -p "${1:-$ROOT/image}" && cd "${1:-$ROOT/image}" && pwd)
SDP=${2:-$HOME/qnx800}
# shellcheck disable=SC1091
source "$SDP/qnxsdp-env.sh"
make -C "$ROOT/target" ARCH=x86_64
mkdir -p "$IMG/local/snippets"
for f in "$ROOT"/image-cfg/snippets/*.custom; do
  sed -e "s|@ROOT@|$ROOT|g" "$f" > "$IMG/local/snippets/$(basename "$f")"
done
# --ssh-ident takes the PUBLIC key (copied verbatim to root's authorized_keys).
SSH_KEY=${SSH_KEY:-$HOME/.ssh/id_ed25519.pub}
case "$SSH_KEY" in *.pub) ;; *) echo "SSH_KEY must be a .pub file" >&2; exit 1;; esac
cd "$IMG"
mkqnximage --type=qemu --arch=x86_64 --hostname=ota-qnx --ssh-ident="$SSH_KEY" --noprompt --build ${MKQNXIMAGE_OPTS:-}
grep -E "^OPT_(MACADDR|HOSTNAME)=" output/options
echo "image built in $IMG/output; boot: docker/run-qemu.sh $IMG/output"
