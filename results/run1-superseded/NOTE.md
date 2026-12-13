# run1 (superseded)

The first full run, kept because it found two problems that are fixed in `results/run2`:

1. **Logging on the real-time path.** 4 of 51 swaps in `B` missed exactly the handoff cycle. The tick thread wrote the handoff
   log line with `printf` + `fflush` to the QNX6 data partition while it held the state mutex. Fixed by `target/dlog.h`.
2. **A runaway update starving its standby.** In `C`, rollbacks could miss a cycle while the overrunning v3 and the standby
   ran at the same priority. Fixed by releasing a newer generation one priority below the oldest (50/49).

It was also disturbed by the host: `host.txt` shows another hackathon VM (`pi5s-qemu`) pinned to the same host cores 1-2 at the
start of the run. The releases in `B`/`C` that were 1-12 ms late (`wake_us`, `skipped_periods`) come from that.
At that time QEMU's own threads were not yet host SCHED_FIFO.

The binaries for this run were built from the commit "ota-swap: actuator resmgr, accd v1/v2/v3bad, swapd live update, QEMU
image + demo scripts".
