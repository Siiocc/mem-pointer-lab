#!/usr/bin/env python3
"""
plot_benchmarks.py — 读取 `mem_pointer_cli bench` 生成的 results/*.csv，输出论文出版级图表。

每张图同时导出 300 DPI PNG 与矢量 PDF：
  fig1_snapshot_threads   快照并发度：读取耗时 + 吞吐量
  fig2_scanner_simd       数值扫描：Scalar vs AVX2
  fig3_graph_build        建图：耗时（对数轴）与内存峰值
  fig4_solver_ablation    求解消融：depth 3/5/7 × Mode 0~3（对数轴，TIMEOUT 标注）
  fig5_kfwd_sensitivity   非对称划分：k_fwd 对正向/反向耗时与前沿规模的影响
  fig6_rescan_convergence 跨进程重启收敛曲线

用法：python scripts/plot_benchmarks.py [--results results] [--out results/figures]
依赖：pandas、matplotlib（见 scripts/requirements.txt）
"""
from __future__ import annotations

import argparse
from pathlib import Path

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt  # noqa: E402
import numpy as np  # noqa: E402
import pandas as pd  # noqa: E402
from matplotlib.ticker import FuncFormatter, LogLocator  # noqa: E402

# 色板：对色觉障碍友好的 Okabe-Ito 配色
C = {
    "blue": "#0072B2",
    "orange": "#E69F00",
    "green": "#009E73",
    "red": "#D55E00",
    "purple": "#CC79A7",
    "sky": "#56B4E9",
    "grey": "#7F7F7F",
    "yellow": "#F0E442",
}
MODE_COLORS = {
    "BaselineMapDFS": C["grey"],
    "CSRBwdOnly": C["sky"],
    "CSRBwdPruned": C["orange"],
    "AsymmetricMitM": C["green"],
    "AsymmetricMitM-mt": C["blue"],
}
MODE_LABELS = {
    "BaselineMapDFS": "Mode 0  std::map + DFS",
    "CSRBwdOnly": "Mode 1  CSR backward",
    "CSRBwdPruned": "Mode 2  CSR + pruning",
    "AsymmetricMitM": "Mode 3  Asymmetric MitM (1T)",
    "AsymmetricMitM-mt": "Mode 3  Asymmetric MitM (MT)",
}


def setup_style() -> None:
    plt.rcParams.update(
        {
            "figure.dpi": 100,
            "savefig.dpi": 300,
            "font.size": 9.5,
            "axes.titlesize": 11,
            "axes.titleweight": "bold",
            "axes.labelsize": 10,
            "axes.spines.top": False,
            "axes.spines.right": False,
            "axes.grid": True,
            "grid.alpha": 0.25,
            "grid.linestyle": "--",
            "legend.fontsize": 8.5,
            "legend.frameon": False,
            "pdf.fonttype": 42,  # 矢量 PDF 内嵌 TrueType，论文排版可选中文字
        }
    )


def save(fig: plt.Figure, out: Path, name: str) -> None:
    fig.tight_layout()
    for ext in ("png", "pdf"):
        fig.savefig(out / f"{name}.{ext}", bbox_inches="tight")
    plt.close(fig)
    print(f"  wrote {name}.png / .pdf")


def fmt_ms(v: float) -> str:
    if v >= 1000:
        return f"{v / 1000:.1f} s"
    if v >= 10:
        return f"{v:.0f} ms"
    if v >= 1:
        return f"{v:.1f} ms"
    return f"{v:.2f} ms"


def fmt_count(v: float) -> str:
    if v >= 1e6:
        return f"{v / 1e6:.2f}M"
    if v >= 1e3:
        return f"{v / 1e3:.1f}k"
    return f"{v:.0f}"


# -----------------------------------------------------------------------------
# Fig 1: 快照并发度
# -----------------------------------------------------------------------------
def fig_snapshot(df: pd.DataFrame, out: Path) -> None:
    fig, ax = plt.subplots(figsize=(6.4, 3.8))
    x = np.arange(len(df))
    bars = ax.bar(x, df["read_ms"], color=C["blue"], width=0.6, label="ReadProcessMemory time")
    ax.set_xticks(x, [str(t) for t in df["threads"]])
    ax.set_xlabel("Reader threads")
    ax.set_ylabel("Snapshot read time (ms)")
    for b, s in zip(bars, df["speedup"]):
        ax.annotate(f"{s:.2f}×", (b.get_x() + b.get_width() / 2, b.get_height()), ha="center", va="bottom",
                    fontsize=8.5, xytext=(0, 2), textcoords="offset points")
    ax2 = ax.twinx()
    ax2.plot(x, df["read_mib_s"] / 1024, color=C["red"], marker="o", lw=2, label="Throughput")
    ax2.set_ylabel("Throughput (GiB/s)", color=C["red"])
    ax2.tick_params(axis="y", colors=C["red"])
    ax2.grid(False)
    ax2.spines["right"].set_visible(True)
    best = int(df["read_mib_s"].idxmax())
    ax2.annotate(f"peak {df['read_mib_s'][best] / 1024:.1f} GiB/s", (x[best], df["read_mib_s"][best] / 1024),
                 xytext=(0, 10), textcoords="offset points", ha="center", color=C["red"], fontsize=8.5)
    ax.set_ylim(0, df["read_ms"].max() * 1.22)
    ax2.set_ylim(0, df["read_mib_s"].max() / 1024 * 1.3)
    mib = df["mib"].iloc[0]
    ax.set_title(f"Concurrent snapshot of {mib:.0f} MiB writable memory (2 MiB chunks)")
    h1, l1 = ax.get_legend_handles_labels()
    h2, l2 = ax2.get_legend_handles_labels()
    ax.legend(h1 + h2, l1 + l2, loc="upper center", ncol=2)
    save(fig, out, "fig1_snapshot_threads")


# -----------------------------------------------------------------------------
# Fig 2: 扫描 SIMD
# -----------------------------------------------------------------------------
def fig_scanner(df: pd.DataFrame, out: Path) -> None:
    fig, ax = plt.subplots(figsize=(7.0, 3.8))
    x = np.arange(len(df))
    w = 0.38
    ax.bar(x - w / 2, df["scalar_ms"], w, color=C["grey"], label="Scalar baseline")
    bv = ax.bar(x + w / 2, df["avx2_ms"], w, color=C["green"], label="AVX2")
    for b, s, g in zip(bv, df["speedup"], df["avx2_gib_s"]):
        ax.annotate(f"{s:.2f}×\n{g:.1f} GiB/s", (b.get_x() + b.get_width() / 2, b.get_height()), ha="center",
                    va="bottom", fontsize=7.5, xytext=(0, 2), textcoords="offset points")
    labels = [k.replace("-", "\n", 1) for k in df["kernel"]]
    ax.set_xticks(x, labels)
    ax.set_ylabel("Scan time (ms)")
    ax.set_ylim(0, max(df["scalar_ms"].max(), df["avx2_ms"].max()) * 1.25)
    ax.set_title("Value scanner kernels: scalar vs AVX2 (identical result sets)")
    ax.legend(loc="upper left")
    save(fig, out, "fig2_scanner_simd")


# -----------------------------------------------------------------------------
# Fig 3: 建图
# -----------------------------------------------------------------------------
def fig_graph(df: pd.DataFrame, out: Path) -> None:
    labels = []
    for _, r in df.iterrows():
        if r["structure"] == "std::map":
            labels.append("std::map")
        else:
            labels.append(f"CSR\n{r['sort']} ({r['threads']}T)")
    colors = [C["grey"], C["sky"], C["orange"], C["green"]][: len(df)]
    fig, (a1, a2) = plt.subplots(1, 2, figsize=(9.0, 3.8))
    x = np.arange(len(df))
    bars = a1.bar(x, df["build_ms"], color=colors, width=0.6)
    a1.set_yscale("log")
    a1.set_ylabel("Build time (ms, log scale)")
    a1.set_xticks(x, labels)
    base = df["build_ms"].iloc[0]
    for b, v in zip(bars, df["build_ms"]):
        a1.annotate(f"{fmt_ms(v)}\n{base / v:.1f}×", (b.get_x() + b.get_width() / 2, v), ha="center", va="bottom",
                    fontsize=8, xytext=(0, 2), textcoords="offset points")
    a1.set_ylim(df["build_ms"].min() / 2, df["build_ms"].max() * 4)
    a1.set_title(f"Build time ({int(df['edges'].iloc[0]):,} edges)")

    w = 0.38
    a2.bar(x - w / 2, df["peak_mib"], w, color=C["red"], label="Peak private memory (Δ)")
    a2.bar(x + w / 2, df["structure_mib"], w, color=C["blue"], label="Structure size")
    for i, (p, s) in enumerate(zip(df["peak_mib"], df["structure_mib"])):
        a2.annotate(f"{p:.0f}", (x[i] - w / 2, p), ha="center", va="bottom", fontsize=8, xytext=(0, 2),
                    textcoords="offset points")
        a2.annotate(f"{s:.0f}", (x[i] + w / 2, s), ha="center", va="bottom", fontsize=8, xytext=(0, 2),
                    textcoords="offset points")
    a2.set_xticks(x, labels)
    a2.set_ylabel("Memory (MiB)")
    a2.set_ylim(0, max(df["peak_mib"].max(), df["structure_mib"].max()) * 1.2)
    a2.set_title("Memory footprint")
    a2.legend(loc="upper right")
    save(fig, out, "fig3_graph_build")


# -----------------------------------------------------------------------------
# Fig 4: 求解消融
# -----------------------------------------------------------------------------
def fig_ablation(df: pd.DataFrame, out: Path) -> None:
    depths = sorted(df["depth"].unique())
    modes = [m for m in MODE_LABELS if m in set(df["mode"])]
    fig, ax = plt.subplots(figsize=(8.0, 4.4))
    n = len(modes)
    w = 0.8 / n
    x = np.arange(len(depths))
    ymax = df["search_ms"].max()
    for i, m in enumerate(modes):
        sub = df[df["mode"] == m].set_index("depth")
        vals = [sub.loc[d, "search_ms"] if d in sub.index else np.nan for d in depths]
        status = [sub.loc[d, "status"] if d in sub.index else "" for d in depths]
        pos = x - 0.4 + w / 2 + i * w
        hatches = ["///" if s != "OK" else "" for s in status]
        bars = ax.bar(pos, vals, w, color=MODE_COLORS[m], label=MODE_LABELS[m], edgecolor="white", linewidth=0.5)
        for b, h, v, s in zip(bars, hatches, vals, status):
            b.set_hatch(h)
            if s and s != "OK":
                b.set_alpha(0.55)
                # 竖排写在柱内，避免相邻 TIMEOUT 标签互相重叠
                ax.text(b.get_x() + b.get_width() / 2, v / 1.6, f"{s} ≥ {fmt_ms(v)}", ha="center", va="top",
                        rotation=90, fontsize=7, color=C["red"], fontweight="bold")
            elif not np.isnan(v):
                ax.annotate(fmt_ms(v), (b.get_x() + b.get_width() / 2, v), ha="center", va="bottom", fontsize=6.5,
                            rotation=90, xytext=(0, 2), textcoords="offset points")
    ax.set_yscale("log")
    ax.set_ylim(df["search_ms"].min() / 3, ymax * 30)
    ax.yaxis.set_major_locator(LogLocator(base=10))
    ax.yaxis.set_major_formatter(FuncFormatter(lambda v, _: fmt_ms(v)))
    ax.set_xticks(x, [f"depth {d}" for d in depths])
    ax.set_ylabel("Search time (log scale)")
    ax.set_title("Pointer-chain solver ablation (hatched = stopped by timeout / result cap)")

    # 关键加速比标注：每个深度 Mode 3 (1T) 相对 Mode 0（及 Mode 2）
    for j, d in enumerate(depths):
        sub = df[df["depth"] == d].set_index("mode")
        if "AsymmetricMitM" not in sub.index:
            continue
        mitm = sub.loc["AsymmetricMitM", "search_ms"]
        lines = []
        for ref, short in (("BaselineMapDFS", "M0"), ("CSRBwdPruned", "M2")):
            if ref in sub.index:
                prefix = "≥" if sub.loc[ref, "status"] != "OK" else ""
                lines.append(f"{prefix}{sub.loc[ref, 'search_ms'] / mitm:,.0f}× vs {short}")
        ax.annotate("\n".join(lines), (x[j], ymax * 6), ha="center", va="center", fontsize=8, color=C["green"],
                    fontweight="bold")
    ax.legend(loc="upper center", bbox_to_anchor=(0.5, -0.09), ncol=3, fontsize=7.5)
    save(fig, out, "fig4_solver_ablation")


# -----------------------------------------------------------------------------
# Fig 5: k_fwd 敏感性
# -----------------------------------------------------------------------------
def fig_kfwd(df: pd.DataFrame, out: Path) -> None:
    fig, ax = plt.subplots(figsize=(7.0, 4.0))
    x = np.arange(len(df))
    w = 0.36
    fwd = df["fwd_ms"].clip(lower=1e-3)
    bwd = df["bwd_ms"].clip(lower=1e-3)
    ax.bar(x - w / 2, fwd, w, color=C["orange"], label="Forward frontier build")
    ax.bar(x + w / 2, bwd, w, color=C["blue"], label="Backward search + meet")
    ax.plot(x, df["total_ms"], color="black", marker="D", lw=1.5, label="Total")
    ax.set_yscale("log")
    ax.yaxis.set_major_formatter(FuncFormatter(lambda v, _: fmt_ms(v)))
    ax.set_ylabel("Time (log scale)")
    depth = 7
    ax.set_xticks(x, [f"k={k}\n(bwd {depth - e})" for k, e in zip(df["k_fwd"], df["k_eff"])])
    ax.set_xlabel("Forward depth k_fwd (backward depth = 7 − k_eff)")
    ax.set_ylim(min(fwd.min(), bwd.min()) / 3, df["total_ms"].max() * 12)
    best = int(df["total_ms"].idxmin())
    ax.annotate(f"optimum k={df['k_fwd'][best]}: {fmt_ms(df['total_ms'][best])}", (x[best], df["total_ms"][best]),
                xytext=(-60, 42), textcoords="offset points", ha="center", color=C["green"], fontweight="bold",
                arrowprops=dict(arrowstyle="->", color=C["green"]))
    # 严格对称划分 k = depth / 2 = 3.5：画在 k=3 与 k=4 之间；其左侧为 "反向偏重" 的非对称区
    ks = list(df["k_fwd"])
    if ks[0] < depth / 2 < ks[-1]:
        lo = max(i for i, k in enumerate(ks) if k <= depth / 2)
        xs = x[lo] + (depth / 2 - ks[lo])
        ax.axvline(xs, color=C["purple"], ls=":", lw=1.6)
        ax.text(xs + 0.05, min(fwd.min(), bwd.min()) / 2, "symmetric split\nk = 3.5", ha="left", va="bottom",
                fontsize=8, color=C["purple"])
        ax.axvspan(x[0] - 0.5, xs, color=C["sky"], alpha=0.08, lw=0)
        ax.text(x[0] - 0.4, df["total_ms"].max() * 6, "asymmetric\n(backward-heavy)", ha="left", va="top",
                fontsize=8, color=C["blue"])
    for xi, k, e in zip(x, df["k_fwd"], df["k_eff"]):
        if e < k:
            ax.annotate(f"fuse →\nk_eff={e}", (xi, df["total_ms"][xi]), xytext=(0, 10), textcoords="offset points",
                        ha="center", fontsize=7.5, color=C["red"])

    ax2 = ax.twinx()
    ax2.plot(x, df["fwd_nodes"].clip(lower=1), color=C["red"], ls="--", marker="o", label="Forward frontier nodes")
    ax2.set_yscale("log")
    ax2.set_ylabel("Forward frontier nodes (log)", color=C["red"])
    ax2.tick_params(axis="y", colors=C["red"])
    ax2.grid(False)
    ax2.spines["right"].set_visible(True)
    for xi, n_ in zip(x, df["fwd_nodes"]):
        ax2.annotate(fmt_count(n_), (xi, max(n_, 1)), xytext=(0, 6), textcoords="offset points", ha="center",
                     fontsize=7.5, color=C["red"])
    h1, l1 = ax.get_legend_handles_labels()
    h2, l2 = ax2.get_legend_handles_labels()
    ax.legend(h1 + h2, l1 + l2, loc="upper center", bbox_to_anchor=(0.5, -0.22), ncol=4, fontsize=7.5)
    ax.set_title("Forward / backward split of MitM at depth 7 (single thread)")
    save(fig, out, "fig5_kfwd_sensitivity")


# -----------------------------------------------------------------------------
# Fig 6: 重启收敛
# -----------------------------------------------------------------------------
def fig_rescan(df: pd.DataFrame, out: Path) -> None:
    fig, ax = plt.subplots(figsize=(6.4, 3.8))
    y = df["chains_out"].clip(lower=0.8)
    ax.plot(df["run"], y, color=C["blue"], marker="o", lw=2.2, ms=8)
    ax.set_yscale("log")
    ax.set_xticks(df["run"], [f"process {r}\n" + ("MitM solve" if r == 1 else "RescanChains") for r in df["run"]])
    ax.set_ylabel("Candidate chains (log scale)")
    for r, v, alive in zip(df["run"], df["chains_out"], df["ground_truth_alive"]):
        ax.annotate(f"{v:,}" + ("  ✓ GT" if alive else "  ✗ GT"), (r, max(v, 0.8)), xytext=(8, 6),
                    textcoords="offset points", fontsize=9, color=C["green"] if alive else C["red"])
    ax.set_ylim(0.5, df["chains_out"].max() * 5)
    ax.set_title("Cross-process restart convergence (same seed, different heap layout)")
    save(fig, out, "fig6_rescan_convergence")


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--results", default="results", type=Path)
    ap.add_argument("--out", default=None, type=Path)
    args = ap.parse_args()
    out = args.out or args.results / "figures"
    out.mkdir(parents=True, exist_ok=True)
    setup_style()

    jobs = [
        ("bench_snapshot_threads.csv", fig_snapshot),
        ("bench_scanner_simd.csv", fig_scanner),
        ("bench_graph_build.csv", fig_graph),
        ("bench_solver_ablation.csv", fig_ablation),
        ("bench_kfwd_sensitivity.csv", fig_kfwd),
        ("bench_rescan_convergence.csv", fig_rescan),
    ]
    missing = 0
    for csv_name, fn in jobs:
        path = args.results / csv_name
        if not path.exists():
            print(f"  skip {csv_name} (not found)")
            missing += 1
            continue
        fn(pd.read_csv(path), out)
    print(f"figures -> {out}")
    return 1 if missing else 0


if __name__ == "__main__":
    raise SystemExit(main())
