#!/usr/bin/env python3
"""
demo_cli_workflow.py — 端到端演示 / 验证 mem_pointer_cli 的真实使用流程（以 target_sim 充当 "游戏"）：

  1. 启动 target_sim（XOR 混淆的 HP），用 `scan --mode xor` 交互式定位 HP 地址
  2. `pscan` 对该地址求解指针链，写出 chains.bin 与 graph.csr
  3. 关闭进程，以不同 --session 重新启动（堆布局改变），再次 `scan` 找到新地址
  4. `rescan` 两次（两次重启），观察候选链收敛，并核对 ground_truth.json 中的真值链存活

用法：python scripts/demo_cli_workflow.py [--bin build/bin/Release] [--work build/demo]
"""
from __future__ import annotations

import argparse
import json
import queue
import re
import subprocess
import sys
import threading
import time
from pathlib import Path


class Proc:
    """以管道驱动的子进程；后台线程逐行收集输出。"""

    def __init__(self, argv: list[str], tag: str, echo: bool = True):
        self.tag = tag
        self.echo = echo
        self.p = subprocess.Popen(argv, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                  text=True, encoding="utf-8", errors="replace", bufsize=1)
        self.lines: queue.Queue[str] = queue.Queue()
        self.all: list[str] = []
        threading.Thread(target=self._pump, daemon=True).start()

    def _pump(self) -> None:
        for line in self.p.stdout:  # type: ignore[union-attr]
            line = line.rstrip("\n")
            self.all.append(line)
            if self.echo:
                print(f"    [{self.tag}] {line}")
            self.lines.put(line)
        self.lines.put("\0EOF")

    def send(self, text: str) -> None:
        if self.echo:
            print(f"    [{self.tag}] <<< {text}")
        self.p.stdin.write(text + "\n")  # type: ignore[union-attr]
        self.p.stdin.flush()  # type: ignore[union-attr]

    def wait_for(self, pattern: str, timeout: float = 60.0) -> re.Match[str]:
        deadline = time.time() + timeout
        rx = re.compile(pattern)
        while time.time() < deadline:
            try:
                line = self.lines.get(timeout=max(0.05, deadline - time.time()))
            except queue.Empty:
                break
            if line == "\0EOF":
                raise RuntimeError(f"{self.tag} exited while waiting for /{pattern}/")
            m = rx.search(line)
            if m:
                return m
        raise TimeoutError(f"{self.tag}: timed out waiting for /{pattern}/")

    def close(self) -> int:
        try:
            if self.p.poll() is None:
                self.p.stdin.close()  # type: ignore[union-attr]
            return self.p.wait(timeout=30)
        except subprocess.TimeoutExpired:
            self.p.kill()
            return -1


def start_game(bin_dir: Path, work: Path, session: int) -> tuple[Proc, int, Path]:
    gt = work / f"gt_session{session}.json"
    game = Proc([str(bin_dir / "target_sim.exe"), "--depth", "5", "--noise", "8", "--stale", "512", "--seed",
                 "20251127", "--session", str(session), "--obfuscation", "xor", "--out", str(gt)],
                f"game#{session}", echo=False)
    pid = int(game.wait_for(r"READY pid=(\d+)").group(1))
    print(f"  started target_sim (session {session}) pid {pid}")
    return game, pid, gt


def locate_hp(bin_dir: Path, game: Proc, pid: int) -> int:
    """交互式 XOR 扫描：游戏里改 HP，CLI 里输入新的明文值。"""
    cli = Proc([str(bin_dir / "mem_pointer_cli.exe"), "scan", "--pid", str(pid), "--type", "i32", "--mode", "xor"],
               "scan")
    cli.send("100")
    cli.wait_for(r"recorded")
    for v in (250, 220, 777):
        game.send(f"set {v}")
        game.wait_for(rf"plain={v} ")
        cli.send(str(v))
        m = cli.wait_for(r"-> (\d+) candidates")
        if int(m.group(1)) == 1:
            break
    cli.send("q")
    m = cli.wait_for(r"^\s+(0x[0-9A-F]{16})\s+raw=")
    cli.close()
    return int(m.group(1), 16)


def run_cli(bin_dir: Path, args: list[str], tag: str) -> Proc:
    p = Proc([str(bin_dir / "mem_pointer_cli.exe"), *args], tag)
    code = p.close()
    if code not in (0, 1):
        raise RuntimeError(f"{tag} failed with exit code {code}")
    return p


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", type=Path, default=Path("build/bin/Release"))
    ap.add_argument("--work", type=Path, default=Path("build/demo"))
    a = ap.parse_args()
    a.work.mkdir(parents=True, exist_ok=True)
    chains = [a.work / "chains.bin", a.work / "chains_v2.bin", a.work / "chains_v3.bin"]
    counts: list[int] = []
    truth_chain = ""

    for session in (1, 2, 3):
        print(f"\n=== session {session} ===")
        game, pid, gt_path = start_game(a.bin, a.work, session)
        try:
            hp = locate_hp(a.bin, game, pid)
            gt = json.loads(gt_path.read_text(encoding="utf-8"))
            truth_addr = int(gt["target"]["address"], 16)
            truth_chain = gt["chain"]["text"]
            print(f"  scan located HP at 0x{hp:016X} (ground truth 0x{truth_addr:016X}) -> "
                  f"{'OK' if hp == truth_addr else 'MISMATCH'}")
            if hp != truth_addr:
                return 1
            if session == 1:
                p = run_cli(a.bin, ["pscan", "--pid", str(pid), "--target", hex(hp), "--depth", "5", "--max-offset",
                                    "0x800", "--kfwd", "2", "--out", str(chains[0]), "--save-graph",
                                    str(a.work / "graph.csr")], "pscan")
                counts.append(int(re.search(r"saved (\d+) chains", "\n".join(p.all)).group(1)))  # type: ignore[union-attr]
            else:
                p = run_cli(a.bin, ["rescan", "--pid", str(pid), "--target", hex(hp), "--in", str(chains[session - 2]),
                                    "--out", str(chains[session - 1])], "rescan")
                m = re.search(r"(\d+) -> (\d+) alive", "\n".join(p.all))
                counts.append(int(m.group(2)))  # type: ignore[union-attr]
                survivors = [ln.strip() for ln in p.all if ln.strip().startswith('"')]
                print(f"  ground truth {truth_chain}: {'ALIVE' if truth_chain in survivors else 'LOST'}")
                if truth_chain not in survivors:
                    return 1
        finally:
            game.send("quit")
            game.close()

    print(f"\nconvergence: {' -> '.join(map(str, counts))}  (ground-truth chain {truth_chain})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
