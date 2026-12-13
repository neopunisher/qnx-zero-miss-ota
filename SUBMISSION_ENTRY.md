# Devpost entry text: Zero-miss OTA

Paste-ready text for the Devpost form. Numbers come from the **QNX 8.0** run in `results/run2/` (Dec 13, 2026).
Only `[[REPO URL]]` and `[[YOUTUBE URL]]` are left to fill.

---

## Project name

Zero-miss OTA: live-update a 1 kHz brake controller on QNX 8.0 without missing a cycle

## Tagline (≤ 200 characters)

Hot-swap a running QNX 8.0 cruise-control controller for a new version: shadow run, atomic handoff, hot standby and
automatic rollback. 101 live updates, 0 missed cycles.

## Category

- **Automotive & Mobility.**
- This is a separate project from Carter's other entries: /dev/llm (an LLM resource manager next to a servo loop), Jitterscope
  (a host-side trace analyzer), the Ruckig port and the Raspberry Pi 5 PWM driver. It shares no code with them. The only
  things it reuses are build infrastructure: the `mkqnximage` wrapper, the QEMU-in-Docker runner and the video pipeline.

## Inspiration

Cars now get their software over the air, but the code that closes a control loop is usually updated the old way. The car
parks, the ECU reboots or the process restarts, and the loop starts from zero. That is acceptable in a garage. It is not
acceptable for a controller that runs a thousand times a second while the car drives, and a restart loses more than time.
The new process starts with an empty integrator, fresh filters and a jerk limiter that thinks the last command was zero. We
wanted to see how far QNX's process model and message passing get you toward updating such a controller with no visible
effect on the vehicle, and with an automatic way back when the update is bad.

## What it does

- **A simulated vehicle behind a real QNX device.** `actuator` is a resource manager at `/dev/brake`. It simulates the
  longitudinal dynamics of a car with adaptive cruise control following a lead car that brakes hard every 30 s, behind a noisy
  radar. It releases its controller every millisecond with a timer-driven pulse and accepts one acceleration command per cycle
  via `write()`.
- **A deadline monitor in the actuator.** Every cycle it records which command was actuated (the owner's, a fallback, or none),
  when it arrived (`ClockCycles`), how far other controllers' commands diverged, and the release jitter. It writes all of it to a
  per-cycle CSV.
- **Three versions of the ACC controller** (`accd`): v1 (PI gap control), v2 (adds radar filters and a jerk limit, and migrates
  v1's state), and v3, a "bad" update. v3 passes every check in shadow mode, then overruns its budget (or outputs NaN) once it
  owns the actuator.
- **`swapd update NEW`: a live update with zero missed cycles.**
  1. It spawns the new version. The new process gets a snapshot of the old one's state by message, between two cycles, and
     migrates it.
  2. Both versions compute every cycle while the actuator compares them (shadow).
  3. The owner token moves atomically between two cycles (handoff).
  4. The old version keeps computing as a **hot standby** during probation.
  5. On any fault (missed or late command, NaN, out of envelope, divergence, crash), the actuator uses the standby's command
     **for that same cycle**, and swapd hands ownership back. Otherwise the old version is retired.
- **`swapd naive NEW`**, the usual stop-and-restart, for comparison.
- **Measured on QNX 8.0, under load:**
  - **101 live updates: 0 missed cycles.** The worst command latency over all swaps was 101 µs against a 1 ms deadline
    (82 µs in a 60 s baseline without swaps).
  - **11 faulty updates: 11 automatic rollbacks, 0 missed cycles.** The token went back 1-2 cycles after the fault, and 21
    cycles were served by the standby.
  - **Naive restart: 31 missed cycles in 11 updates** (2-7 each), even though the restart takes only ~9 ms on QNX. When the update
    landed in hard braking, the cold restart dropped the brake command from -0.95 to 0 m/s² for ~90 ms. The hot swap's command
    didn't move.

## How we built it

- **Plain C, QNX SDP 8.0 `qcc` (GCC 12.2.0), x86_64.** Six programs: `actuator`, `accd-v1/v2/v3bad` (one source),
  `swapd`, `loadgen`.
- **The actuator** is a resource manager (`resmgr_attach`, `iofunc_attr_init`, custom `io_write`, `io_devctl`,
  `io_close_ocb`). Its tick thread runs at SCHED_FIFO 63 on a `timer_create(CLOCK_MONOTONIC, SIGEV_PULSE)` timer, re-armed with
  `TimerSettime(TIMER_ABSTIME | TIMER_PRECISE)`. It sends each controller a `MsgSendPulse` carrying the cycle number. The
  owner token is a generation number bound to the registering process id. Handoff is a pending token that the tick thread
  applies between closing cycle k and releasing k+1. When an owner process dies, `io_close_ocb` sees it and promotes the standby.
- **Controllers** `name_attach("accd_<pid>")` and run one receive loop (`MsgReceive` with a `TimerTimeout` watchdog). Tick
  pulses, swapd's control messages and the successor's snapshot request all arrive on that one channel, so the snapshot is
  always taken between two cycles. The successor `name_open()`s the old controller and `MsgSend()`s the request. The state struct
  is versioned (schema 1/2) and migrated both ways. Frames the successor missed are replayed from the actuator's 4096-frame ring
  (`devctl GETFRAME`).
- **swapd** uses `posix_spawn` (own process group, log redirection), `devctl` for status, handoff and retire, and a channel that
  receives the actuator's fault pulses (`MsgReceivePulse` + `TimerTimeout`). It logs every phase to stdout and `slog2`.
- **Image:** `mkqnximage --type=qemu --arch=x86_64` from the SDP, plus a `mkqnx6fsimg` buildfile snippet that installs the
  system in `/system/bin` and the two update packages in `/system/ota`. It boots under QEMU/KVM in Docker.
- **Measurement:** `ota-demo` (on target) runs the four scenarios. `scripts/analyze.py` (host) turns the per-cycle CSVs into the
  table and charts.

## Challenges we ran into

- **Our first full run missed the handoff cycle in 4 of 51 swaps.** The release was on time, and the commands from both
  versions were missing. The cause was a `printf`/`fflush` of the handoff log line to the QNX6 data partition, from inside the
  1 kHz tick thread, while it held the mutex. In a VM that is emulated disk I/O on the real-time path. All logging on real-time
  paths now goes through a memory ring drained by a priority-8 thread.
- **A runaway update can starve its own fallback.** With 2 CPUs, the overrunning v3 and the standby at the same priority meant
  one rollback in three still missed a cycle. The actuator now releases the oldest generation at priority 50 and any newer one at
  49. A pulse's priority is the priority its receiver runs at, so this needed no change in the controllers.
- **A busy shared host.** The QNX guest shares a 12-core host with load average 25-30 and other QNX VMs, and its timer
  interrupts were sometimes late by milliseconds. Making the QEMU threads host SCHED_FIFO fixed it. QEMU's I/O thread must sit
  above the vCPUs: we hung the guest once by putting it below them.

## Accomplishments that we're proud of

- 0 missed cycles in 101 live updates and 11 rollbacks, and every one of the 266,205 measured cycles is in the per-cycle CSVs for anyone to check.
- The rollback costs nothing because the decision is made inside the cycle by the actuator, not by the supervisor.
- The comparison is fair: the naive restart on QNX is fast (~9 ms), and it still misses cycles and loses the controller state.

## What we learned

- QNX's "everything is a message" model fits live updates well. A process that owns one channel has natural, lock-free cycle
  boundaries; pulse priorities give you per-generation scheduling for free; `io_close_ocb` tells the device that its owner died.
- In real-time code, an innocent log line can be the bug: the per-cycle CSV found it within one run.

## What's next

- Put the actuator on a real bus (CAN-FD or Ethernet) and run the controller on separate hardware, such as the Raspberry Pi 5 in
  another of Carter's entries.
- Verify signed update packages before spawning, and add model-based plausibility checks for updates that intentionally
  change behaviour.

## Built with

`qnx` `qnx-8.0` `qnx-sdp` `c` `resource-manager` `message-passing` `posix-spawn` `slog2` `qemu` `kvm` `docker` `python`
`matplotlib` `real-time` `automotive` `ota`

## Links

- Code (public, MIT): [[REPO URL]]
- Demo video (YouTube, public, 2:36): [[YOUTUBE URL]]

## QNX evidence (where reviewers can verify the QNX connection)

- `target/actuator.c`:
  - `resmgr_attach`, `iofunc_func_init`/`iofunc_attr_init`, `io_write()`, `io_devctl()`, `io_close_ocb()`, `resmgr_msgread`,
    `_RESMGR_PTR`;
  - `timer_create(SIGEV_PULSE)` + `TimerSettime(TIMER_ABSTIME|TIMER_PRECISE)`, `ChannelCreate`/`ConnectAttach`/`MsgReceivePulse`;
  - `cycle_boundary()`: `MsgSendPulse` with per-generation priority, `ClockCycles`, `SYSPAGE_ENTRY(qtime)`, `slog2`.
- `target/accd.c`: `name_attach`, `name_open` + `MsgSend` (snapshot), `MsgReceive`/`MsgReply`/`MsgError`, `TimerTimeout`,
  `devctl`, SCHED_FIFO.
- `target/swapd.c`: `posix_spawn` with `POSIX_SPAWN_SETPGROUP`, `ChannelCreate`, `MsgReceivePulse` + `TimerTimeout`, `devctl`,
  `name_open`/`MsgSend(ACCD_EXIT)`, `slog2_register`/`slog2c`.
- `target/ota_proto.h`: `__DIOTF`/`__DIOT`/`__DIOF` devctl definitions, `_PULSE_CODE_MINAVAIL` pulse codes, `_IO_MAX` message types.
- `target/Makefile`: `qcc -Vgcc_ntox86_64` (SDP 8.0, GCC 12.2.0), links `-lslog2`.
- `image-cfg/make-image.sh` + `image-cfg/snippets/system_files.custom`: `mkqnximage` QNX 8.0 QEMU image, buildfile lines for
  `/system/bin` and `/system/ota`.
- `results/run2/target.txt`: `uname -a` → `QNX ota-qnx 8.0.0 … x86pc x86_64`, `pidin info`. `results/run2/*.log` and
  `*.csv.gz` were recorded on that target.
- The video shows the QNX 8.0 guest live over ssh (`uname -a`, `pidin`, `swapd`, `slog2info`).
- Build and run instructions: `README.md`. Target: QNX 8.0, x86_64 under QEMU/KVM (2 vCPUs). Toolchain: QNX SDP 8.0 `qcc`
  (GCC 12.2.0). Host: Ubuntu Linux x86_64.

---

## Carter must confirm

- [ ] Create a **new** public repo under CarterCole (suggested name: `qnx-zero-miss-ota`), push this directory, and check that the
      MIT license shows in the About section.
- [ ] Fill `[[REPO URL]]` and `[[YOUTUBE URL]]`; search for `[[` before submitting.
- [ ] Watch `video/out/ota-swap-demo.mp4` once (2:36, synthetic CC0 voice, captions burned in; `ota-swap-demo.srt` can be uploaded
      as a caption track). Upload it to YouTube as **public**.
- [ ] Category: Automotive & Mobility.
- [ ] Submitted by Tue Dec 15, 1:00 PM CT.
