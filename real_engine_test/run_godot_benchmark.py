import ctypes
import json
import os
import re
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(r"D:\Documents\NC\mem-pointer-lab")
CLI = ROOT / "build" / "bin" / "Release" / "mem_pointer_cli.exe"
GODOT = ROOT / "real_engine_test" / "godot4" / "Godot_v4.3-stable_win64.exe"
PROJ = ROOT / "real_engine_test" / "godot_project"
WORK = ROOT / "real_engine_test" / "out"
WORK.mkdir(parents=True, exist_ok=True)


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


kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
psapi = ctypes.WinDLL("psapi", use_last_error=True)
PROCESS_QUERY_LIMITED_INFORMATION = 0x1000


def get_peak_mem_mib(proc_handle) -> tuple[float, float]:
    pmc = PROCESS_MEMORY_COUNTERS_EX()
    pmc.cb = ctypes.sizeof(pmc)
    if psapi.GetProcessMemoryInfo(proc_handle, ctypes.byref(pmc), pmc.cb):
        return pmc.PeakWorkingSetSize / (1024 * 1024), pmc.PeakPagefileUsage / (1024 * 1024)
    return 0.0, 0.0


def run_cli_with_mem(args: list[str], timeout: float = 180.0):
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
            raise TimeoutError(f"CLI timed out: {args}")
        time.sleep(0.02)
    ws, pf = get_peak_mem_mib(int(p._handle))
    peak_ws = max(peak_ws, ws)
    peak_pf = max(peak_pf, pf)
    out, err = p.communicate()
    elapsed_ms = (time.perf_counter() - t0) * 1000.0
    return p.returncode, out, err, elapsed_ms, peak_ws, peak_pf


def start_godot(session_idx: int):
    cmd_file = WORK / f"cmd_s{session_idx}.txt"
    if cmd_file.exists():
        cmd_file.unlink()
    out_log = WORK / f"godot_s{session_idx}_out.txt"
    err_log = WORK / f"godot_s{session_idx}_err.txt"
    fo = open(out_log, "w", encoding="utf-8")
    fe = open(err_log, "w", encoding="utf-8")
    p = subprocess.Popen(
        [str(GODOT), "--path", str(PROJ), "--", "--cmd", str(cmd_file)],
        stdout=fo,
        stderr=fe,
    )
    deadline = time.time() + 20.0
    ready = False
    while time.time() < deadline:
        fo.flush()
        if out_log.exists():
            txt = out_log.read_text(encoding="utf-8", errors="replace")
            if "GODOT_READY" in txt:
                ready = True
                break
        time.sleep(0.15)
    if not ready:
        p.terminate()
        raise RuntimeError(f"Godot did not become ready. stdout={out_log.read_text()} stderr={err_log.read_text()}")
    time.sleep(0.5)
    ws, pf = get_peak_mem_mib(int(p._handle))
    return p, cmd_file, fo, fe, ws, pf


def stop_godot(p, cmd_file, fo, fe):
    try:
        cmd_file.write_text("quit", encoding="utf-8")
        p.wait(timeout=5)
    except Exception:
        p.kill()
    finally:
        fo.close()
        fe.close()


def scan_player_x(pid: int, cmd_file: Path, out_cand: Path, values: list[str]):
    """Run interactive `mem_pointer_cli scan` over multiple value updates."""
    t0 = time.perf_counter()
    p = subprocess.Popen(
        [str(CLI), "scan", "--pid", str(pid), "--type", "f32", "--mode", "exact", "--out", str(out_cand)],
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        encoding="utf-8",
        errors="replace",
        bufsize=1,
    )
    lines = []
    peak_ws = 0.0
    for idx, val in enumerate(values):
        if idx > 0:
            cmd_file.write_text(f"x={val}", encoding="utf-8")
            time.sleep(0.45)
        p.stdin.write(f"{val}\n")
        p.stdin.flush()
        # Wait until round output finishes (heuristic: look for "candidates" or "->" line)
        time.sleep(0.6)
        ws, _ = get_peak_mem_mib(int(p._handle))
        peak_ws = max(peak_ws, ws)
    p.stdin.write("q\n")
    p.stdin.flush()
    out, err = p.communicate(timeout=30)
    elapsed_ms = (time.perf_counter() - t0) * 1000.0
    cands = []
    if out_cand.exists():
        for line in out_cand.read_text(encoding="utf-8").splitlines():
            m = re.search(r"(0x[0-9a-fA-F]+)", line)
            if m:
                cands.append(m.group(1))
    return p.returncode, out, err, cands, elapsed_ms, peak_ws


def main():
    summary = {"sessions": []}
    values = ["137.25", "284.75", "519.125"]

    print("=== Session 1: Launch Godot 4.3 3D Scene ===")
    p1, cmd1, fo1, fe1, g_ws1, g_pf1 = start_godot(1)
    print(f"Godot PID={p1.pid}, WorkingSet={g_ws1:.1f} MiB, Pagefile={g_pf1:.1f} MiB")

    try:
        rc, out, err, cands1, scan_ms, scan_ws = scan_player_x(p1.pid, cmd1, WORK / "s1_cands.txt", values)
        print(f"Scan rc={rc}, elapsed={scan_ms:.1f} ms, peak_ws={scan_ws:.1f} MiB, candidates={cands1}")
        print(out.strip())
        if err.strip():
            print("STDERR:", err.strip())
        if not cands1:
            raise RuntimeError("No candidates found in Session 1!")

        # Run pscan on every candidate at depth 5 (usually 1-3 candidates: local_transform, global_transform, physics)
        cand_results = []
        for ci, target in enumerate(cands1):
            chains_file = WORK / f"s1_c{ci}_d5.bin"
            graph_file = WORK / f"s1_c{ci}_graph.csr"
            print(f"\n--- Session 1 pscan candidate[{ci}]={target} (depth=5, max-offset=0x1000, kfwd=2) ---")
            rc, pout, perr, pms, pws, ppf = run_cli_with_mem([
                "pscan", "--pid", str(p1.pid), "--target", target,
                "--depth", "5", "--max-offset", "0x1000", "--kfwd", "2",
                "--out", str(chains_file), "--save-graph", str(graph_file),
                "--top", "10",
            ])
            print(pout.strip())
            if perr.strip():
                print("STDERR:", perr.strip())
            print(f"[metrics] total_wall={pms:.1f} ms, cli_peak_ws={pws:.1f} MiB, cli_peak_pf={ppf:.1f} MiB")
            cand_results.append({
                "index": ci,
                "target": target,
                "chains_file": str(chains_file),
                "graph_file": str(graph_file),
                "wall_ms": round(pms, 2),
                "peak_ws_mib": round(pws, 2),
                "peak_pf_mib": round(ppf, 2),
                "stdout": pout,
            })

        # Also test depth 6 offline from the first candidate's graph that produced chains
        summary["session1"] = {
            "pid": p1.pid,
            "godot_ws_mib": round(g_ws1, 2),
            "scan_ms": round(scan_ms, 2),
            "candidates": cands1,
            "pscan_d5": cand_results,
        }
    finally:
        stop_godot(p1, cmd1, fo1, fe1)

    # Session 2 & Session 3: restart Godot 4.3 and rescan!
    prev_files = [Path(r["chains_file"]) for r in summary["session1"]["pscan_d5"]]
    for sess in [2, 3]:
        print(f"\n=== Session {sess}: Restart Godot 4.3 (fresh ASLR + heap) ===")
        ps, cmds, fos, fes, g_ws, g_pf = start_godot(sess)
        print(f"Godot PID={ps.pid}, WorkingSet={g_ws:.1f} MiB")
        try:
            rc, out, err, cands, scan_ms, scan_ws = scan_player_x(ps.pid, cmds, WORK / f"s{sess}_cands.txt", values)
            print(f"Session {sess} candidates={cands}")
            rescan_logs = []
            next_prev = []
            for ci, prev_f in enumerate(prev_files):
                if not prev_f.exists() or prev_f.stat().st_size == 0:
                    next_prev.append(prev_f)
                    continue
                # Try matching against corresponding candidate (or all candidates if order changed)
                best_out = ""
                best_file = WORK / f"s{sess}_c{ci}_d5.bin"
                best_alive = -1
                best_target = None
                for t_cand in cands:
                    tmp_out = WORK / f"s{sess}_c{ci}_try_{t_cand}.bin"
                    rc, rout, rerr, rms, rws, rpf = run_cli_with_mem([
                        "rescan", "--pid", str(ps.pid), "--target", t_cand,
                        "--in", str(prev_f), "--out", str(tmp_out), "--top", "15",
                    ])
                    m = re.search(r"->\s*(\d+)\s+alive", rout)
                    alive = int(m.group(1)) if m else 0
                    if alive > best_alive:
                        best_alive = alive
                        best_out = rout
                        best_target = t_cand
                        if tmp_out.exists():
                            if best_file.exists():
                                best_file.unlink()
                            tmp_out.rename(best_file)
                    elif tmp_out.exists():
                        tmp_out.unlink()
                print(f"--- Rescan s{sess} for cand[{ci}] (matched target={best_target}, alive={best_alive}) ---")
                print(best_out.strip())
                rescan_logs.append({
                    "cand_index": ci,
                    "matched_target": best_target,
                    "alive": best_alive,
                    "stdout": best_out,
                })
                next_prev.append(best_file)
            prev_files = next_prev
            summary[f"session{sess}"] = {
                "pid": ps.pid,
                "godot_ws_mib": round(g_ws, 2),
                "candidates": cands,
                "rescan": rescan_logs,
            }
        finally:
            stop_godot(ps, cmds, fos, fes)

    (WORK / "godot_cli_summary.json").write_text(json.dumps(summary, indent=2), encoding="utf-8")
    print("\nSaved summary to", WORK / "godot_cli_summary.json")


if __name__ == "__main__":
    main()
