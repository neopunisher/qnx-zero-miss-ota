# Architecture

## Processes and channels

```mermaid
flowchart LR
    subgraph actuator["actuator  (resource manager /dev/brake)"]
        tick["tick thread<br/>SCHED_FIFO 63<br/>timer_create(SIGEV_PULSE) 1 kHz"]
        rm["resmgr thread<br/>io_write / io_devctl / io_close_ocb"]
        plant[("vehicle model<br/>+ 4096-frame ring")]
        tick --- plant
        rm --- plant
    end
    v1["accd v1<br/>name_attach accd_&lt;pid&gt;<br/>ACTIVE / STANDBY"]
    v2["accd v2<br/>name_attach accd_&lt;pid&gt;<br/>SHADOW / ACTIVE"]
    swapd["swapd<br/>SCHED_FIFO 45"]
    tick -- "MsgSendPulse TICK(cycle)<br/>prio 50 oldest gen / 49 newer" --> v1
    tick -- "MsgSendPulse TICK(cycle)" --> v2
    v1 -- "devctl GETFRAME, write(brake_cmd)" --> rm
    v2 -- "devctl GETFRAME, write(brake_cmd)" --> rm
    v2 -- "name_open + MsgSend SNAPSHOT" --> v1
    swapd -- "posix_spawn" --> v2
    swapd -- "devctl HANDOFF / RETIRE / STATUS" --> rm
    tick -- "MsgSendPulse FAULT" --> swapd
    swapd -- "MsgSend ACCD_EXIT" --> v1
```

- **Ownership** is a generation token. `DCMD_BRAKE_REGISTER` hands out a new token per controller, and the actuator binds it to
  the registering process id (`ctp->info.pid`), so a token cannot be used by anyone else. A `write()` with an unknown or stale
  token fails with `EPERM`.
- **The cycle** is defined by the actuator. Cycle k is released when the tick thread publishes frame k and pulses the
  controllers. A command for cycle k is accepted until the release of k+1, which is when the actuator actuates (implicit deadline
  = 1 period). A command that arrives later fails with `ETIMEDOUT` and is counted as late. Latency is measured with
  `ClockCycles()` from the release to the arrival of the `io_write`.
- **Roles**: ACTIVE (its token is the owner), SHADOW (registered, not yet owner), STANDBY (the previous owner after a handoff).
  Every controller computes every cycle. Followers' commands are compared with the owner's and serve as the fallback.
- **Release priority**: the pulse priority is the priority a QNX thread runs at while it handles that pulse. The actuator releases
  the oldest generation at 50 and any newer one at 49.
- **Deadline monitor** (inside the tick thread): per cycle it records the source of the command (A = owner, F = fallback from a
  follower, M = missed), the owner's and followers' latency, the divergence, the vehicle state and the release jitter. On SIGINT
  it writes the CSV, the swap phase markers (`.marks`) and a SUMMARY line.

## Live update: sequence

```mermaid
sequenceDiagram
    autonumber
    participant S as swapd
    participant A as actuator (/dev/brake)<br/>tick thread
    participant O as accd v1 (owner)
    participant N as accd v2 (new)

    Note over A,O: every 1 ms: A publishes frame k, pulses O (prio 50), O: devctl GETFRAME(k) -> compute -> write(cmd k, token 1)
    S->>A: devctl STATUS (owner token 1, pid of v1)
    S->>N: posix_spawn(accd-v2 --join accd_<v1 pid>)
    N->>A: devctl REGISTER(chid) -> token 2, role SHADOW
    A-->>N: from now on: pulse TICK(k) at prio 49
    N->>O: name_open("accd_<pid>") + MsgSend(SNAPSHOT)
    Note over O: handled in O's receive loop, between two cycles
    O-->>N: MsgReply(state schema 1, last_cycle L)
    Note over N: migrate schema 1 -> 2, skip queued ticks <= L, replay missed frames from the ring
    loop SHADOW, N >= 300-500 cycles
        A->>O: TICK(k) ACTIVE
        A->>N: TICK(k) FOLLOW
        O->>A: write(cmd k, token 1)  [actuated]
        N->>A: write(cmd k, token 2)  [compared: |a2 - a1|]
        S->>A: devctl STATUS (every 10 ms): follow_cycles, div_over, follow_missing
    end
    S->>A: devctl HANDOFF(token 2) -> at_cycle k+1
    Note over A: at the boundary k/k+1: owner = 2, v1 -> STANDBY
    loop PROBATION, 500-1500 cycles
        A->>N: TICK(k) ACTIVE
        A->>O: TICK(k) FOLLOW (prio 50)
        N->>A: write(cmd k, token 2)  [actuated]
        O->>A: write(cmd k, token 1)  [hot standby, compared]
    end
    alt no fault
        S->>A: devctl RETIRE(token 1)
        S->>O: MsgSend(ACCD_EXIT)
        Note over N: v2 is the only controller (released at prio 50 again)
    else fault: v2's command missing / late / NaN / out of envelope, v2 died, or divergence
        A->>A: same cycle: actuate v1's command (F), count fallback, not miss
        A-)S: MsgSendPulse(PC_FAULT, code)
        S->>A: devctl HANDOFF(token 1)  (owner = v1 at the next boundary)
        S->>A: devctl RETIRE(token 2)
        S->>N: kill(SIGKILL)
    end
```

## Naive restart (the comparison)

```mermaid
sequenceDiagram
    participant S as swapd naive
    participant A as actuator
    participant O as accd v1
    participant N as accd v2
    S->>O: SIGTERM
    O--xA: process exits -> io_close_ocb: owner = none
    Note over A: cycles with no valid command: MISSED (actuator holds the last command)
    S->>N: posix_spawn(accd-v2 --claim)
    N->>A: devctl REGISTER(claim) -> owner at the next boundary
    Note over N: cold state: integrator 0, filters re-initialised, jerk limiter starts from a_prev = 0
```

## Why these design choices

- **Compute everything twice instead of swapping state at one instant.** A one-shot state transfer at the handoff would need the
  new version to be correct the first time it runs. Shadowing gives hundreds of cycles of evidence first. A hot standby that
  never stopped computing makes the rollback an ownership change, not a restart.
- **The actuator decides, per cycle.** The fallback to the standby's command happens inside the cycle that would otherwise
  be missed. It does not wait for swapd, which runs at lower priority and only changes ownership. That is why rollback costs 0
  missed cycles even though swapd reacts 1-2 cycles later.
- **Handoff at a boundary in the tick thread.** `DCMD_BRAKE_HANDOFF` only sets `pending_tok`. The tick thread applies it after it
  closes cycle k and before it releases k+1, under the same mutex as `io_write`. No cycle has two owners or none.
- **A snapshot served from the receive loop.** The old controller handles pulses and messages on one channel with one
  thread, so a `MsgReceive` of the snapshot request can only happen between two cycles. The state is consistent without a
  lock.
- **Release priorities 50/49.** On 2 CPUs, a runaway new version at the same priority as its standby could delay the standby's
  command, which is the command the fallback needs. One priority lower costs the new version a few µs while the standby computes.
- **Nothing on the 1 kHz path touches the disk.** `target/dlog.h`; see README, "What the first run taught us".

## Files

| file | functions to look at |
|---|---|
| `target/actuator.c` | `cycle_boundary()` (close, fallback, divergence, handoff, release), `io_write()` (token check, timestamps, envelope), `io_devctl()` (REGISTER/HANDOFF/RETIRE/STATUS), `io_close_ocb()` (owner death → promote standby), `tick_main()` (`timer_create` + `TimerSettime`) |
| `target/accd.c` | `main()` (`name_attach`, REGISTER, `name_open` + `MsgSend` snapshot, `MsgReceive` + `TimerTimeout` loop), `on_tick()` (catch-up replay, compute, write), `import_state()` (schema migration), the `ACCD_BUGGY` block |
| `target/swapd.c` | `do_update()` (the five phases), `do_naive()`, `spawn_ctl()` (`posix_spawn`), `wait_pulse()` (`MsgReceivePulse` + `TimerTimeout`) |
| `target/ota_proto.h` | every message, devctl and pulse |
