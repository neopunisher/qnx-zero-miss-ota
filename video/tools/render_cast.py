# /// script
# requires-python = ">=3.11"
# dependencies = ["pyte", "pillow"]
# ///
"""render_cast.py - render an asciinema v2 .cast to a 1920x1080 MP4 with a banner burned into every frame
(copied from the first entry's video tools; --host added for Jitterscope's host-side recordings).

usage: uv run video/tools/render_cast.py IN.cast OUT.mp4 [--cols N] [--caption TEXT] [--fps 30]
       [--qnx --banner "QNX 8.0 GUEST" --banner-sub "..."]   (only for real QNX recordings)
Needs ffmpeg on PATH. Fonts: Menlo / Helvetica from macOS (/System/Library/Fonts).
"""
from __future__ import annotations

import argparse
import json
import subprocess
from pathlib import Path

import pyte
from PIL import Image, ImageDraw, ImageFont

W, H = 1920, 1080
BANNER_H = 96
FOOTER_H = 48
MARGIN = 48
BG = (13, 17, 23)
FG = (230, 237, 243)
PALETTE = {
    "default": FG, "black": (110, 118, 129), "red": (255, 123, 114), "green": (63, 185, 80),
    "yellow": (210, 153, 34), "blue": (88, 166, 255), "magenta": (188, 140, 255),
    "cyan": (57, 197, 207), "white": FG, "brightblack": (139, 148, 158),
}
MONO = "/System/Library/Fonts/Menlo.ttc"
SANS = "/System/Library/Fonts/HelveticaNeue.ttc"
DEJAVU = "/usr/share/fonts/truetype/dejavu/"


def font(kind: str, size: int, bold: bool = False) -> ImageFont.FreeTypeFont:
    """Menlo/Helvetica on macOS, DejaVu on Linux."""
    mac = MONO if kind == "mono" else SANS
    if Path(mac).exists():
        return ImageFont.truetype(mac, size, index=1 if bold else 0)
    name = ("DejaVuSansMono" if kind == "mono" else "DejaVuSans") + ("-Bold" if bold else "")
    return ImageFont.truetype(DEJAVU + name + ".ttf", size)
LABEL = "LINUX STAND-IN – NOT QNX"


def color(name: str) -> tuple[int, int, int]:
    if name in PALETTE:
        return PALETTE[name]
    if len(name) == 6:
        try:
            return tuple(int(name[i:i + 2], 16) for i in (0, 2, 4))  # type: ignore[return-value]
        except ValueError:
            pass
    return FG


def chrome(caption: str, label: str, sub: str, banner_rgb: tuple[int, int, int]) -> Image.Image:
    img = Image.new("RGB", (W, H), BG)
    d = ImageDraw.Draw(img)
    d.rectangle([0, 0, W, BANNER_H], fill=banner_rgb)
    big = font("sans", 46, bold=True)
    small = font("sans", 24)
    d.text((MARGIN, BANNER_H // 2), label, font=big, fill=(255, 255, 255), anchor="lm")
    d.text((W - MARGIN, BANNER_H // 2), sub, font=small, fill=(255, 236, 214), anchor="rm")
    d.rectangle([0, H - FOOTER_H, W, H], fill=(22, 27, 34))
    d.text((MARGIN, H - FOOTER_H // 2), caption, font=small, fill=(139, 148, 158), anchor="lm")
    return img


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("cast")
    ap.add_argument("out")
    ap.add_argument("--cols", type=int, default=0)
    ap.add_argument("--caption", default="Recorded Dec 10, 2026 on an Ubuntu x86_64 host (gputy). Not QNX.")
    ap.add_argument("--fps", type=int, default=30)
    ap.add_argument("--banner", default=LABEL, help="banner text (the stand-in label by default)")
    ap.add_argument("--banner-sub", default="same code, Linux back end · QNX footage pending SDP install")
    ap.add_argument("--subtitle-band", type=int, default=0,
                    help="keep this many px above the footer free of terminal text (for burned-in captions)")
    ap.add_argument("--host", action="store_true", help="green banner for host-side recordings (Jitterscope)")
    ap.add_argument("--qnx", action="store_true",
                    help="blue banner for real QNX recordings only; also set --banner and --banner-sub")
    a = ap.parse_args()
    if (a.qnx or a.host) and a.banner == LABEL:
        ap.error("--qnx/--host need their own --banner text")

    lines = Path(a.cast).read_text().splitlines()
    header = json.loads(lines[0])
    events = [json.loads(l) for l in lines[1:] if l.strip()]
    cols = a.cols or header["width"]

    avail_w = W - 2 * MARGIN
    size = 40
    while size > 8:
        f = font("mono", size)
        if f.getlength("M" * cols) <= avail_w:
            break
        size -= 1
    regular = font("mono", size)
    bold = font("mono", size, bold=True)
    cw = regular.getlength("M")
    lh = int(size * 1.32)
    top = BANNER_H + 24
    rows = (H - FOOTER_H - a.subtitle_band - 16 - top) // lh

    screen = pyte.Screen(cols, rows)
    stream = pyte.Stream(screen)
    base = chrome(a.caption, a.banner, a.banner_sub, (11, 92, 173) if a.qnx else (26, 110, 62) if a.host else (191, 90, 0))

    def draw() -> bytes:
        img = base.copy()
        d = ImageDraw.Draw(img)
        for y in range(rows):
            line = screen.buffer[y]
            x = 0
            while x < cols:
                ch = line[x]
                run = [ch.data]
                fg, b = ch.fg, ch.bold
                x2 = x + 1
                while x2 < cols and line[x2].fg == fg and line[x2].bold == b:
                    run.append(line[x2].data)
                    x2 += 1
                text = "".join(run).rstrip() if x2 >= cols else "".join(run)
                if text.strip():
                    d.text((MARGIN + x * cw, top + y * lh), text, font=bold if b else regular, fill=color(fg))
                x = x2
        cx, cy = screen.cursor.x, screen.cursor.y
        d.rectangle([MARGIN + cx * cw, top + cy * lh + 2, MARGIN + (cx + 1) * cw - 1, top + (cy + 1) * lh - 4],
                    fill=(139, 148, 158))
        return img.tobytes()

    total = events[-1][0] + 0.5
    nframes = int(total * a.fps)
    ff = subprocess.Popen(
        ["ffmpeg", "-y", "-loglevel", "error", "-f", "rawvideo", "-pix_fmt", "rgb24", "-s", f"{W}x{H}",
         "-r", str(a.fps), "-i", "-", "-c:v", "libx264", "-preset", "medium", "-crf", "18",
         "-pix_fmt", "yuv420p", "-movflags", "+faststart", a.out], stdin=subprocess.PIPE)
    assert ff.stdin
    ei = 0
    frame = draw()
    for n in range(nframes):
        t = n / a.fps
        changed = False
        while ei < len(events) and events[ei][0] <= t:
            if events[ei][1] == "o":
                stream.feed(events[ei][2])
                changed = True
            ei += 1
        if changed:
            frame = draw()
        ff.stdin.write(frame)
    ff.stdin.close()
    ff.wait()
    print(f"{a.out}: {nframes / a.fps:.1f}s, {cols}x{rows} @ {size}px")
    return ff.returncode


if __name__ == "__main__":
    raise SystemExit(main())
