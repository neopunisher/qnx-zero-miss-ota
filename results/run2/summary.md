# Results: run2

QNX 8.0.0 x86_64 guest, 2 vCPUs, QEMU/KVM in Docker (container `ota-qemu`, host cores 1-2), 1 kHz actuator, controllers SCHED_FIFO 50/49, loadgen (2 threads, 50 % duty + file I/O) at SCHED_FIFO 10 in every scenario.

| scenario | cycles | updates | missed cycles | fallback cycles | cmd latency p50 / p99.9 / max (µs) | release jitter p99.9 / max (µs) |
|---|---:|---:|---:|---:|---:|---:|
| A baseline, v1 only, 60 s | 64,012 | 0 | **0** | 0 | 9 / 29 / 82 | 70 / 244 |
| B live hot swaps v1↔v2 | 130,924 | 101 | **0** | 0 | 11 / 34 / 101 | 71 / 481 |
| C faulty v3 → rollback | 30,852 | 11 | **0** | 21 | 11 / 39 / 354 | 63 / 95 |
| D naive stop + restart | 40,417 | 11 | **31** | 0 | 9 / 25 / 296 | 62 / 598 |

## Per update

- **Live hot swap (B):** 101 updates (v1→v2→v1…, the last one timed into the lead car's hard braking), all committed. Missed cycles per update: **0 max, 0 total**; fallback cycles: 0. Shadow divergence max 0.167 m/s² (tolerance 0.30). Each update took 816-1742 ms end to end (300 shadow + 500 probation cycles).
- **Faulty update (C):** 11 updates to v3 (10 with the overrun bug, 1 with the NaN bug), all rolled back automatically, 1-2 cycles after the fault. Missed cycles: **0**. 21 cycles were actuated from the hot standby's command (1-2 per rollback).
- **Naive stop + restart (D):** 11 updates. Missed cycles per update: **2-7, mean 2.8, total 31**. Every restart also lost the controller state (integrator, filters, jerk limiter): see braking.png.

## Host during the run

Other QEMU guests running on the same host during this run (each a separate QNX hackathon entry): `qnx-qemu` (cores 3-8,11), `ruckig-qemu` (cores 9-10). The host load average was about 25-30 on 12 cores. The ota-qemu vCPU threads ran at host SCHED_FIFO 10 (QEMU's other threads at 11), see `docker/pin-vcpus.sh`. Raw host snapshots: `host.txt`.

Actuator SUMMARY lines:

```
A: cycles=64012 missed=0 fallback=0 late=0 dup=0 rejected=0 envelope=0 handoffs=1 faults=0 skipped_periods=0 active_lat_mean_us=9.6 active_lat_max_us=81.7 release_jitter_max_us=244.3
B: cycles=130924 missed=0 fallback=0 late=0 dup=0 rejected=0 envelope=0 handoffs=102 faults=0 skipped_periods=0 active_lat_mean_us=12.0 active_lat_max_us=100.7 release_jitter_max_us=480.9
C: cycles=30852 missed=0 fallback=21 late=10 dup=0 rejected=0 envelope=1 handoffs=23 faults=11 skipped_periods=0 active_lat_mean_us=12.6 active_lat_max_us=354.3 release_jitter_max_us=94.9
D: cycles=40417 missed=31 fallback=0 late=0 dup=0 rejected=0 envelope=0 handoffs=12 faults=13 skipped_periods=0 active_lat_mean_us=9.7 active_lat_max_us=295.7 release_jitter_max_us=597.6
```
