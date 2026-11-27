#!/usr/bin/env python3
"""Generate publication-grade 300 DPI PNG + vector PDF figure for real Godot 4.3 3D engine validation."""
from pathlib import Path
import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
import numpy as np
import pandas as pd

ROOT = Path(r"D:\Documents\NC\mem-pointer-lab")
RESULTS = ROOT / "results"
FIGS = RESULTS / "figures"
FIGS.mkdir(parents=True, exist_ok=True)

C = {
    "blue": "#0072B2",
    "orange": "#E69F00",
    "green": "#009E73",
    "red": "#D55E00",
    "purple": "#CC79A7",
    "sky": "#56B4E9",
    "grey": "#7F7F7F",
}

plt.rcParams.update({
    "figure.dpi": 100,
    "savefig.dpi": 300,
    "font.size": 9.5,
    "axes.titlesize": 10.5,
    "axes.titleweight": "bold",
    "axes.labelsize": 9.5,
    "axes.spines.top": False,
    "axes.spines.right": False,
    "axes.grid": True,
    "grid.alpha": 0.25,
    "grid.linestyle": "--",
    "legend.fontsize": 8.5,
    "legend.frameon": False,
    "pdf.fonttype": 42,
})

df_kfwd = pd.read_csv(RESULTS / "bench_godot4_kfwd.csv")
df_depth = pd.read_csv(RESULTS / "bench_godot4_depth.csv")
df_e2e = pd.read_csv(RESULTS / "bench_godot4_e2e.csv")

fig, axes = plt.subplots(1, 3, figsize=(13.2, 3.8))

# Panel A: Pure Backward (k=0) vs Asymmetric MitM (k=1 / auto-fuse k=2) on real Godot 4.3
ax = axes[0]
d1 = df_kfwd[df_kfwd["threads"] == 1].reset_index(drop=True)
d24 = df_kfwd[df_kfwd["threads"] == 24].reset_index(drop=True)
x = np.arange(len(d1))
w = 0.36
b1 = ax.bar(x - w / 2, d1["solve_ms"], width=w, color=C["orange"], label="1 thread")
b2 = ax.bar(x + w / 2, d24["solve_ms"], width=w, color=C["blue"], label="24 threads")
ax.set_yscale("log")
ax.set_xticks(x, ["k=0\n(Pure Bwd)", "k=1\n(MitM)", "k=2\n(Fuse->k=1)"])
ax.set_ylabel("Solve time (ms, log scale)")
ax.set_title("(a) Asymmetric MitM on Godot 4.3\n(Depth 5, 0x1000, 2.30M chains)")
for bars, df_sub in [(b1, d1), (b2, d24)]:
    for bar, val in zip(bars, df_sub["solve_ms"]):
        lbl = f"{val/1000:.2f}s" if val >= 1000 else f"{val:.0f}ms"
        ax.annotate(lbl, (bar.get_x() + bar.get_width() / 2, val),
                    ha="center", va="bottom", fontsize=7.8, xytext=(0, 2), textcoords="offset points")
ax.annotate("22.0x\nspeedup", xy=(1 - w / 2, 226.2), xytext=(0.45, 1600),
            arrowprops=dict(arrowstyle="->", color=C["red"], lw=1.2),
            fontsize=8.2, fontweight="bold", color=C["red"], ha="center")
ax.set_ylim(50, 14000)
ax.legend(loc="upper right")

# Panel B: Depth & max_offset scaling on real Godot 4.3 (24T, k_eff=1)
ax = axes[1]
d800 = df_depth[df_depth["max_offset"] == "0x800"].reset_index(drop=True)
d1000 = df_depth[df_depth["max_offset"] == "0x1000"].reset_index(drop=True)
x = np.arange(len(d800))
b1 = ax.bar(x - w / 2, d800["solve_ms"], width=w, color=C["green"], label="max_offset = 0x800")
b2 = ax.bar(x + w / 2, d1000["solve_ms"], width=w, color=C["purple"], label="max_offset = 0x1000")
ax.set_xticks(x, [f"Depth {d}" for d in d800["depth"]])
ax.set_ylabel("MitM solve time (ms, 24T)")
ax.set_title("(b) Depth & Offset Scaling\n(Godot 4.3, 880k edges, 24.8k roots)")
for bars, df_sub in [(b1, d800), (b2, d1000)]:
    for bar, val, st in zip(bars, df_sub["solve_ms"], df_sub["status"]):
        suffix = "*" if st == "CAPPED" else ""
        ax.annotate(f"{val:.0f}ms{suffix}", (bar.get_x() + bar.get_width() / 2, val),
                    ha="center", va="bottom", fontsize=7.8, xytext=(0, 2), textcoords="offset points")
ax.set_ylim(0, 560)
ax.legend(loc="upper left")
ax.text(0.98, 0.04, "*capped at 5M chains", transform=ax.transAxes, ha="right", fontsize=7.5, color=C["grey"])

# Panel C: Cross-restart convergence on Godot 4.3 (3 independent ASLR processes)
ax = axes[2]
sessions = [1, 2, 3]
c1 = df_e2e[df_e2e["candidate_idx"] == 1].iloc[0]
c2 = df_e2e[df_e2e["candidate_idx"] == 2].iloc[0]
c3 = df_e2e[df_e2e["candidate_idx"] == 3].iloc[0]
y1 = [c1["chains_s1"], c1["chains_s2"], c1["chains_s3"]]
y2 = [c2["chains_s1"], c2["chains_s2"], c2["chains_s3"]]
y3 = [c3["chains_s1"], c3["chains_s2"], c3["chains_s3"]]

ax.plot(sessions, y1, marker="o", lw=2.2, color=C["blue"], label="global_transform.x (+0x424)")
ax.plot(sessions, y2, marker="s", lw=2.0, ls="--", color=C["green"], label="local_transform.x (+0x454)")
ax.plot(sessions, y3, marker="^", lw=1.6, ls=":", color=C["grey"], label="scene mirror copy (+0x6C)")
ax.set_yscale("log")
ax.set_xticks(sessions, ["Session 1\n(Initial pscan)", "Session 2\n(Restart #1)", "Session 3\n(Restart #2)"])
ax.set_ylabel("Surviving candidate chains (log)")
ax.set_title("(c) Cross-Restart Convergence\n(Godot 4.3, full Windows ASLR)")
for sx, sy in zip(sessions, y1):
    lbl = f"{sy/1e6:.2f}M" if sy >= 1e6 else str(int(sy))
    ax.annotate(lbl, (sx, sy), ha="center", va="bottom", fontsize=8.2, fontweight="bold",
                color=C["blue"], xytext=(0, 5), textcoords="offset points")
ax.set_ylim(0.4, 2e7)
ax.legend(loc="upper right", fontsize=7.8)

fig.tight_layout()
for ext in ("png", "pdf"):
    fig.savefig(FIGS / f"fig7_godot4_real_engine.{ext}", bbox_inches="tight")
plt.close(fig)
print("Wrote", FIGS / "fig7_godot4_real_engine.png")
