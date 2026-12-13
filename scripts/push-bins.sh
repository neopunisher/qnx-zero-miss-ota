#!/bin/sh
# push-bins.sh - copy freshly built target binaries to /data/ota/bin on the running guest
# (for iterating without rebuilding the image; the image puts them in /system/bin and /system/ota)
set -e
cd "$(dirname "$0")/.."
scripts/qssh 'mkdir -p /data/ota/bin'
for b in actuator accd-v1 accd-v2 accd-v3bad swapd loadgen; do
  scripts/qssh "cat > /data/ota/bin/$b && chmod +x /data/ota/bin/$b" < target/build/x86_64/$b
done
scripts/qssh 'cat > /data/ota/bin/ota-demo && chmod +x /data/ota/bin/ota-demo' < target/demo.sh
echo pushed
