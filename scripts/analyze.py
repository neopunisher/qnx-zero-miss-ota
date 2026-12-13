# /// script
# requires-python = ">=3.10"
# dependencies = ["matplotlib"]
# ///
"""analyze.py - turn a results/runN directory (from scripts/run-demo.sh) into
summary.md and the charts in docs/img/.

usage: uv run scripts/analyze.py results/run2 [--img docs/img]
"""
from __future__ import annotations

import argparse
import csv
import gzip
import re
from pathlib import Path

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt  # noqa: E402

# dark theme matching the video; categorical slots from the dataviz reference palette (dark mode)
BG, FG, DIM, GRID = "#0d1117", "#e6edf3", "#8b949e", "#30363d"
BLUE, ORANGE, AQUA, RED = "#338ced", "#e76624", "#00a888", "#f85149"
plt.rcParams.update({
    "figure.facecolor": BG, "axes.facecolor": BG, "savefig.facecolor": BG, "text.color": FG,
    "axes.labelcolor": FG, "axes.edgecolor": GRID, "xtick.color": DIM, "ytick.color": DIM,
    "axes.grid": True, "grid.color": GRID, "grid.linewidth": 0.6, "font.size": 13,
    "axes.spines.top": False, "axes.spines.right": False, "legend.frameon": False,
})


def load(run: Path, s: str):
    p = run / f"{s}.csv.gz"
    rows = list(csv.DictReader(gzip.open(p, "rt") if p.exists() else open(run / f"{s}.csv")))
    for r in rows:
        r["cycle"] = int(r["cycle"])
        for k in ("a_cmd", "lat_active_us", "lat_follow_us", "div", "gap_m", "v_mps", "a_act", "wake_us"):
            r[k] = float(r[k])
    marks = [(int(c), t) for c, t in (line.rstrip("\n").split(",", 1) for line in
                                       open(run / f"{s}.csv.marks").readlines()[1:])]
    return rows, marks


def results(run: Path, s: str):
    out = []
    for line in open(run / f"{s}.log"):
        if line.startswith("RESULT "):
            out.append(dict(kv.split("=", 1) for kv in line.split()[1:] if "=" in kv))
    return out


def summary_line(run: Path, s: str) -> dict:
    for line in open(run / f"{s}.log"):
        if "SUMMARY" in line:
            return dict(kv.split("=", 1) for kv in line.split() if "=" in kv)
    return {}


def q(a, p):
    a = sorted(a)
    return a[min(len(a) - 1, int(p * (len(a) - 1) + 0.5))] if a else float("nan")


def stats(rows):
    lat = [r["lat_active_us"] for r in rows if r["lat_active_us"] >= 0]
    wake = [r["wake_us"] for r in rows]
    src = {k: sum(1 for r in rows if r["src"] == k) for k in "AFM"}
    return dict(cycles=len(rows), **src, lat50=q(lat, .5), lat999=q(lat, .999), latmax=max(lat),
                wake999=q(wake, .999), wakemax=max(wake))


def handoffs(marks, prefix="update: handoff"):
    return [c for c, t in marks if t.startswith(prefix)]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("run", type=Path)
    ap.add_argument("--img", type=Path, default=Path("docs/img"))
    a = ap.parse_args()
    run, img = a.run, a.img
    img.mkdir(parents=True, exist_ok=True)
    data = {s: load(run, s) for s in "ABCD"}
    res = {s: results(run, s) for s in "BCD"}
    st = {s: stats(data[s][0]) for s in "ABCD"}
    summ = {s: summary_line(run, s) for s in "ABCD"}

    hot = [r for r in res["B"] if r["kind"] == "update"]
    rb = [r for r in res["C"] if r["kind"] == "update"]
    nv = [r for r in res["D"] if r["kind"] == "naive"]
    hot_missed = [int(r["missed_delta"]) for r in hot]
    rb_missed = [int(r["missed_delta"]) for r in rb]
    nv_missed = [int(r["missed_delta"]) for r in nv]

    # ---------------------------------------------------------------- 1. headline
    fig, ax = plt.subplots(figsize=(12, 4.6))
    labels = [f"naive stop + restart\n({len(nv)} updates)", f"live hot swap\n({len(hot)} updates)",
              f"faulty update, auto rollback\n({len(rb)} updates)"]
    means = [sum(nv_missed) / len(nv), sum(hot_missed) / len(hot), sum(rb_missed) / len(rb)]
    maxes = [max(nv_missed), max(hot_missed), max(rb_missed)]
    y = [2, 1, 0]
    ax.barh(y, means, color=[RED, BLUE, AQUA], height=0.55)
    for yi, m, mx, tot in zip(y, means, maxes, [sum(nv_missed), sum(hot_missed), sum(rb_missed)]):
        ax.text(m + 0.08, yi, f"{m:.1f} per update  (max {mx}, total {tot})", va="center", color=FG, fontsize=14)
    ax.set_yticks(y, labels)
    ax.set_xlim(0, max(means) * 2.2 + 0.5)
    ax.set_xlabel("missed 1 kHz control cycles per update (mean)")
    ax.set_title("Updating the ACC controller on QNX 8.0 while it drives: missed cycles", loc="left", fontsize=16)
    ax.grid(axis="y", visible=False)
    fig.tight_layout()
    fig.savefig(img / "headline.png", dpi=150)
    plt.close(fig)

    # ---------------------------------------------------------------- 2. latency around the handoff
    rowsB, marksB = data["B"]
    idxB = {r["cycle"]: r for r in rowsB}
    hs = handoffs(marksB)
    fig, ax = plt.subplots(figsize=(12, 5))
    win = range(-400, 701)
    env = []
    for h in hs:
        xs = [d for d in win if (h + d) in idxB]
        ys = [idxB[h + d]["lat_active_us"] for d in xs]
        ax.plot(xs, ys, color=BLUE, alpha=0.08, lw=1)
    for d in win:
        v = [idxB[h + d]["lat_active_us"] for h in hs if (h + d) in idxB]
        env.append(max(v) if v else float("nan"))
    ax.plot(list(win), env, color=BLUE, lw=2, label=f"worst of {len(hs)} swaps, per cycle")
    a999 = st["A"]["lat999"]
    ax.axhline(st["A"]["latmax"], color=DIM, ls="--", lw=1.2)
    top = max(150, max(e for e in env if e == e) * 1.35)
    ax.text(695, st["A"]["latmax"] + 2, f"baseline worst (60 s, no swap): {st['A']['latmax']:.0f} µs", color=DIM,
            fontsize=12, ha="right")
    ax.axvline(0, color=ORANGE, lw=1.5)
    ax.axvspan(-310, 0, color=AQUA, alpha=0.07)
    ax.text(-155, top * 0.93, "SHADOW: new version computes,\nold one actuates", color=AQUA, fontsize=12,
            ha="center", va="top")
    ax.axvspan(0, 500, color=ORANGE, alpha=0.05)
    ax.text(250, top * 0.93, "handoff → PROBATION: new one actuates,\nold one = hot standby", color=ORANGE,
            fontsize=12, ha="center", va="top")
    ax.set_xlabel("cycle relative to the handoff (1 cycle = 1 ms)")
    ax.set_ylabel("command latency after release (µs)")
    ax.set_title(f"Command latency around {len(hs)} live swaps; the deadline is 1000 µs", loc="left", fontsize=16)
    ax.legend(loc="upper right", bbox_to_anchor=(1, 0.78))
    ax.set_ylim(0, top)
    fig.tight_layout()
    fig.savefig(img / "latency_swap.png", dpi=150)
    plt.close(fig)

    # ---------------------------------------------------------------- 3. braking: hot vs naive
    # B's last swap and D's last restart were both timed into the lead car's hard braking
    hb = hs[-1]
    rowsD, marksD = data["D"]
    idxD = {r["cycle"]: r for r in rowsD}
    nb = [c for c, t in marksD if t.startswith("naive: stop")][-1]
    fig, ax = plt.subplots(figsize=(12, 5))
    win = range(-150, 451)
    for idx, c0, col, lab in [(idxB, hb, BLUE, "live hot swap v1 → v2"), (idxD, nb, RED, "naive stop + restart v1 → v2")]:
        xs = [d for d in win if (c0 + d) in idx]
        ax.plot(xs, [idx[c0 + d]["a_cmd"] for d in xs], color=col, lw=2, label=lab)
        miss = [d for d in xs if idx[c0 + d]["src"] == "M"]
        if miss:
            ax.scatter(miss, [idx[c0 + d]["a_cmd"] for d in miss], s=60, color=col, edgecolor=BG, zorder=5,
                       label=f"missed cycles ({len(miss)}): actuator holds last command")
    ax.axvline(0, color=DIM, lw=1)
    ax.set_xlabel("ms relative to the update (hot swap: token handoff; naive: old process stopped)")
    ax.set_ylabel("brake / throttle command (m/s²)")
    ax.set_title("Updating while the lead car brakes hard: cold restart loses the controller state",
                 loc="left", fontsize=16)
    ax.legend(loc="upper right")
    fig.tight_layout()
    fig.savefig(img / "braking.png", dpi=150)
    plt.close(fig)

    # ---------------------------------------------------------------- 4. one rollback (zoom on the fault)
    rowsC, marksC = data["C"]
    idxC = {r["cycle"]: r for r in rowsC}
    hc = handoffs(marksC)[0]
    fault = [c for c, t in marksC if "ROLLBACK" in t][0]
    fig, ax = plt.subplots(figsize=(12, 5))
    xs = [c for c in range(fault - 40, fault + 30) if c in idxC]
    na = lambda v: v if v >= 0 else float("nan")  # noqa: E731
    ax.plot([c - fault for c in xs], [na(idxC[c]["lat_active_us"]) for c in xs], color=BLUE, lw=2,
            marker="o", ms=4, label="owner's command (v3, then v1 again)")
    ax.plot([c - fault for c in xs], [na(idxC[c]["lat_follow_us"]) for c in xs], color=AQUA, lw=1.5,
            marker="o", ms=3, label="hot standby's command (v1, priority 50)")
    fb = [c for c in xs if idxC[c]["src"] == "F"]
    for c in fb:
        ax.axvspan(c - fault - 0.5, c - fault + 0.5, color=ORANGE, alpha=0.35)
    ax.text(fb[0] - fault - 1, 880, f"{len(fb)} cycles: v3's command missing (it overran 2.5 ms),\n"
            "the actuator used the standby's command for the same cycle", color=ORANGE, fontsize=12, va="top", ha="right")
    rbc = [c for c, t in marksC if t.startswith("owner=") and c >= fault][0]
    ax.axvline(rbc - fault - 0.5, color=AQUA, lw=1.5)
    ax.text(rbc - fault + 0.3, 560, "token back to v1 (rollback)", color=AQUA, fontsize=12)
    mm = [c for c in xs if idxC[c]["src"] == "M"]
    ax.set_ylim(0, 1050)
    ax.set_xlim(-40, 30)
    ax.axhline(1000, color=RED, lw=1)
    ax.text(29, 1010, "deadline", color=RED, fontsize=12, ha="right", va="bottom")
    ax.set_xlabel(f"cycle relative to the fault (v3 had owned the actuator for {fault - hc} cycles)")
    ax.set_ylabel("µs after release")
    ax.set_title(f"Faulty update v3: automatic rollback, {len(mm)} missed cycles", loc="left", fontsize=16)
    ax.legend(loc="center left", bbox_to_anchor=(0, 0.45))
    fig.tight_layout()
    fig.savefig(img / "rollback.png", dpi=150)
    plt.close(fig)

    # ---------------------------------------------------------------- summary.md
    host = (run / "host.txt").read_text() if (run / "host.txt").exists() else ""
    vms = sorted(set(re.findall(r"^\s+(\S+-qemu) cpuset=(\S+)", host, re.M)))
    rb_lat = [int(r["rollback_cycle"]) - int(r["fault_cycle"]) for r in rb]
    rb_fb = [int(r["fallback_delta"]) for r in rb]
    divs = [float(r["shadow_max_div"]) for r in hot if "shadow_max_div" in r]
    tot_ms = [float(r["total_ms"]) for r in hot if "total_ms" in r]
    L = []
    L.append(f"# Results: {run.name}\n")
    L.append("QNX 8.0.0 x86_64 guest, 2 vCPUs, QEMU/KVM in Docker (container `ota-qemu`, host cores 1-2), "
             "1 kHz actuator, controllers SCHED_FIFO 50/49, loadgen (2 threads, 50 % duty + file I/O) at "
             "SCHED_FIFO 10 in every scenario.\n")
    L.append("| scenario | cycles | updates | missed cycles | fallback cycles | cmd latency p50 / p99.9 / max (µs) | release jitter p99.9 / max (µs) |")
    L.append("|---|---:|---:|---:|---:|---:|---:|")
    names = {"A": "A baseline, v1 only, 60 s", "B": "B live hot swaps v1↔v2", "C": "C faulty v3 → rollback",
             "D": "D naive stop + restart"}
    nupd = {"A": 0, "B": len(hot), "C": len(rb), "D": len(nv)}
    for s in "ABCD":
        x = st[s]
        L.append(f"| {names[s]} | {x['cycles']:,} | {nupd[s]} | **{x['M']}** | {x['F']} | "
                 f"{x['lat50']:.0f} / {x['lat999']:.0f} / {x['latmax']:.0f} | {x['wake999']:.0f} / {x['wakemax']:.0f} |")
    L.append("")
    L.append("## Per update\n")
    L.append(f"- **Live hot swap (B):** {len(hot)} updates (v1→v2→v1…, the last one timed into the lead car's hard braking), "
             f"all committed. Missed cycles per update: **{max(hot_missed)} max, {sum(hot_missed)} total**; fallback cycles: "
             f"{sum(int(r['fallback_delta']) for r in hot)}. Shadow divergence max {max(divs):.3f} m/s² (tolerance 0.30). "
             f"Each update took {min(tot_ms):.0f}-{max(tot_ms):.0f} ms end to end (300 shadow + 500 probation cycles).")
    L.append(f"- **Faulty update (C):** {len(rb)} updates to v3 ({len(rb) - 1} with the overrun bug, 1 with the NaN bug), "
             f"all rolled back automatically, {rb_lat and min(rb_lat)}-{rb_lat and max(rb_lat)} cycles after the fault. "
             f"Missed cycles: **{sum(rb_missed)}**. {sum(rb_fb)} cycles were actuated from the hot standby's command "
             f"({min(rb_fb)}-{max(rb_fb)} per rollback).")
    L.append(f"- **Naive stop + restart (D):** {len(nv)} updates. Missed cycles per update: "
             f"**{min(nv_missed)}-{max(nv_missed)}, mean {sum(nv_missed) / len(nv):.1f}, total {sum(nv_missed)}**. "
             f"Every restart also lost the controller state (integrator, filters, jerk limiter): see braking.png.")
    L.append("")
    L.append("## Host during the run\n")
    L.append("Other QEMU guests running on the same host during this run (each a separate QNX hackathon entry): "
             + ", ".join(f"`{n}` (cores {c})" for n, c in vms if n != "ota-qemu") + ". "
             "The host load average was about 25-30 on 12 cores. The ota-qemu vCPU threads ran at host SCHED_FIFO 10 "
             "(QEMU's other threads at 11), see `docker/pin-vcpus.sh`. Raw host snapshots: `host.txt`.\n")
    L.append("Actuator SUMMARY lines:\n")
    L.append("```")
    for s in "ABCD":
        L.append(f"{s}: " + " ".join(f"{k}={v}" for k, v in summ[s].items()))
    L.append("```")
    (run / "summary.md").write_text("\n".join(L) + "\n")
    print("\n".join(L))


if __name__ == "__main__":
    main()
