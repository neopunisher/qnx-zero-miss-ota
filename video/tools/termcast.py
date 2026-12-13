#!/usr/bin/env python3
"""termcast.py - record a scripted terminal demo as an asciinema v2 .cast file.

Standard library only, so it runs on gputy (Linux) and on the Mac.

A scenario is a JSON list of steps:
  {"run": "cmd"}               type the command at the prompt, run it in a pty, record output
  {"hidden": "cmd"}            run without showing it (setup/teardown), output discarded
  {"bg": "cmd"}                start a hidden background command (killed at the end)
  {"comment": "text"}          type a shell comment ("# text") at the prompt
  {"pause": 1.5}               hold the screen for N seconds (virtual time)
  {"wait_for": "path", "timeout": 60}   hidden: wait until a path exists
Optional per-run keys: "timeout" (s, default 120), "idle_cap" (s, compress output gaps longer than this).

usage: termcast.py SCENARIO.json OUT.cast [--cols 104] [--rows 30] [--prompt 'linux-standin $ '] [--cwd DIR]
       [--exec-prefix 'ssh -tt -p 2222 root@127.0.0.1']
--exec-prefix runs every run/hidden/bg command through that prefix (the command is passed as one quoted
argument), e.g. inside the QNX guest over ssh; the screen shows only the command itself after --prompt.
"""
from __future__ import annotations

import argparse
import json
import os
import pty
import select
import signal
import subprocess
import sys
import time
import fcntl
import struct
import termios
from pathlib import Path


class Cast:
    def __init__(self, cols: int, rows: int, title: str) -> None:
        self.t = 0.0
        self.events: list[list] = []
        self.header = {"version": 2, "width": cols, "height": rows, "timestamp": int(time.time()),
                       "title": title, "env": {"TERM": "xterm-256color", "SHELL": "/bin/bash"}}

    def out(self, text: str, dt: float = 0.0) -> None:
        self.t += dt
        self.events.append([round(self.t, 4), "o", text])

    def typed(self, text: str, cps: float = 28.0) -> None:
        for ch in text:
            self.out(ch, 1.0 / cps)

    def save(self, path: Path) -> None:
        with path.open("w") as f:
            f.write(json.dumps(self.header) + "\n")
            for e in self.events:
                f.write(json.dumps(e) + "\n")


def run_in_pty(cmd: str, cols: int, rows: int, cwd: str, timeout: float):
    """Run cmd under bash in a pty; yield (elapsed_s, text) chunks."""
    pid, fd = pty.fork()
    if pid == 0:
        os.chdir(cwd)
        os.environ["TERM"] = "xterm-256color"
        os.environ["COLUMNS"], os.environ["LINES"] = str(cols), str(rows)
        os.execvp("bash", ["bash", "-c", cmd])
    fcntl.ioctl(fd, termios.TIOCSWINSZ, struct.pack("HHHH", rows, cols, 0, 0))
    t0 = time.monotonic()
    try:
        while True:
            if time.monotonic() - t0 > timeout:
                os.kill(pid, signal.SIGINT)
                timeout = float("inf")
            r, _, _ = select.select([fd], [], [], 0.05)
            if r:
                try:
                    data = os.read(fd, 4096)
                except OSError:
                    break
                if not data:
                    break
                yield time.monotonic() - t0, data.decode("utf-8", "replace")
    finally:
        os.waitpid(pid, 0)
        os.close(fd)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("scenario")
    ap.add_argument("out")
    ap.add_argument("--cols", type=int, default=104)
    ap.add_argument("--rows", type=int, default=30)
    ap.add_argument("--prompt", default="linux-standin $ ")
    ap.add_argument("--cwd", default=os.getcwd())
    ap.add_argument("--title", default="Linux stand-in - not QNX")
    ap.add_argument("--exec-prefix", default="")
    a = ap.parse_args()
    import shlex

    def ex(cmd: str) -> str:
        return f"{a.exec_prefix} {shlex.quote(cmd)}" if a.exec_prefix else cmd

    steps = json.loads(Path(a.scenario).read_text())
    cast = Cast(a.cols, a.rows, a.title)
    prompt = f"\x1b[1;32m{a.prompt}\x1b[0m"
    bg: list[subprocess.Popen] = []
    try:
        cast.out(prompt, 0.3)
        for st in steps:
            if "hidden" in st:
                subprocess.run(["bash", "-c", ex(st["hidden"])], cwd=a.cwd, stdout=subprocess.DEVNULL,
                               stderr=subprocess.DEVNULL, timeout=st.get("timeout", 120))
            elif "bg" in st:
                bg.append(subprocess.Popen(["bash", "-c", "exec " + ex(st["bg"])], cwd=a.cwd,
                                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                                           start_new_session=True))
            elif "wait_for" in st:
                deadline = time.monotonic() + st.get("timeout", 60)
                while not os.path.exists(st["wait_for"]) and time.monotonic() < deadline:
                    time.sleep(0.2)
            elif "pause" in st:
                cast.t += float(st["pause"])
            elif "comment" in st:
                cast.out("\x1b[36m", 0)
                cast.typed("# " + st["comment"])
                cast.out("\x1b[0m", 0)
                cast.out("\r\n" + prompt, 0.4)
            elif "run" in st:
                cast.typed(st["run"])
                cast.out("\r\n", 0.35)
                cap = st.get("idle_cap", 2.5)
                base, last = cast.t, 0.0
                shift = 0.0
                for el, text in run_in_pty(ex(st["run"]), a.cols, a.rows, a.cwd, st.get("timeout", 120)):
                    gap = el - last
                    if gap > cap:
                        shift += gap - cap
                    last = el
                    cast.t = base + el - shift
                    cast.events.append([round(cast.t, 4), "o", text])
                cast.out(prompt, 0.3)
        cast.t += 1.5
        cast.out("", 0)
    finally:
        for p in bg:
            try:
                os.killpg(p.pid, signal.SIGINT)
                p.wait(timeout=10)
            except Exception:
                os.killpg(p.pid, signal.SIGKILL)
    cast.save(Path(a.out))
    print(f"wrote {a.out}: {cast.t:.1f}s, {len(cast.events)} events", file=sys.stderr)
    return 0


if __name__ == "__main__":
    sys.exit(main())
