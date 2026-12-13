# Zero-miss OTA demo video: script and how it was made

Output: `video/out/ota-swap-demo.mp4` (1920x1080, H.264 + AAC, **2:36**). Captions are burned in; the same text is in `video/out/ota-swap-demo.srt`, which can be uploaded to YouTube as a caption track.

Everything in a terminal is real: output recorded in the QNX 8.0 guest (QEMU/KVM, 2 vCPUs) over ssh on Dec 13, 2026, with background load running. The charts come from the measured run `results/run2`. The only generated frames are the title, problem, how-it-works and closing cards.

There is no music. The narration is synthetic (piper TTS, voice `en_US-joe-medium`, released CC0). The video contains no third-party logos or trademarks beyond naming QNX.

## Shot list and narration

### title

*Visual:* card `title`

> (no narration)

### problem

*Visual:* card `problem` (the usual way vs zero-miss hot swap)

> Cars get software updates over the air. But the controller behind the brakes runs a thousand times a second, and the usual way to update it is to stop it and start the new version. That misses cycles and throws away the controller's state. This project updates it while it drives, without missing one.

### start

*Visual:* cast `qnx_start`

> This is QNX 8.0. The actuator owns /dev/brake, a resource manager that simulates a car with adaptive cruise control, following another car. Its tick thread, at priority sixty-three, releases the controller every millisecond. Background load runs at priority ten. swapd starts controller v1.

### update

*Visual:* cast `qnx_update`

> Now the update. swapd spawns v2. It registers as a shadow, asks v1 for its state with MsgSend, and migrates it. For five hundred cycles both compute, and the actuator compares them every cycle. Then the owner token moves between two cycles, and v1 stays warm as a hot standby. Zero missed cycles.

### rollback

*Visual:* cast `qnx_rollback`

> A faulty update. v3 passes the shadow check, but a latent bug makes it overrun once it is in charge. The actuator uses the standby's command for those cycles, and swapd hands the token back two cycles later. Still zero missed.

### naive

*Visual:* cast `qnx_naive`

> For comparison, the usual way: stop and restart. Even on QNX, where that takes nine milliseconds, cycles are missed, and the new process starts cold. Every handoff also went to the QNX system log.

### how

*Visual:* card `how` (the five phases and three rules)

> How it works: only the token holder's commands actuate, and the switch happens between two cycles. A newer version always runs one priority below the proven one, so a runaway update cannot starve its own fallback. And nothing on the real-time path touches the disk. Our first run found exactly that bug.

### results

*Visual:* cards with `docs/img/headline.png`, `latency_swap.png`, `braking.png`

> The measured run, all under load: 101 live updates, zero missed cycles, and the worst command latency was a hundred microseconds against a one millisecond deadline. Eleven faulty updates, all rolled back, zero missed. Naive restarts missed thirty-one cycles in eleven updates. And when the lead car brakes hard, the cold restart dropped the brake command to zero. The hot swap kept it.

### close

*Visual:* card `close`

> Plain C on QNX 8.0: resource managers, message passing, pulses and SCHED_FIFO. Measured in a QEMU guest on a busy shared host, not in a car. Zero-miss OTA, built for the QNX Global Hackathon. Thanks for watching.

## Producing the cut

The QNX VM is this repo's own container: `docker/run-qemu.sh` starts `ota-qemu` with ssh on port 2227, using the image from `image-cfg/make-image.sh`. Run `docker rm -f ota-qemu` afterwards.

```sh
HEADLESS=1 QNX_CPUSET=1-2 QNX_SMP=2 QNX_CPU_PM=0 QNX_RT_PRIO=10 docker/run-qemu.sh image/output
# 1. start the actuator and the load detached (an ssh -tt session would take them down)
video/tools/setup_take.sh
# 2. the four QNX takes, in order (they continue from each other)
P='ssh -tt -q -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR -p 2227 root@127.0.0.1'
for s in start update rollback naive; do
  uv run video/tools/termcast.py video/tools/scene_qnx_$s.json video/footage/qnx_$s.cast --cols 132 --rows 30 --prompt 'qnx# ' --exec-prefix "$P"
done
docker rm -f ota-qemu
# 3. charts from the measured run
uv run scripts/analyze.py results/run2
# 4. cut: cards + casts rendered via pyte + piper narration + captions
uv run video/tools/make_video.py --piper /path/to/piper --voice video/work/voice/en_US-joe-medium.onnx --out video/out
```

The voice model is at https://huggingface.co/rhasspy/piper-voices, under `en/en_US/joe/medium`; its MODEL_CARD gives the licence as CC0. Without `--piper`, the build produces a silent cut with captions only. `termcast.py`, `render_cast.py` and the structure of `make_video.py` come from Carter's earlier entries' video tools.
