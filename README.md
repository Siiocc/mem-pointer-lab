# mem-pointer-lab

[![Preprint DOI](https://img.shields.io/badge/Preprint%20DOI-10.5281%2Fzenodo.24587442-informational.svg)](https://doi.org/10.5281/zenodo.24587442)
[![Software DOI](https://zenodo.org/badge/DOI/10.5281/zenodo.24586921.svg)](https://doi.org/10.5281/zenodo.24586921)
[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](LICENSE)
[![C++20](https://img.shields.io/badge/C%2B%2B-20%20%2F%20AVX2-00599C.svg)](CMakeLists.txt)

**面向现代三维游戏引擎的动态内存数据识别与多级指针链优化定位技术研究** —— 配套实验工程

A Windows x64 / C++20 toolkit and research testbed for **locating dynamic values in another process
and recovering stable multi-level pointer chains** (`"game.exe"+0x1A2B0 -> [0x88, 0x10, 0x1C4]`) that
survive process restarts and ASLR. It ships with a quantifiable ECS target simulator, a complete
ablation suite, and a CLI that works against arbitrary 64-bit processes.

| Stage | Component | Highlights |
|---|---|---|
| Snapshot | `core/memory_snapshot` | `VirtualQueryEx` filtering, PE section parsing for static roots, chunked multi-threaded `ReadProcessMemory` |
| Value scan | `core/value_scanner` | exact scan (i32/i64/f32/f64), **XOR differential elimination**, **affine three-state ratio scan (mod 2³²)**; scalar and AVX2 back ends |
| Pointer graph | `core/csr_pointer_graph` | AVX2 range pre-filter + binary-search validation, `std::map` baseline vs **CSR + parallel LSD radix sort**, page-indexed range queries, checksummed on-disk format |
| Chain solver | `core/pointer_solver` | Mode 0–3 ablation ladder ending in **Asymmetric Meet-in-the-Middle** with dead-end memoization; `RescanChains` for cross-session convergence |
| Target | `target_sim` | reproducible ECS heap (own arena allocator), configurable depth / noise / stale objects / obfuscation, exports `ground_truth.json` |

## Architecture

```mermaid
flowchart LR
    subgraph Target["Target process (game / target_sim)"]
        S[".data / .bss static roots"] --> H["heap objects<br/>(manager → scene → entity → component)"]
        H --> V["value field (HP, X/Y/Z)<br/>plain / XOR / affine"]
    end

    subgraph Core["mpl_core (C++20, MSVC, AVX2)"]
        SN["MemorySnapshot<br/>VirtualQueryEx + PE sections<br/>N-thread ReadProcessMemory"]
        VS["ValueScanner<br/>exact · XOR-diff · affine-ratio<br/>scalar / AVX2"]
        EX["ExtractPointerEdges<br/>AVX2 range filter + bsearch"]
        G1["MapPointerGraph<br/>(baseline)"]
        G2["CSRPointerGraph<br/>radix sort · page index<br/>Save / Load"]
        PS["PointerSolver<br/>Mode 0 · 1 · 2 · 3 (MitM)"]
        RS["RescanChains"]
    end

    Target -- "OpenProcess (read-only)" --> SN
    SN --> VS -- "target address T" --> PS
    SN --> EX --> G1 & G2
    G1 --> PS
    G2 --> PS -- "chains.bin" --> RS
    RS -- "surviving chains" --> OUT["module + offsets<br/>(stable across restarts)"]
```

**Asymmetric MitM** (Mode 3) expands a small forward frontier from the static roots `R`
(`k_fwd` levels, flat hash table, automatic fuse), then searches backward from the target `T` for
`max_depth − k_fwd` levels with alignment pruning (leaf 4 B / pointer 8 B), cycle exclusion and
(slot, remaining-depth) dead-end memoization, meeting the frontier only at exactly depth `B`.
Each chain is therefore produced once and the result set is **provably identical** to the exhaustive
pruned search (Mode 2) — the test suite asserts set equality, not just "ground truth found".

## Build

Requirements: Windows 10/11 x64, Visual Studio 2022 (or Build Tools) with the C++ workload, CMake ≥ 3.20,
a CPU with AVX2.

```powershell
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release
```

All targets compile with `/W4 /WX /permissive- /arch:AVX2`. Binaries land in `build/bin/Release/`:

| Binary | Purpose |
|---|---|
| `mem_pointer_cli.exe` | end-user CLI: `scan`, `pscan`, `rescan`, `bench` |
| `target_sim.exe` | reproducible ECS target simulator |
| `test_stage2.exe`, `test_stage3.exe` | closed-loop regression / ablation tests |

## CLI usage

### Workflow against a real 3D process (e.g. a Godot 4 or UE5 sample game you built yourself)

```text
1. Start the game and note a value you can change (HP, ammo, gold).

2. Find its address — exact values first; if a value is obfuscated, use xor/affine:
   mem_pointer_cli scan --process MyGame-Win64-Shipping.exe --type i32 --mode exact
     [round 1] value> 100            ← current HP
     [round 2] value> 87             ← after taking damage in the game
     [round 3] value> 87             ← unchanged values also narrow the set
     ...  -> 1 candidates
         0x000002A1C3F4D2EC  value=87  [private]

   Floats (positions, health bars): --type f32. Encrypted integers: --mode xor (needs 2 values)
   or --mode affine (needs 3 values; a*v+b mod 2^32 is solved exactly).

3. Recover pointer chains to that address and keep the graph for offline analysis:
   mem_pointer_cli pscan --process MyGame-Win64-Shipping.exe --target 0x2A1C3F4D2EC ^
                         --depth 6 --max-offset 0x1000 --kfwd 2 --out chains.bin --save-graph graph.csr

   By default only the main executable's writable sections are static roots. Engines often keep
   their singletons in a DLL: add --root-module UnrealEditor-Engine.dll (repeatable) or --root-module all.

4. Restart the game (new ASLR heap), find the value again with `scan`, then filter the chains:
   mem_pointer_cli rescan --process MyGame-Win64-Shipping.exe --target 0x1F7A0B5C0AC ^
                          --in chains.bin --out chains_v2.bin
     36475 -> 3 alive  (broken dereference 36460, wrong target 12, module missing 0)

   Repeat after another restart; chains that survive several restarts are stable signatures.

5. Re-solve offline with different limits without touching the process again:
   mem_pointer_cli pscan --from-graph graph.csr --target 0x2A1C3F4D2EC --depth 7 --root-module all
```

Practical notes for real engines:

* The snapshot copies every committed writable region; a UE5 game can have several GiB.
  `scan` keeps up to three snapshots in memory, so leave enough RAM.
* Start with `--depth 5 --max-offset 0x1000`; increase one at a time. The number of valid chains
  grows roughly exponentially with both, which is why `rescan` exists.
* Only analyse software you own or are permitted to inspect. Processes protected by anti-tamper or
  kernel-mode anti-cheat deny `OpenProcess`; this project does not attempt to bypass that.

### Reproducing the paper experiments

```powershell
build\bin\Release\mem_pointer_cli.exe bench --out-dir results
python -m pip install -r scripts\requirements.txt
python scripts\plot_benchmarks.py --results results
python scripts\demo_cli_workflow.py        # end-to-end scan → pscan → restart → rescan demo
```

`bench` launches `target_sim.exe` itself, takes the median of 5 runs (3 for configurations slower than
5 s, 1 for runs stopped by the timeout) and writes:

| CSV | Experiment |
|---|---|
| `bench_snapshot_threads.csv` | snapshot read time / throughput for 1, 2, 4, 8, 16 threads |
| `bench_scanner_simd.csv` | scalar vs AVX2 for exact i32/i64/f32/f64, XOR-diff, affine-ratio |
| `bench_pointer_extract.csv` | pointer extraction: scalar vs AVX2 pre-filter, 1 vs N threads |
| `bench_graph_build.csv` | `std::map` vs CSR + `std::sort` vs CSR + radix (1T / NT): time and peak memory |
| `bench_solver_ablation.csv` | depth 3/5/7 × Mode 0–3 (+ multi-threaded MitM): time, candidates, ground-truth hit |
| `bench_kfwd_sensitivity.csv` | depth 7, `k_fwd = 0…5`: frontier size, forward / backward / total time |
| `bench_rescan_convergence.csv` | candidate chains across 4 independent process restarts |

## Benchmark results

Measured with `mem_pointer_cli bench` (median of 5) on a 24-thread desktop CPU, Windows 11, MSVC 14.44 Release.
`target_sim --noise 8 --stale 512 --max-offset 0x800`; full data in `results/*.csv`, figures in `results/figures/`.

### Pointer-chain solver ablation (`fig4_solver_ablation`)

![Solver ablation](results/figures/fig4_solver_ablation.png)

| depth | Mode 0 `std::map` + DFS | Mode 1 CSR backward | Mode 2 CSR + pruning | **Mode 3 Asymmetric MitM** | chains (Mode 2/3) | MitM vs Mode 0 |
|---:|---:|---:|---:|---:|---:|---:|
| 3 | 3.1 ms | 1.9 ms | 1.5 ms | **0.23 ms** | 184 | 14× |
| 5 | 3 349 ms | 1 937 ms | 34.5 ms | **3.2 ms** | 25 414 | 1 055× |
| 7 | TIMEOUT (> 30 s) | TIMEOUT (> 30 s) | 9 603 ms | **88.9 ms** | 1 252 976 | > 338× (108× vs Mode 2) |

Every completed run recalls the ground-truth chain; Mode 0 ≡ Mode 1 and Mode 2 ≡ Mode 3 are verified as
exact set equalities by `test_stage3`.

### Forward/backward split (`fig5_kfwd_sensitivity`, depth 7, 1 thread)

![k_fwd sensitivity](results/figures/fig5_kfwd_sensitivity.png)

| k_fwd | 0 | 1 | 2 | **3** | 4 | 5 |
|---|---:|---:|---:|---:|---:|---:|
| forward frontier nodes | 86 | 1 229 | 14 925 | 184 268 | 2 272 458 | (fuse → k_eff 4) |
| total time | 9 871 ms | 442 ms | 88 ms | **80 ms** | 205 ms | 682 ms |

The optimum lies on the backward-heavy side of the symmetric split (k = 3.5): the forward frontier grows
≈12× per level from the static roots, while the pruned and memoised backward search grows far more slowly.
`pscan` defaults to `--kfwd 2`, which is within 10 % of the optimum and uses 12× less frontier memory.

### Data structures and scanning

| Experiment | Result |
|---|---|
| Snapshot of 274 MiB (`fig1`) | 39.7 ms (1 thread) → 22.0 ms (8 threads), peak 12.1 GiB/s; 16 threads is slower (memory-bandwidth bound) |
| Value scan, AVX2 vs scalar (`fig2`) | exact-i32 3.13×, exact-f32 2.91×, XOR-diff 2.48×, affine-ratio 1.87×; ≈20–25 GiB/s, identical result sets |
| Pointer extraction | AVX2 range filter rejects 99.93 % of non-pointer words before the binary-search check |
| Graph build, 2.14 M edges (`fig3`) | `std::map` 1 501 ms / 185 MiB → CSR + std::sort 250 ms → CSR + radix 88 ms (1T) / **51 ms (24T, 29.5×)**, 66 MiB |
| Graph file | 65 MiB, save ≈ 80 ms, load ≈ 83 ms, FNV-1a checksum; offline re-solve reproduces the online result exactly |
| Restart convergence (`fig6`) | 12 933 → 1 → 1 → 1 over four independent processes; the surviving chain is the ground truth |

Notes for interpretation: candidate counts are reproducible because the simulator uses its own arena
allocator; Mode 3 with many threads is not faster than one thread at depth 7 because the run is dominated by
emitting 1.25 M chains and each thread keeps a private memo table.

### Real 3D Engine Validation (`Godot 4.3-stable`, `fig7_godot4_real_engine`)

![Godot 4.3 real engine validation](results/figures/fig7_godot4_real_engine.png)

Verified end-to-end against a live **Godot 4.3-stable (Windows x64)** 3D scene (`40` animated/colliding
`CharacterBody3D` NPCs + terrain + `Player` `CharacterBody3D`, OpenGL 3.3 renderer, `~166 MiB` committed
writable heap, `880 313` extracted pointer edges, `24 792` main-module static roots):

| Stage / Metric | Measured Result (`Godot_v4.3-stable_win64.exe`) |
|---|---|
| Snapshot + AVX2 pointer extraction | `166.4 MiB` in `78.7 ms`; `880 313` edges (`96.85%` non-pointers rejected by AVX2) in `15.9 ms` |
| CSR graph build (24T radix sort) | `28.4 MiB` in **`31.7 ms`** (radix sort `24.0 ms`) |
| Depth 5 solve (`0x1000`, 1T): `k_fwd=0` vs `k_fwd=1` | `4 984.0 ms` → **`226.2 ms`** (**22.0× speedup**, identical `2 302 510` chains, `768.9 MiB` peak WS) |
| Depth 5 solve (`0x800`, 24T, `k_eff=1`) | **`75.2 ms`**, `77 294` chains, **`107.1 MiB`** peak WS |
| Automatic forward-frontier fuse (`k_fwd=2`) | Static roots expand `40.6×` in 1 hop (`24.8k → 1.01M` nodes); fuse cleanly caps at `k_eff=1`, preventing OOM |
| 3-session ASLR restart convergence | `2 302 510 → 211 → 1` (`global_transform.origin.x`) and `2 563 081 → 116 → 1` (`local_transform.origin.x`), rescan `0.03–0.06 ms` |
| Recovered stable C++ `Node3D` pointer chains | `"Godot_v4.3-stable_win64.exe"+0x7E38260 -> [0x3F0, 0x98, 0x58, 0x10, 0x424]` (`global_transform.x`) and `+0x454` (`local_transform.x`, exact `+0x30 = sizeof(Transform3D)`) |

Data files: `results/bench_godot4_e2e.csv`, `results/bench_godot4_kfwd.csv`, `results/bench_godot4_depth.csv`,
figure: `results/figures/fig7_godot4_real_engine.png/.pdf`.
Reproduce with `python real_engine_test/run_godot_benchmark.py` and `python real_engine_test/run_godot_deep_bench.py`.

### Head-to-Head Comparison with Cheat Engine 7.4 (`fig8_godot4_vs_ce`)

![Godot 4.3 vs Cheat Engine 7.4](results/figures/fig8_godot4_vs_ce.png)

Same live **Godot 4.3-stable** process (`PID 8332`, target `Node3D::global_transform.origin.x`, 24 threads,
static module roots only, no thread stacks, no loops, 4-byte aligned; median of 5 repeats for Depth 5 and 3 repeats
for Depth 6; every run cross-verified via `CHAINCHECK MATCH` inside Cheat Engine 7.4):

| Config (24T) | Ours Core Solve | Ours End-to-End | CE 7.4 Scan | Speedup (Solve / E2E) | Ours Peak WS / Commit | CE 7.4 Peak WS / Commit | Chains (Ours / CE) | Output File (Ours raw / CE `.PTR`) |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| **`Depth 5, 0x800`** (5 reps) | **`74.8 ms`** | **`217.5 ms`** | `1 906 ms` | **`25.5×` / `8.76×`** | **`277.4 / 293.8 MiB`** | `363.2 / 705.7 MiB` | `83 759` / `79 936` | `6.37 MiB` / `0.92 MiB` |
| **`Depth 5, 0x1000`** (5 reps) | **`308.9 ms`** | `1 929.4 ms` | `1 954 ms` | **`6.33×` / `1.01×`** | `1 233.2 / 1 350.1 MiB` | **`400.6 / 706.1 MiB`** | `3 107 890` / `1 000 000*` | `236.94 MiB` / `36.55 MiB` |
| **`Depth 6, 0x800`** (3 reps) | **`481.2 ms`** | `2 760.5 ms` | `1 938 ms` | **`4.03×` / `0.70×`** | `1 701.8 / 1 874.3 MiB` | **`416.7 / 706.9 MiB`** | `4 360 552` / `1 000 000*` | `365.29 MiB` / `53.06 MiB` |

\* Cheat Engine 7.4 caps its ListView UI display (`lv_count`) at `1 000 000` rows while streaming all discovered
paths into compressed `.PTR` shards (`36.55 MiB` / `53.06 MiB`).

Key takeaways:
* **Practical operating point (`Depth 5, 0x800`)**: `mem_pointer_cli` is **`8.76×` faster end-to-end** (`217.5 ms` vs
  `1 906 ms`), **`25.5×` faster in core solving**, and uses **`23.6%` less peak working set / `58.4%` less peak
  commit** (`293.8 MiB` vs `705.7 MiB`), while already recalling the verified 5-level `Node3D` ground-truth chain.
* **Multi-million-chain regimes (`3.1M–4.4M` chains)**: our Asymmetric MitM solver remains **`4.0×–6.3×` faster**
  than CE's total scan (`308.9–481.2 ms` vs `~1.94 s`), while end-to-end latency and peak RAM become dominated by
  materializing all chains in memory and writing uncompressed `chains.bin` (`237–365 MiB`). CE's streaming compressed
  `.PTR` writer keeps its RAM flat at `~400–417 MiB` — clearly motivating streaming/compressed chain emission as future work.

Data files: `results/bench_godot4_vs_ce.csv` (medians), `results/bench_godot4_vs_ce_runs.csv` (all 13 runs),
figure: `results/figures/fig8_godot4_vs_ce.png/.pdf`. Reproduce with `real_engine_test/run_ce_vs_ours_elevated.ps1`.

## Repository layout

```text
mem-pointer-lab/
├── CMakeLists.txt
├── src/
│   ├── common/        types.h (PointerEdge, PointerChain, SolverConfig, BenchmarkMetrics), profiler.h
│   ├── core/          memory_snapshot, value_scanner, csr_pointer_graph, pointer_solver
│   ├── harness/       sim_harness.h — drives target_sim over pipes (tests + bench)
│   ├── target_sim/    ECS target simulator
│   └── cli/           mem_pointer_cli (main, cli_common, bench)
├── tests/             test_stage2.cpp, test_stage3.cpp
└── scripts/           plot_benchmarks.py, demo_cli_workflow.py, requirements.txt
```

## target_sim

```text
target_sim --depth <3..8> --noise <N> --seed <S> [--session <S>] [--stale <K>]
           [--obfuscation none|xor|affine] [--ballast-mb M] [--soup-mb M] [--out ground_truth.json]
```

* `--seed` fixes the true chain (object sizes, pointer-field offsets, value offset);
  `--session` re-randomises decoys and heap layout while keeping the true chain — a stand-in for
  "the game was restarted".
* `--stale K` adds K stale objects (freed / transient memory) that point at live objects but are
  unreachable from static roots: the dead-end branches that dominate real backward searches.
* Graph objects come from the simulator's own arena allocator, so candidate counts are reproducible
  run to run (the Windows low-fragmentation heap randomises allocation order).
* Interactive commands: `set`, `add`, `sub`, `pos`, `relocate`, `show`, `dump`, `quit`.

## Citation

If you use this codebase, ECS benchmark simulator, or the Godot 4.3 / Cheat Engine 7.4 comparison dataset in academic work, please cite:

```bibtex
@misc{li_2026_mem_pointer_lab_preprint,
  author       = {Siyuan Li},
  title        = {Efficient Dynamic Memory Identification and Multi-Level Pointer Chain Localization for Modern 3D Game Engines via CSR Graphs and Asymmetric Bidirectional Pruning},
  month        = nov,
  year         = 2026,
  publisher    = {Zenodo},
  doi          = {10.5281/zenodo.24587442},
  url          = {https://doi.org/10.5281/zenodo.24587442}
}

@software{li_2026_mem_pointer_lab_software,
  author       = {Siyuan Li},
  title        = {{mem-pointer-lab: Dynamic Memory Data Identification and Multi-Level Pointer Chain Optimization for Modern 3D Game Engines}},
  month        = nov,
  year         = 2026,
  publisher    = {Zenodo},
  version      = {v1.0.0},
  doi          = {10.5281/zenodo.24586921},
  url          = {https://doi.org/10.5281/zenodo.24586921}
}
```
