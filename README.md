# Zero-miss OTA: live-update a 1 kHz brake controller on QNX 8.0 without missing a cycle

A car's adaptive cruise control (ACC) controller sends one brake/throttle command per millisecond to the actuator. The usual
way to install an over-the-air (OTA) update of that controller is to stop the process and start the new one. That misses
cycles, and it throws away the controller's state: integrator, filters, jerk limiter. This project replaces the running
controller with the new version **while it drives**, with **zero missed cycles**, and rolls back automatically, still with
zero missed cycles, when the new version misbehaves.

```
qnx# swapd update /system/ota/accd-v2
[swapd     0.10 ms] UPDATE v1 (pid 983064, token 1) -> /system/ota/accd-v2, cycle 4857
[swapd     3.71 ms] phase SPAWN  : pid 1064985 registered as SHADOW, token 2, v2, after 3.60 ms (state snapshot via MsgSend to accd_983064)
[swapd   509.73 ms] phase SHADOW : 508 cycles compared in 506 ms, max |v2 - v1| = 0.080 m/s^2 (tol 0.30), 0 over
[swapd   509.77 ms] phase HANDOFF: token 2 owns /dev/brake from cycle 5368; v1 stays warm as HOT STANDBY
[swapd  2016.71 ms] phase PROBATION: 1500 cycles clean
[swapd  2016.78 ms] phase COMMIT : v1 retired (ACCD_EXIT), v2 is the only controller. total 2017 ms, missed cycles: 0
```

![missed cycles per update](docs/img/headline.png)

Category: **Automotive & Mobility**. Built for the QNX Global Hackathon 2026. MIT licensed. Plain C, built with the QNX SDP 8.0
toolchain, measured on a QNX 8.0 target.

## Results (QNX 8.0, `results/run2`)

Every scenario ran with background load (`loadgen`: 2 CPU-bound threads at 50 % duty plus file I/O, SCHED_FIFO 10).

| scenario | cycles | updates | missed cycles | cycles served by the standby | command latency p50 / p99.9 / max |
|---|---:|---:|---:|---:|---:|
| A: baseline, v1 only, 60 s | 64,012 | 0 | **0** | 0 | 9 / 29 / 82 µs |
| B: live hot swaps v1 ↔ v2 | 130,924 | 101 | **0** | 0 | 11 / 34 / 101 µs |
| C: faulty update v3, automatic rollback | 30,852 | 11 | **0** | 21 | 11 / 39 / 354 µs |
| D: naive stop + restart (for comparison) | 40,417 | 11 | **31** (2-7 per update) | 0 | 9 / 25 / 296 µs |

- **101 live updates, 0 missed cycles.** All of them committed. In shadow the new version never differed from the old one by
  more than 0.167 m/s² (tolerance 0.30). The worst command latency across all 101 swaps was 101 µs, against a 1 ms deadline
  and a 82 µs worst case in the 60 s baseline without any swap.
- **11 faulty updates, 11 automatic rollbacks, 0 missed cycles.** Ten had v3's overrun bug and one had its NaN bug. Each fault was
  caught in its first cycle. The token went back to the old version 1-2 cycles later, and in between the actuator used the hot
  standby's command for the same cycle (21 cycles in total).
- **Naive stop + restart: 31 missed cycles in 11 updates**, even though the restart takes only ~9 ms on QNX. Every restart also
  lost the controller state. Timed into the lead car's hard braking, the cold v2 dropped the brake command from -0.95 to 0 m/s²
  and took ~90 ms to ramp back (`docs/img/braking.png`). The hot swap's command did not move.

![latency around the swap](docs/img/latency_swap.png)
![update during braking](docs/img/braking.png)
![rollback](docs/img/rollback.png)

Full table, per-update numbers and the host state: [`results/run2/summary.md`](results/run2/summary.md). The raw per-cycle CSVs
(`*.csv.gz`, one row per 1 ms cycle: owner, command source, latency, divergence, vehicle state) and every swapd and actuator log
line are in the same folder. Reproduce the charts with `uv run scripts/analyze.py results/run2`.

**Honest caveats.** These are numbers from a QNX 8.0 guest under QEMU/KVM (2 vCPUs) on a busy shared Linux host (load average
25-30 on 12 cores, two other QNX VMs running), not from vehicle hardware. To keep host noise out of the guest's timer, the VM's
threads ran at host SCHED_FIFO (see "Build and run on QNX 8.0"). The first full run (`results/run1-superseded`) was disturbed by another
VM that was briefly pinned to the same host cores. It also showed two real problems in this project, both now fixed: see "What the
first run taught us".

## How it works

Three kinds of process run on the target:

| process | role | QNX mechanisms |
|---|---|---|
| `actuator` | Owns `/dev/brake`, a resource manager. It simulates the car: longitudinal dynamics, a lead car that brakes hard every 30 s, a noisy radar. It owns the 1 kHz clock and is the **deadline monitor**. | `resmgr_attach`, `iofunc_*`, `io_write`/`io_devctl`/`io_close_ocb` handlers; `timer_create(SIGEV_PULSE)` + `TimerSettime(TIMER_ABSTIME\|TIMER_PRECISE)`; tick thread SCHED_FIFO 63; `MsgSendPulse` release pulses; `ClockCycles` timestamps; `slog2` |
| `accd-v1`, `accd-v2`, `accd-v3bad` | ACC controller: a PI gap controller with relative-speed feedback (v1); plus radar filters and a jerk limit (v2); v2's law plus a latent bug (v3). One source, `-DACCD_VERSION`. | `name_attach("accd_<pid>")` channel; `MsgReceive` with `TimerTimeout` watchdog; `devctl()` / `write()` on `/dev/brake`; `name_open` + `MsgSend`/`MsgReply` for the state snapshot |
| `swapd` | Update supervisor: `start`, `update`, `naive`, `status`. | `posix_spawn` (own process group, log redirection); `ChannelCreate` + `MsgReceivePulse` + `TimerTimeout` for fault pulses; `devctl` |

**Every cycle**, the actuator's tick thread (SCHED_FIFO 63):
1. closes the previous cycle. If the owner's command is there, finite and inside the envelope ([-8, 3] m/s²), it actuates that
   command. If not, it actuates the hot standby's (or shadow's) command for **the same cycle**, which counts as a fallback,
   not a miss, and sends `PC_FAULT` to swapd. Only when no valid command exists does it hold the last command and count a **missed
   cycle**;
2. compares every follower's command with the owner's (divergence);
3. applies a pending ownership handoff, so the switch is atomic between two cycles;
4. steps the vehicle, publishes the next sensor frame into a 4096-frame ring, and pulses every controller. The oldest generation
   is released at priority 50 and any newer one at 49, so an update that runs away can never take the CPU from its own fallback.

**A live update** (`swapd update NEW`, sequence diagram in [`docs/ARCHITECTURE.md`](docs/ARCHITECTURE.md)):
1. **Spawn.** `posix_spawn(NEW --join accd_<oldpid>)`. The new process registers with `/dev/brake` as a SHADOW (it gets a
   generation token), then `name_open()`s the old controller and `MsgSend()`s a snapshot request. The old one replies from its
   receive loop *between two cycles*, so the state is cycle-consistent. The new version migrates it: schema 1 → 2 adds filter
   state; 2 → 1 drops it. If it missed any frames, it replays them from the actuator's ring.
2. **Shadow.** Both versions compute every cycle; only the owner's command actuates. The actuator compares them every cycle.
   swapd aborts if the shadow misses cycles or diverges beyond tolerance, and the new version never actuates.
3. **Handoff.** `DCMD_BRAKE_HANDOFF` sets a pending owner; the tick thread switches the token between two cycles. The old
   version keeps running as a **hot standby** (it still computes every cycle).
4. **Probation** (default 1,500 cycles). On a fault pulse from the actuator (missed or late command, NaN or out of envelope,
   process died) or on divergence from the standby, swapd **rolls back**: the token goes back to the standby at the next
   boundary, and the new version is retired and killed. The cycles in between were already served from the standby's command.
5. **Commit.** `DCMD_BRAKE_RETIRE` + `ACCD_EXIT` message to the old version.

`swapd naive NEW` is the comparison: `SIGTERM` the old controller, wait until the actuator sees it gone, spawn the new one with
`--claim`, wait until it owns the actuator.

### What the first run taught us

In `results/run1-superseded` (51 swaps), 4 swaps missed exactly **the handoff cycle**. In each of them the release was on time,
and the commands from both versions were missing. The cause was ours: the tick thread logged the handoff with `printf` +
`fflush` to a file on the QNX6 data partition while it held the state mutex, so a disk write in the VM (emulated IDE) sat on the
1 kHz path. All logging on real-time paths now goes through a memory ring drained by a priority-8 thread (`target/dlog.h`).

With that fixed, a test run still showed one missed cycle in 3 rollbacks: the overrunning v3 and the standby both ran at
priority 50 on 2 CPUs. The controllers are now released at 50 (the oldest generation) and 49 (any newer one), and the next 9
rollbacks had no misses. The other misses in run 1 came with releases that were 1-12 ms late. At that time another hackathon VM (`pi5s-qemu`) was
pinned to the same two host cores, which `results/run1-superseded/host.txt` shows. After both fixes, `results/run2` had 0 misses
in 101 + 11 updates.

## Build and run on QNX 8.0

**Versions used:** QNX SDP 8.0 (QNX 8.0.0 target, `procnto-smp-instr`), the SDP's `qcc` with GCC 12.2.0 (`gcc_ntox86_64`,
`x86_64-pc-nto-qnx8.0.0-gcc 12.2.0`). Host: Ubuntu Linux x86_64 with Docker and KVM. **Target: QNX 8.0 x86_64 under QEMU/KVM**,
2 vCPUs, 2 GB, built with the SDP's `mkqnximage --type=qemu`. The code also builds for aarch64le (`make -C target ARCH=aarch64le`)
but was only run on x86_64.

```sh
source ~/qnx800/qnxsdp-env.sh                       # QNX SDP 8.0 environment (qcc, mkqnximage)
make -C target                                      # -> target/build/x86_64/{actuator,accd-v1,accd-v2,accd-v3bad,swapd,loadgen}
MKQNXIMAGE_OPTS=--data-size=300 image-cfg/make-image.sh   # QNX 8.0 QEMU image -> ./image/output
HEADLESS=1 QNX_CPUSET=1-2 QNX_SMP=2 QNX_CPU_PM=0 QNX_RT_PRIO=10 docker/run-qemu.sh image/output
                                                    # boots container "ota-qemu", guest ssh on 127.0.0.1:2227
scripts/qssh uname -a                               # QNX ota-qnx 8.0.0 ... x86pc x86_64
scripts/run-demo.sh results/runN                    # scenarios A-D on the target, results copied back
uv run scripts/analyze.py results/runN              # summary.md + docs/img/*.png
docker rm -f ota-qemu                               # when done
```

`image-cfg/make-image.sh` builds the stock QNX 8.0 QEMU image with the SDP's `mkqnximage` and adds a `mkqnx6fsimg` buildfile
snippet (`image-cfg/snippets/system_files.custom`). The snippet installs the system (`/system/bin/actuator`, `accd-v1`,
`swapd`, `loadgen`, `ota-demo`) and the two "downloaded" update packages (`/system/ota/accd-v2`, `/system/ota/accd-v3bad`). The
image also gets your ssh public key (`SSH_KEY`, default `~/.ssh/id_ed25519.pub`).

`docker/run-qemu.sh` runs QEMU/KVM in a container (no root, no qemu on the host). On a busy host:
- `QNX_CPUSET` pins the VM to host cores;
- `QNX_RT_PRIO=10` makes the vCPU threads host SCHED_FIFO 10 and QEMU's other threads 11 (`docker/pin-vcpus.sh`, via
  `docker exec --privileged`);
- `QNX_CPU_PM=0` lets idle vCPUs sleep, so RT vCPU threads leave the rest of the host alone.

QEMU's main thread must sit **above** the vCPUs: at a lower RT priority on a shared core, a busy vCPU starved it and the guest
hung, which we hit once.

On the target, by hand:

```sh
actuator --csv /data/ota/run.csv &           # /dev/brake, 1 kHz, prints a SUMMARY and writes the CSV on SIGINT
loadgen --threads 2 --prio 10 --duty 50 &    # optional background load
swapd start  /system/bin/accd-v1             # first controller
swapd update /system/ota/accd-v2             # live update (options: --shadow N --probation N --max-div-over N)
swapd update /system/ota/accd-v3bad --bug-after 1000            # faulty: overruns after 1000 active cycles -> rollback
swapd update /system/ota/accd-v3bad --bug nan --bug-after 1000  # faulty: NaN -> rollback
swapd naive  /system/bin/accd-v1             # the usual way, for comparison
swapd status
slog2info | grep ota_                        # handoffs and faults in the system log
ota-demo all /data/ota/runN                  # the whole measurement (A, B, C, D)
```

## What's in the repo

| path | what |
|---|---|
| `target/ota_proto.h` | the protocol: devctl commands, pulse codes, command/frame structs, versioned controller state |
| `target/actuator.c` | `/dev/brake` resource manager, vehicle model, deadline monitor, ownership/handoff, per-cycle CSV |
| `target/accd.c` | the controller (v1, v2, v3bad from one source), snapshot server/client, state migration |
| `target/accd_law.h` | vehicle model and control laws (plain C, also builds on the host: `tests/law_sim.c`) |
| `target/swapd.c` | the update supervisor: spawn, shadow, handoff, probation, rollback, commit; naive restart |
| `target/dlog.h` | deferred logging for real-time threads |
| `target/loadgen.c`, `target/demo.sh` | background load; the on-target measurement script (`ota-demo`) |
| `image-cfg/` | `mkqnximage` script and buildfile snippet for the QNX 8.0 QEMU image |
| `docker/` | QEMU/KVM runner, vCPU pinning and host RT priorities |
| `scripts/` | `qssh`, `push-bins.sh` (iterate without rebuilding the image), `run-demo.sh`, `analyze.py` |
| `results/run2/` | the measured run: per-cycle CSVs, logs, `summary.md`, host snapshots |
| `results/run1-superseded/` | the first run, kept for the bug it found |
| `docs/` | `ARCHITECTURE.md` (sequence diagram), `DECK_NOTES.md`, charts |
| `video/` | demo video, its script and the tools that made it |

## Limits and next steps

- The vehicle is simulated inside the actuator. A real ECU would put the actuator on CAN or Ethernet, and the plausibility
  checks would come from the safety concept, not from the three used here (miss, envelope, divergence).
- Shadow comparison needs the new version to stay close to the old one. A deliberate behaviour change (new tuning) needs a
  wider tolerance or a model-based check.
- The binaries live on `/system`; a real OTA flow would verify a signed package first. The swap protocol starts after that.
- QNX 8.0 has no adaptive partitioning, so the "a newer version can't starve the old one" rule uses priorities (50/49).
  CPU budgets per generation would be stronger.

## License

MIT, see [LICENSE](LICENSE).
