# Deck notes: Zero-miss OTA (9 slides)

Numbers are from `results/run2` (QNX 8.0 x86_64 guest, QEMU/KVM, 2 vCPUs, under load). Charts are in `docs/img/`.

## 1. Title
- **Zero-miss OTA**: live-update a 1 kHz brake controller on QNX 8.0 without missing a cycle.
- Shadow run · atomic handoff · hot standby · automatic rollback.
- QNX Global Hackathon 2026 · Automotive & Mobility · MIT.

## 2. The problem
- OTA updates reach the controllers that close control loops, and those run every 1 ms while the car drives.
- The usual update is stop, then start: cycles with no command, and the controller state (integrator, filters, jerk limiter) is lost.
- Key point: even when a restart is fast, it is not seamless.

## 3. The setup on QNX 8.0
- `actuator` = resource manager `/dev/brake`: simulated car with ACC following a lead car that brakes hard every 30 s. It owns
  the 1 kHz clock (pulse timer, SCHED_FIFO 63) and is the deadline monitor.
- `accd` v1 / v2 / v3bad: the controller. v2 adds filters and a jerk limit; v3 hides a latent bug.
- `swapd`: the update supervisor. `loadgen` at priority 10 runs in every scenario.

## 4. The protocol (diagram from `docs/ARCHITECTURE.md`)
- SPAWN (`posix_spawn`, register as SHADOW, `name_open` + `MsgSend` state snapshot, migrate schema 1→2)
- SHADOW (both compute, the actuator compares every cycle, tolerance 0.30 m/s²)
- HANDOFF (owner token switched between two cycles)
- PROBATION (old version = hot standby, still computing)
- COMMIT, or ROLLBACK if anything goes wrong.

## 5. Three rules that make it zero-miss
- The actuator decides **per cycle**: a missing or invalid owner command → the standby's command for the same cycle (fallback, not miss).
- Release priority by generation: oldest 50, newer 49. A runaway update can't take the CPU from its fallback.
- Nothing on the 1 kHz path touches the disk (`dlog.h`). The first run proved why.

## 6. Headline result (`headline.png`)
| | updates | missed cycles |
|---|---:|---:|
| live hot swap | 101 | **0** |
| faulty update → automatic rollback | 11 | **0** (21 cycles served by the standby) |
| naive stop + restart | 11 | **31** (2-7 per update) |

## 7. Latency and the vehicle (`latency_swap.png`, `braking.png`)
- Worst command latency over 101 swaps: **101 µs** (baseline without swaps: 82 µs; deadline 1000 µs). p99.9: 34 µs.
- Probation adds ~5 µs: the standby computes first, at the higher priority.
- An update during hard braking: the naive restart dropped the brake command from -0.95 to 0 m/s² for ~90 ms; the hot swap's
  command didn't move.

## 8. A bad update (`rollback.png`)
- v3 passes 500 shadow cycles (identical output), then overruns 2.5 ms per cycle 1,000 cycles after taking over.
- Fault detected in its first cycle. Standby's command used for 1-2 cycles; token back to the old version; v3 killed.
- The NaN variant is caught by the envelope check in the same way. 11 of 11 rolled back, 0 missed.

## 9. Honest notes and what's next
- Measured in a QNX 8.0 guest under QEMU/KVM on a busy shared host (load ~25-30 on 12 cores), not on vehicle hardware. The VM
  threads ran at host SCHED_FIFO.
- The first run found our own bug: a log `fflush` in the tick thread missed the handoff cycle in 4 of 51 swaps. Fixed and documented.
- Next: a real bus (CAN-FD or Ethernet) to a separate controller board, signed packages, model-based checks for intentional
  behaviour changes.
- Repo: https://github.com/neopunisher/qnx-zero-miss-ota · Video: [[YOUTUBE URL]]
