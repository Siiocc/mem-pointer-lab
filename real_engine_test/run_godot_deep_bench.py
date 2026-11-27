import csv
import ctypes
import json
import re
import subprocess
import time
from pathlib import Path

ROOT = Path(r"D:\Documents\NC\mem-pointer-lab")
CLI = ROOT / "build" / "bin" / "Release" / "mem_pointer_cli.exe"
GODOT = ROOT / "real_engine_test" / "godot4" / "Godot_v4.3-stable_win64.exe"
PROJ = ROOT / "real_engine_test" / "godot_project"
WORK = ROOT / "real_engine_test" / "out"
RESULTS = ROOT / "results"
RESULTS.mkdir(parents=True, exist_ok=True)


class PROCESS_MEMORY_COUNTERS_EX(ctypes.Structure):
    _fields_ = [
        ("cb", ctypes.c_uint32),
        ("PageFaultCount", ctypes.c_uint32),
        ("PeakWorkingSetSize", ctypes.c_size_t),
        ("WorkingSetSize", ctypes.c_size_t),
        ("QuotaPeakPagedPoolUsage", ctypes.c_size_t),
        ("QuotaPagedPoolUsage", ctypes.c_size_t),
        ("QuotaPeakNonPagedPoolUsage", ctypes.c_size_t),
        ("QuotaNonPagedPoolUsage", ctypes.c_size_t),
        ("PagefileUsage", ctypes.c_size_t),
        ("PeakPagefileUsage", ctypes.c_size_t),
        ("PrivateUsage", ctypes.c_size_t),
    ]


psapi = ctypes.WinDLL("psapi", use_last_error=True)


def get_peak_mem_mib(proc_handle) -> tuple[float, float]:
    pmc = PROCESS_MEMORY_COUNTERS_EX()
    pmc.cb = ctypes.sizeof(pmc)
    if psapi.GetProcessMemoryInfo(proc_handle, ctypes.byref(pmc), pmc.cb):
        return pmc.PeakWorkingSetSize / (1024 * 1024), pmc.PeakPagefileUsage / (1024 * 1024)
    return 0.0, 0.0


def run_cli(args: list[str], timeout: float = 90.0):
    t0 = time.perf_counter()
    p = subprocess.Popen(
        [str(CLI)] + args,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        encoding="utf-8",
        errors="replace",
    )
    peak_ws = 0.0
    peak_pf = 0.0
    while p.poll() is None:
        ws, pf = get_peak_mem_mib(int(p._handle))
        peak_ws = max(peak_ws, ws)
        peak_pf = max(peak_pf, pf)
        if time.perf_counter() - t0 > timeout:
            p.kill()
            return -1, "", "TIMEOUT", (time.perf_counter() - t0) * 1000.0, peak_ws, peak_pf
        time.sleep(0.015)
    ws, pf = get_peak_mem_mib(int(p._handle))
    peak_ws = max(peak_ws, ws)
    peak_pf = max(peak_pf, pf)
    out, err = p.communicate()
    return p.returncode, out, err, (time.perf_counter() - t0) * 1000.0, peak_ws, peak_pf


def parse_pscan_stdout(out: str):
    def fgroup(pat, default=0.0):
        m = re.search(pat, out)
        return float(m.group(1)) if m else default

    def igroup(pat, default=0):
        m = re.search(pat, out)
        return int(m.group(1)) if m else default

    keff_m = re.search(r"k_fwd (\d+)(?: \(effective (\d+)\))?", out)
    k_req = int(keff_m.group(1)) if keff_m else 0
    k_eff = int(keff_m.group(2)) if (keff_m and keff_m.group(2)) else k_req
    status_m = re.search(r"ms total -> (\S+)", out)
    status = status_m.group(1) if status_m else "UNKNOWN"
    return {
        "k_req": k_req,
        "k_eff": k_eff,
        "fwd_nodes": igroup(r"forward frontier (\d+) nodes"),
        "fwd_ms": fgroup(r"forward frontier \d+ nodes in (\d+\.\d+) ms"),
        "bwd_expansions": igroup(r"backward depth \d+, (\d+) expansions"),
        "solve_ms": fgroup(r"; (\d+\.\d+) ms total"),
        "chains": igroup(r"\n(\d+) pointer chain\(s\)"),
        "status": status,
    }


def main():
    summary = json.loads((WORK / "godot_cli_summary.json").read_text(encoding="utf-8"))
    # Candidate 1 is Node3D::data.global_transform.origin.x (converged 2,302,510 -> 211 -> 1)
    c1 = summary["session1"]["pscan_d5"][1]
    graph_file = c1["graph_file"]
    target = c1["target"]
    print(f"Using saved Godot 4.3 CSR graph: {graph_file}, target={target}")

    # 1. k_fwd sensitivity on real Godot 4.3 graph (depth=5, max_offset=0x1000, 1T & 24T, main module roots)
    kfwd_rows = []
    print("\n=== 1. Real Godot 4.3 k_fwd Sensitivity (depth=5, max_offset=0x1000, Godot main module roots) ===")
    for threads in [1, 24]:
        for k in [0, 1, 2]:
            rc, out, err, wall_ms, ws, pf = run_cli([
                "pscan", "--from-graph", graph_file, "--target", target,
                "--root-module", "Godot_v4.3-stable_win64.exe",
                "--depth", "5", "--max-offset", "0x1000", "--kfwd", str(k),
                "--threads", str(threads), "--timeout-ms", "30000", "--top", "3",
            ])
            info = parse_pscan_stdout(out)
            info.update({"threads": threads, "depth": 5, "max_offset": "0x1000", "wall_ms": round(wall_ms, 2), "peak_ws_mib": round(ws, 2)})
            kfwd_rows.append(info)
            print(f"  {threads:2d}T k={k} (eff={info['k_eff']}): fwd_nodes={info['fwd_nodes']} fwd_ms={info['fwd_ms']} solve_ms={info['solve_ms']} chains={info['chains']} ws={ws:.1f}MiB status={info['status']}")

    with open(RESULTS / "bench_godot4_kfwd.csv", "w", newline="", encoding="utf-8") as f:
        w = csv.DictWriter(f, fieldnames=["depth", "max_offset", "threads", "k_req", "k_eff", "fwd_nodes", "fwd_ms", "bwd_expansions", "solve_ms", "chains", "peak_ws_mib", "status"])
        w.writeheader()
        for r in kfwd_rows:
            w.writerow({k: r[k] for k in w.fieldnames})

    # 2. Depth & max_offset sweep on real Godot 4.3 graph (24 threads, kfwd=2, main module roots)
    depth_rows = []
    print("\n=== 2. Real Godot 4.3 Depth & Offset Sweep (24T, kfwd=2, Godot main module roots) ===")
    for max_off in ["0x800", "0x1000"]:
        for depth in [4, 5, 6]:
            rc, out, err, wall_ms, ws, pf = run_cli([
                "pscan", "--from-graph", graph_file, "--target", target,
                "--root-module", "Godot_v4.3-stable_win64.exe",
                "--depth", str(depth), "--max-offset", max_off, "--kfwd", "2",
                "--max-results", "5000000", "--timeout-ms", "30000", "--top", "3",
            ])
            info = parse_pscan_stdout(out)
            info.update({"depth": depth, "max_offset": max_off, "wall_ms": round(wall_ms, 2), "peak_ws_mib": round(ws, 2)})
            depth_rows.append(info)
            print(f"  off={max_off} depth={depth}: k_eff={info['k_eff']} solve_ms={info['solve_ms']} chains={info['chains']} ws={ws:.1f}MiB status={info['status']}")

    with open(RESULTS / "bench_godot4_depth.csv", "w", newline="", encoding="utf-8") as f:
        w = csv.DictWriter(f, fieldnames=["depth", "max_offset", "k_req", "k_eff", "fwd_nodes", "fwd_ms", "bwd_expansions", "solve_ms", "chains", "peak_ws_mib", "status"])
        w.writeheader()
        for r in depth_rows:
            w.writerow({k: r[k] for k in w.fieldnames})

    # 3. Export e2e 3-session convergence CSV for all 7 candidates + highlight cand[1] & cand[2]
    e2e_rows = []
    for r in summary["session1"]["pscan_d5"]:
        out = r["stdout"]
        m_ch = re.search(r"(\d+) pointer chain", out)
        m_slv = re.search(r"(\d+\.\d+) ms total", out)
        m_snap = re.search(r"(\d+\.\d+) MiB in (\d+\.\d+) ms", out)
        m_ext = re.search(r"extract\s*:\s*(\d+) pointers.*?,\s*(\d+\.\d+) ms", out)
        m_gr = re.search(r"CSR (\d+) edges.*?(\d+\.\d+) MiB.*?total (\d+\.\d+) ms", out)
        s2 = next((x for x in summary["session2"]["rescan"] if x["cand_index"] == r["index"]), {})
        s3 = next((x for x in summary["session3"]["rescan"] if x["cand_index"] == r["index"]), {})
        e2e_rows.append({
            "candidate_idx": r["index"],
            "target_s1": r["target"],
            "snapshot_mib": float(m_snap.group(1)) if m_snap else 0.0,
            "snapshot_ms": float(m_snap.group(2)) if m_snap else 0.0,
            "edges": int(m_gr.group(1)) if m_gr else 0,
            "extract_ms": float(m_ext.group(2)) if m_ext else 0.0,
            "graph_mib": float(m_gr.group(2)) if m_gr else 0.0,
            "graph_build_ms": float(m_gr.group(3)) if m_gr else 0.0,
            "solve_ms": float(m_slv.group(1)) if m_slv else 0.0,
            "wall_ms": r["wall_ms"],
            "peak_ws_mib": r["peak_ws_mib"],
            "chains_s1": int(m_ch.group(1)) if m_ch else 0,
            "chains_s2": s2.get("alive", 0),
            "chains_s3": s3.get("alive", 0),
        })

    with open(RESULTS / "bench_godot4_e2e.csv", "w", newline="", encoding="utf-8") as f:
        w = csv.DictWriter(f, fieldnames=list(e2e_rows[0].keys()))
        w.writeheader()
        w.writerows(e2e_rows)

    print("\nExported CSVs to", RESULTS)


if __name__ == "__main__":
    main()
