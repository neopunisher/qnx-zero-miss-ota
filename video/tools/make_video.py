# /// script
# requires-python = ">=3.11"
# dependencies = ["pyte", "pillow"]
# ///
"""make_video.py - assemble the zero-miss OTA demo video from real QNX recordings, result charts, generated
cards and a synthetic narration track (adapted from the Jitterscope entry's pipeline).

usage: uv run video/tools/make_video.py --piper PIPER_BIN --voice en_US-joe-medium.onnx [--out video/out]

Inputs (see video/SCRIPT.md):
  video/footage/qnx_{start,update,rollback,naive}.cast   recorded in the QNX 8.0 guest over ssh (termcast.py)
  docs/img/{headline,latency_swap,braking,rollback}.png    results/run2 charts (scripts/analyze.py)
Outputs: OUT/ota-swap-demo.mp4 (1920x1080, H.264 + AAC), OUT/ota-swap-demo.srt, OUT/build/*.
Without --piper the video is built with captions only (silent).
"""
from __future__ import annotations

import argparse
import re
import subprocess
import wave
from pathlib import Path

from PIL import Image, ImageDraw, ImageFont

ROOT = Path(__file__).resolve().parents[2]
W, H, FPS = 1920, 1080, 30
BG, FG, DIM = (13, 17, 23), (230, 237, 243), (139, 148, 158)
BLUE, ORANGE, GREEN, RED, AQUA = (51, 140, 237), (231, 102, 36), (63, 185, 80), (248, 81, 73), (0, 168, 136)
DEJAVU = "/usr/share/fonts/truetype/dejavu/"
SUB_BAND = 130          # px kept free above the footer for burned-in captions
LEAD, TAIL = 0.4, 0.5   # silence before / after each section's narration (s)
NAME = "ota-swap-demo"


def font(size: int, bold: bool = False, mono: bool = False) -> ImageFont.FreeTypeFont:
    name = ("DejaVuSansMono" if mono else "DejaVuSans") + ("-Bold" if bold else "")
    return ImageFont.truetype(DEJAVU + name + ".ttf", size)


# Captions are what the viewer reads; "say" is what the TTS voice is given.
def say(text: str) -> str:
    for a, b in [("QNX", "Q N X"), ("/dev/brake", "dev brake"), ("swapd", "swap D"), ("MsgSend", "message send"),
                 ("slog2", "slog 2"), ("SCHED_FIFO", "sched FIFO"), ("1 kHz", "one kilohertz"), ("v1", "v one"),
                 ("v2", "v two"), ("v3", "v three"), ("OTA", "O T A"), ("CPU", "C P U"), ("µs", " microseconds"),
                 ("101", "a hundred and one"), ("QEMU", "Q emu"), ("ACC", "A C C")]:
        text = text.replace(a, b)
    return text


QNX_SUB = "Real output from the QNX 8.0 guest (QEMU/KVM, 2 vCPUs), recorded over ssh on Dec 13, 2026"
SECTIONS = [
    dict(id="title", visual=[("card", "title", 3.0)], text=""),
    dict(id="problem", visual=[("card", "problem", 0)],
         text="Cars get software updates over the air. But the controller behind the brakes runs a thousand times a "
              "second, and the usual way to update it is to stop it and start the new version. That misses cycles "
              "and throws away the controller's state. This project updates it while it drives, without missing one."),
    dict(id="start", visual=[("cast", "qnx_start", "QNX 8.0 GUEST · LIVE", "the installed system")],
         text="This is QNX 8.0. The actuator owns /dev/brake, a resource manager that simulates a car with adaptive "
              "cruise control, following another car. Its tick thread, at priority sixty-three, releases the "
              "controller every millisecond. Background load runs at priority ten. swapd starts controller v1."),
    dict(id="update", visual=[("cast", "qnx_update", "QNX 8.0 GUEST · LIVE", "a live update, v1 → v2")],
         text="Now the update. swapd spawns v2. It registers as a shadow, asks v1 for its state with MsgSend, and "
              "migrates it. For five hundred cycles both compute, and the actuator compares them every cycle. Then "
              "the owner token moves between two cycles, and v1 stays warm as a hot standby. Zero missed cycles."),
    dict(id="rollback", visual=[("cast", "qnx_rollback", "QNX 8.0 GUEST · LIVE", "a faulty update, v2 → v3")],
         text="A faulty update. v3 passes the shadow check, but a latent bug makes it overrun once it is in charge. "
              "The actuator uses the standby's command for those cycles, and swapd hands the token back two cycles "
              "later. Still zero missed."),
    dict(id="naive", visual=[("cast", "qnx_naive", "QNX 8.0 GUEST · LIVE", "for comparison: stop and restart")],
         text="For comparison, the usual way: stop and restart. Even on QNX, where that takes nine milliseconds, "
              "cycles are missed, and the new process starts cold. Every handoff also went to the QNX system log."),
    dict(id="how", visual=[("card", "how", 0)],
         text="How it works: only the token holder's commands actuate, and the switch happens between two cycles. "
              "A newer version always runs one priority below the proven one, so a runaway update cannot starve its "
              "own fallback. And nothing on the real-time path touches the disk. Our first run found exactly that bug."),
    dict(id="results", visual=[("card", "chart:headline", 0), ("card", "chart:latency_swap", 0),
                               ("card", "chart:braking", 0)],
         text="The measured run, all under load: 101 live updates, zero missed cycles, and the worst command latency "
              "was a hundred microseconds against a one millisecond deadline. Eleven faulty updates, all rolled back, "
              "zero missed. Naive restarts missed thirty-one cycles in eleven updates. And when the lead car brakes hard, the "
              "cold restart dropped the brake command to zero. The hot swap kept it."),
    dict(id="close", visual=[("card", "close", 0)],
         text="Plain C on QNX 8.0: resource managers, message passing, pulses and SCHED_FIFO. Measured in a QEMU "
              "guest on a busy shared host, not in a car. Zero-miss OTA, built for the QNX Global Hackathon. "
              "Thanks for watching."),
]


# ---------- cards ----------------------------------------------------------

def canvas(title: str | None = None) -> tuple[Image.Image, ImageDraw.ImageDraw]:
    img = Image.new("RGB", (W, H), BG)
    d = ImageDraw.Draw(img)
    if title:
        d.text((96, 80), title, font=font(54, True), fill=FG)
        d.line([(96, 158), (W - 96, 158)], fill=(48, 54, 61), width=2)
    return img, d


def wrap(text: str, f: ImageFont.FreeTypeFont, width: int) -> list[str]:
    out, cur = [], ""
    for w in text.split():
        t = (cur + " " + w).strip()
        if f.getlength(t) <= width:
            cur = t
        else:
            out.append(cur)
            cur = w
    return out + ([cur] if cur else [])


def card_title() -> Image.Image:
    img, d = canvas()
    f = font(140, True)
    w1 = f.getlength("ZERO-MISS ")
    x0 = (W - f.getlength("ZERO-MISS OTA")) // 2
    d.text((x0, 330), "ZERO-MISS ", font=f, fill=FG)
    d.text((x0 + w1, 330), "OTA", font=f, fill=GREEN)
    d.text((W // 2, 590), "live-update a 1 kHz brake controller without missing a cycle", font=font(52), fill=FG,
           anchor="mm")
    d.text((W // 2, 690), "shadow run · atomic handoff · hot standby · automatic rollback, on QNX 8.0",
           font=font(34), fill=DIM, anchor="mm")
    d.text((W // 2, 950), "QNX Global Hackathon 2026 · Automotive & Mobility", font=font(28), fill=DIM, anchor="mm")
    return img


def card_problem() -> Image.Image:
    img, d = canvas("Updating a controller that never stops")
    fb, f = font(40, True), font(32)
    x1, x2, top = 96, W // 2 + 30, 220
    cw = W // 2 - 126
    for x, col, head, items in [
        (x1, RED, "The usual way: stop, then start", ["the old process exits", "the new one loads, opens the device",
                                                     "→ cycles with no command", "→ integrator, filters, mode: reset"]),
        (x2, GREEN, "Zero-miss hot swap", ["the new version shadows the old one", "state handed over by message",
                                           "→ ownership moves between two cycles", "→ old one stays warm: instant rollback"])]:
        d.rounded_rectangle([x, top, x + cw, top + 420], radius=18, outline=col, width=5)
        d.text((x + 36, top + 34), head, font=fb, fill=col)
        for k, it in enumerate(items):
            d.text((x + 36, top + 130 + k * 66), it, font=f, fill=FG)
    d.text((96, 720), "The plant: a car with adaptive cruise control following a lead car that brakes hard every 30 s.",
           font=font(30), fill=DIM)
    d.text((96, 770), "1 kHz control loop, one command per cycle to /dev/brake, deadline = the next cycle (1 ms).",
           font=font(30), fill=DIM)
    return img


def card_how() -> Image.Image:
    img, d = canvas("The swap protocol (swapd + actuator + accd)")
    steps = [(BLUE, "SPAWN", ["posix_spawn(v2)", "register: SHADOW", "name_open(v1)", "MsgSend → snapshot"]),
             (AQUA, "SHADOW", ["both compute", "actuator compares", "every cycle", "≤ 0.30 m/s² apart"]),
             (ORANGE, "HANDOFF", ["DCMD_BRAKE_HANDOFF", "token switched", "between 2 cycles", "v1 → HOT STANDBY"]),
             (GREEN, "PROBATION", ["miss / NaN / crash?", "→ standby's command", "   same cycle", "→ ROLLBACK"]),
             (DIM, "COMMIT", ["RETIRE v1", "ACCD_EXIT", "v2 alone at", "priority 50"])]
    n = len(steps)
    gap = 26
    cw = (W - 2 * 96 - (n - 1) * gap) // n
    x = 96
    fb, f = font(34, True), font(25)
    for col, head, items in steps:
        d.rounded_rectangle([x, 200, x + cw, 560], radius=16, outline=col, width=5)
        d.text((x + 24, 226), head, font=fb, fill=col)
        for k, it in enumerate(items):
            d.text((x + 24, 300 + k * 58), it, font=f, fill=FG)
        x += cw + gap
    rules = ["Only commands with the owner's generation token actuate; others are compared, then dropped.",
             "A newer generation is released one priority below the proven one (49 vs 50): a runaway update",
             "  can never take the CPU from its own fallback.",
             "Nothing on the real-time path touches the disk: logging goes through a priority-8 thread."]
    for k, ln in enumerate(rules):
        d.text((96, 610 + k * 50), ln, font=font(30), fill=FG if not ln.startswith("  ") else FG)
    for k, ln in enumerate(["QNX: resmgr_attach · iofunc · timer_create(SIGEV_PULSE) · MsgSendPulse · name_attach/name_open",
                            "     MsgSend/MsgReceive/MsgReply · TimerTimeout · ClockCycles · slog2 · posix_spawn · mkqnximage"]):
        d.text((96, 830 + k * 40), ln, font=font(24, mono=True), fill=DIM)
    return img


def card_chart(name: str) -> Image.Image:
    titles = {"headline": "Measured: missed cycles per update",
              "latency_swap": "Measured: latency around 101 live swaps",
              "braking": "Measured: an update during hard braking"}
    img, d = canvas(titles[name])
    ch = Image.open(ROOT / f"docs/img/{name}.png").convert("RGB")
    avail_h = H - 190 - SUB_BAND - 30
    s = min((W - 160) / ch.width, avail_h / ch.height)
    ch = ch.resize((int(ch.width * s), int(ch.height * s)), Image.LANCZOS)
    img.paste(ch, ((W - ch.width) // 2, 180))
    return img


def card_close() -> Image.Image:
    img, d = canvas()
    lines = [("ZERO-MISS OTA", font(80, True), GREEN),
             ("swapd update /system/ota/accd-v2", font(36, mono=True), FG),
             ("101 live updates: 0 missed cycles · 11 faulty updates rolled back: 0 missed · naive restarts: 31 missed",
              font(32), FG),
             ("Measured in a QNX 8.0 guest under QEMU/KVM on a busy shared Linux host, not on vehicle hardware.",
              font(30), DIM),
             ("Open source (MIT): code, image scripts, raw per-cycle results. Link in the description.", font(30), DIM),
             ("Built for the QNX Global Hackathon 2026", font(32), FG)]
    y = 240
    for text, f, col in lines:
        for ln in wrap(text, f, W - 260):
            d.text((W // 2, y), ln, font=f, fill=col, anchor="mm")
            y += 66
        y += 30
    return img


CARDS = {"title": card_title, "problem": card_problem, "how": card_how, "close": card_close}


def make_card(key: str) -> Image.Image:
    if key.startswith("chart:"):
        return card_chart(key.split(":", 1)[1])
    return CARDS[key]()


# ---------- media helpers ---------------------------------------------------

def run(cmd: list[str]) -> None:
    subprocess.run(cmd, check=True)


def duration(path: Path) -> float:
    out = subprocess.run(["ffprobe", "-v", "error", "-show_entries", "format=duration", "-of", "csv=p=0", str(path)],
                         check=True, capture_output=True, text=True).stdout
    return float(out.strip())


def tts(piper: str, voice: str, text: str, out: Path) -> float:
    if not out.exists():
        subprocess.run([piper, "-m", voice, "--length-scale", "0.9", "-f", str(out)], input=say(text), text=True, check=True,
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    return duration(out)


def still(png: Path, secs: float, out: Path) -> None:
    run(["ffmpeg", "-y", "-loglevel", "error", "-loop", "1", "-framerate", str(FPS), "-i", str(png), "-t", f"{secs:.3f}",
         "-c:v", "libx264", "-preset", "medium", "-crf", "18", "-pix_fmt", "yuv420p", "-r", str(FPS), str(out)])


def fit(clip: Path, secs: float, out: Path) -> None:
    """Freeze the last frame so the clip lasts `secs`."""
    extra = max(0.0, secs - duration(clip))
    run(["ffmpeg", "-y", "-loglevel", "error", "-i", str(clip), "-vf", f"tpad=stop_mode=clone:stop_duration={extra:.3f}",
         "-t", f"{secs:.3f}", "-c:v", "libx264", "-preset", "medium", "-crf", "18", "-pix_fmt", "yuv420p",
         "-r", str(FPS), str(out)])


def chunks(text: str) -> list[str]:
    """Caption chunks of at most ~2 lines."""
    out = []
    for sent in re.split(r"(?<=[.:;?!])\s+", text):
        while len(sent) > 110:
            cut = max(sent.rfind(", ", 0, 100), sent.rfind(" ", 0, 90))
            out.append(sent[:cut + 1].strip())
            sent = sent[cut + 1:].strip()
        if sent:
            out.append(sent)
    return out


def ts(t: float) -> str:
    ms = int(round(t * 1000))
    return f"{ms // 3600000:02d}:{ms // 60000 % 60:02d}:{ms // 1000 % 60:02d},{ms % 1000:03d}"


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--piper", default="")
    ap.add_argument("--voice", default="")
    ap.add_argument("--out", default=str(ROOT / "video/out"))
    a = ap.parse_args()
    out = Path(a.out)
    b = out / "build"
    b.mkdir(parents=True, exist_ok=True)
    rate = 22050
    audio = bytearray()
    srt, n_sub, t = [], 0, 0.0
    parts: list[Path] = []
    for sec in SECTIONS:
        narr = 0.0
        wav = b / f"{sec['id']}.wav"
        if sec["text"] and a.piper:
            narr = tts(a.piper, a.voice, sec["text"], wav)
        elif sec["text"]:
            narr = len(sec["text"].split()) / 2.6   # ~156 words/min reading pace for captions
        # visuals: render casts first to learn their length
        vis = []
        for v in sec["visual"]:
            if v[0] == "cast":
                mp4 = b / f"{v[1]}.mp4"
                if not mp4.exists():
                    run(["uv", "run", "-q", str(ROOT / "video/tools/render_cast.py"),
                         str(ROOT / f"video/footage/{v[1]}.cast"), str(mp4), "--qnx", "--banner", v[2],
                         "--banner-sub", v[3], "--subtitle-band", str(SUB_BAND), "--caption", QNX_SUB])
                vis.append(("clip", mp4, duration(mp4)))
            elif v[0] == "webm":
                mp4 = b / f"{v[1]}.mp4"
                if not mp4.exists():
                    run(["ffmpeg", "-y", "-loglevel", "error", "-ss", str(v[2]), "-i", str(ROOT / f"video/footage/{v[1]}.webm"),
                         "-vf", f"scale={W}:{H},fps={FPS}", "-c:v", "libx264", "-preset", "medium", "-crf", "18",
                         "-pix_fmt", "yuv420p", str(mp4)])
                vis.append(("clip", mp4, duration(mp4)))
            else:
                png = b / f"{v[1].replace(':', '_')}.png"
                make_card(v[1]).save(png)
                vis.append(("png", png, v[2]))
        fixed = sum(x[2] for x in vis if x[0] == "clip")
        total = max(LEAD + narr + TAIL, fixed + 1.5 * sum(1 for x in vis if x[0] == "png"),
                    max([x[2] for x in vis if x[0] == "png"] + [0]))
        free = total - fixed
        n_png = sum(1 for x in vis if x[0] == "png")
        for i, (kind, path, ln) in enumerate(vis):
            seg = b / f"{sec['id']}_{i}.mp4"
            if kind == "png":
                still(path, ln if ln and n_png == 1 and not sec["text"] else free / n_png, seg)
            else:
                last = i == len(vis) - 1
                fit(path, ln + (free if last and n_png == 0 else 0.0), seg)
            parts.append(seg)
        # narration audio, placed at t + LEAD
        start = int(round((t + LEAD) * rate)) * 2
        if a.piper and sec["text"]:
            with wave.open(str(wav)) as w:
                assert w.getframerate() == rate and w.getsampwidth() == 2 and w.getnchannels() == 1
                pcm = w.readframes(w.getnframes())
            end = start + len(pcm)
            if len(audio) < end:
                audio.extend(b"\0" * (end - len(audio)))
            audio[start:end] = pcm
        # captions spread over the narration by length
        if sec["text"]:
            cs = chunks(sec["text"])
            tot = sum(len(c) for c in cs)
            c0 = t + LEAD
            for c in cs:
                d = narr * len(c) / tot
                n_sub += 1
                srt.append(f"{n_sub}\n{ts(c0)} --> {ts(c0 + d - 0.05)}\n{c}\n")
                c0 += d
        t += total
    target = int(round(t * rate)) * 2
    audio.extend(b"\0" * max(0, target - len(audio)))
    with wave.open(str(b / "narration.wav"), "wb") as w:
        w.setnchannels(1); w.setsampwidth(2); w.setframerate(rate); w.writeframes(bytes(audio[:target]))
    (b / "parts.txt").write_text("".join(f"file '{p.name}'\n" for p in parts))
    run(["ffmpeg", "-y", "-loglevel", "error", "-f", "concat", "-safe", "0", "-i", str(b / "parts.txt"), "-c", "copy",
         str(b / "silent.mp4")])
    srt_path = out / f"{NAME}.srt"
    srt_path.write_text("\n".join(srt))
    style = ("FontName=DejaVu Sans,FontSize=13,PrimaryColour=&H00FFFFFF,OutlineColour=&H80000000,"
             "BackColour=&H99000000,BorderStyle=4,Outline=0,Shadow=0,MarginV=14,MarginL=60,MarginR=60")
    final = out / f"{NAME}.mp4"
    aud = ["-i", str(b / "narration.wav")] if a.piper else []
    acodec = ["-c:a", "aac", "-b:a", "160k", "-shortest"] if a.piper else ["-an"]
    run(["ffmpeg", "-y", "-loglevel", "error", "-i", str(b / "silent.mp4"), *aud,
         "-vf", f"subtitles={srt_path}:force_style='{style}'", "-c:v", "libx264", "-preset", "medium", "-crf", "18",
         "-pix_fmt", "yuv420p", *acodec, "-movflags", "+faststart", str(final)])
    print(f"{final}: {duration(final):.1f} s, {n_sub} captions")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
