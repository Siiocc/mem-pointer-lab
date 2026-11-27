#!/usr/bin/env python3
"""
Generate publication-grade 300 DPI PNG + vector PDF figure comparing
mem_pointer_cli vs Cheat Engine 7.4 on live Godot 4.3-stable (5/5/3-repeat medians).
"""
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
    "legend.fontsize": 8.0,
    "legend.frameon": False,
    "pdf.fonttype": 42,
})

df_med = pd.read_csv(RESULTS / "bench_godot4_vs_ce.csv")
df_runs = pd.read_csv(RESULTS / "bench_godot4_vs_ce_runs.csv")

order = ["d5_0x800", "d5_0x1000", "d6_0x800"]
labels = [
    "Depth 5\n0x800\n(~84k chains)",
    "Depth 5\n0x1000\n(~3.1M chains)",
    "Depth 6\n0x800\n(~4.4M chains)",
]
df_med = df_med.set_index("config").loc[order].reset_index()

# Min/max error bars for end-to-end and CE scan times
ours_e2e_min, ours_e2e_max = [], []
ce_min, ce_max = [], []
for cfg in order:
    sub = df_runs[df_runs["config"] == cfg]
    med_o = float(df_med.loc[df_med["config"] == cfg, "ours_e2e_ms"].iloc[0])
    med_c = float(df_med.loc[df_med["config"] == cfg, "ce_scan_ms"].iloc[0])
    ours_e2e_min.append(max(0.0, med_o - float(sub["ours_e2e_ms"].min())))
    ours_e2e_max.append(max(0.0, float(sub["ours_e2e_ms"].max()) - med_o))
    ce_min.append(max(0.0, med_c - float(sub["ce_scan_ms"].min())))
    ce_max.append(max(0.0, float(sub["ce_scan_ms"].max()) - med_c))

fig, axes = plt.subplots(1, 3, figsize=(13.6, 4.1))
x = np.arange(len(order))
w = 0.34

# -----------------------------------------------------------------------------
# Panel (a): Time Breakdown (Ours Core Solve + Snap/Graph/I/O vs CE 7.4 Scan)
# -----------------------------------------------------------------------------
ax = axes[0]
solve_ms = df_med["ours_solve_ms"].to_numpy(dtype=float)
e2e_ms = df_med["ours_e2e_ms"].to_numpy(dtype=float)
overhead_ms = np.maximum(0.0, e2e_ms - solve_ms)
ce_ms = df_med["ce_scan_ms"].to_numpy(dtype=float)

ax.bar(x - w / 2, solve_ms, width=w, color=C["green"], label="Ours: MitM Solve")
ax.bar(x - w / 2, overhead_ms, bottom=solve_ms, width=w, color=C["sky"],
       label="Ours: Snap + CSR + Disk I/O")
ax.errorbar(x - w / 2, e2e_ms, yerr=[ours_e2e_min, ours_e2e_max],
            fmt="none", ecolor="#222222", elinewidth=1.0, capsize=3)

ax.bar(x + w / 2, ce_ms, width=w, color=C["orange"], label="Cheat Engine 7.4 (total scan)")
ax.errorbar(x + w / 2, ce_ms, yerr=[ce_min, ce_max],
            fmt="none", ecolor="#222222", elinewidth=1.0, capsize=3)

for i in range(len(order)):
    # Label ours e2e & solve
    e_lbl = f"{e2e_ms[i]/1000:.2f}s" if e2e_ms[i] >= 1000 else f"{e2e_ms[i]:.0f}ms"
    s_lbl = f"({solve_ms[i]:.0f}ms)"
    ax.annotate(f"{e_lbl}\n{s_lbl}", (x[i] - w / 2, e2e_ms[i] + ours_e2e_max[i]),
                ha="center", va="bottom", fontsize=7.6, xytext=(0, 3), textcoords="offset points")
    c_lbl = f"{ce_ms[i]/1000:.2f}s"
    ax.annotate(c_lbl, (x[i] + w / 2, ce_ms[i] + ce_max[i]),
                ha="center", va="bottom", fontsize=7.8, xytext=(0, 3), textcoords="offset points")

# Highlight 8.8x end-to-end speedup at d5_0x800
ax.annotate("8.8x faster\nend-to-end", xy=(0 - w / 2, 620), xytext=(0.12, 1380),
            arrowprops=dict(arrowstyle="->", color=C["red"], lw=1.2),
            fontsize=8.0, fontweight="bold", color=C["red"], ha="center")

ax.set_xticks(x, labels)
ax.set_ylabel("Median time (ms, 24 threads)")
ax.set_title("(a) Latency Decomposition\n(parentheses = core MitM solve)")
ax.set_ylim(0, 3650)
ax.legend(loc="upper left")

# -----------------------------------------------------------------------------
# Panel (b): Peak Memory Footprint (Working Set vs Commit/Pagefile)
# -----------------------------------------------------------------------------
ax = axes[1]
ours_ws = df_med["ours_peak_ws_mib"].to_numpy(dtype=float)
ours_pf = df_med["ours_peak_pf_mib"].to_numpy(dtype=float)
ce_ws = df_med["ce_peak_ws_mib"].to_numpy(dtype=float)
ce_pf = df_med["ce_peak_pf_mib"].to_numpy(dtype=float)

bw = 0.20
ax.bar(x - 1.5 * bw, ours_ws, width=bw, color=C["blue"], label="Ours Peak WS")
ax.bar(x - 0.5 * bw, ours_pf, width=bw, color=C["sky"], label="Ours Peak Commit")
ax.bar(x + 0.5 * bw, ce_ws, width=bw, color=C["orange"], label="CE 7.4 Peak WS")
ax.bar(x + 1.5 * bw, ce_pf, width=bw, color=C["red"], alpha=0.85, label="CE 7.4 Peak Commit")

for i in range(len(order)):
    ax.annotate(f"{ours_ws[i]:.0f}", (x[i] - 1.5 * bw, ours_ws[i]),
                ha="center", va="bottom", fontsize=7.0, xytext=(0, 2), textcoords="offset points")
    ax.annotate(f"{ce_ws[i]:.0f}", (x[i] + 0.5 * bw, ce_ws[i]),
                ha="center", va="bottom", fontsize=7.0, xytext=(0, 2), textcoords="offset points")
    ax.annotate(f"{ce_pf[i]:.0f}", (x[i] + 1.5 * bw, ce_pf[i]),
                ha="center", va="bottom", fontsize=7.0, xytext=(0, 2), textcoords="offset points")

ax.annotate("-58.4% commit\n-23.6% WS", xy=(0 - 0.5 * bw, 310), xytext=(0.05, 1180),
            arrowprops=dict(arrowstyle="->", color=C["green"], lw=1.2),
            fontsize=7.8, fontweight="bold", color=C["green"], ha="center")

ax.set_xticks(x, labels)
ax.set_ylabel("Peak memory (MiB)")
ax.set_title("(b) Memory Footprint\n(in-RAM vector vs CE streaming)")
ax.set_ylim(0, 2250)
ax.legend(loc="upper left", ncol=2, columnspacing=0.8)

# -----------------------------------------------------------------------------
# Panel (c): Core Solver Speedup & Disk Output Size (Raw vs Compressed)
# -----------------------------------------------------------------------------
ax = axes[2]
ours_file = df_med["ours_file_mib"].to_numpy(dtype=float)
ce_file = df_med["ce_file_mib"].to_numpy(dtype=float)
solve_sp = df_med["speedup_solve"].to_numpy(dtype=float)

b1 = ax.bar(x - w / 2, ours_file, width=w, color=C["purple"], label="Ours chains.bin (raw)")
b2 = ax.bar(x + w / 2, ce_file, width=w, color=C["grey"], label="CE 7.4 .PTR (compressed)")
for i in range(len(order)):
    ax.annotate(f"{ours_file[i]:.1f} MiB", (x[i] - w / 2, ours_file[i]),
                ha="center", va="bottom", fontsize=7.4, xytext=(0, 2), textcoords="offset points")
    ax.annotate(f"{ce_file[i]:.1f} MiB", (x[i] + w / 2, ce_file[i]),
                ha="center", va="bottom", fontsize=7.4, xytext=(0, 2), textcoords="offset points")

ax.set_xticks(x, labels)
ax.set_ylabel("Output file size (MiB)")
ax.set_ylim(0, 490)
ax.set_title("(c) Disk Footprint & Core Speedup\n(CE scan / Ours MitM solve)")

ax2 = ax.twinx()
ax2.plot(x, solve_sp, color=C["red"], marker="D", lw=2.0, markersize=6, label="Core solve speedup (×)")
offsets_y = [(10, -2), (0, 8), (-16, 9)]
for i, sp in enumerate(solve_sp):
    dx, dy = offsets_y[i]
    ha = "left" if dx > 0 else ("right" if dx < 0 else "center")
    ax2.annotate(f"{sp:.1f}×", (x[i], sp), ha=ha, va="bottom",
                 fontsize=8.4, fontweight="bold", color=C["red"],
                 xytext=(dx, dy), textcoords="offset points")
ax2.set_ylabel("Core solve speedup vs CE (×)", color=C["red"])
ax2.tick_params(axis="y", colors=C["red"])
ax2.set_ylim(0, 36)
ax2.grid(False)

h1, l1 = ax.get_legend_handles_labels()
h2, l2 = ax2.get_legend_handles_labels()
ax.legend(h1 + h2, l1 + l2, loc="upper center", bbox_to_anchor=(0.48, 1.0))

fig.tight_layout()
for ext in ("png", "pdf"):
    fig.savefig(FIGS / f"fig8_godot4_vs_ce.{ext}", bbox_inches="tight")
plt.close(fig)
print("Wrote", FIGS / "fig8_godot4_vs_ce.png")
