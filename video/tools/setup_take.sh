#!/bin/sh
# setup_take.sh - start the actuator and the background load in the guest, detached
# (an ssh -tt session would take them down when it ends), before recording the scenes.
exec "$(dirname "$0")/../../scripts/qssh" 'slay -f -Q actuator accd-v1 accd-v2 accd-v3bad loadgen; sleep 1
rm -rf /data/ota/video; mkdir -p /data/ota/video; rm -f /data/ota/accd.log
nohup actuator --csv /data/ota/video/take.csv > /data/ota/video/actuator.log 2>&1 < /dev/null &
nohup loadgen --threads 2 --prio 10 --duty 50 > /dev/null 2>&1 < /dev/null &
sleep 1; ls /dev/brake'
