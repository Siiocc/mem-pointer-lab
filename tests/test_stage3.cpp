// =============================================================================
// tests/test_stage3.cpp —— 阶段三：指针图 + 多级指针链求解 闭环与消融测试
//
//   1. 建图对比：指针提取（标量 vs AVX2 粗筛）+ std::map / CSR(std::sort) / CSR(radix 1T/NT)
//      的耗时与峰值内存；CSR 落盘 / 加载一致性（结构逐字节相等 + 求解结果相等）。
//   2. 求解消融：depth = 3 / 5 / 7 下 Mode 0~3 的耗时、候选链数、Ground Truth 命中；
//      断言 Mode0≡Mode1、Mode2≡Mode3、MitM 单线程≡多线程（集合相等）。结果写 CSV。
//   3. 跨进程重启收敛：3 个独立 target_sim 进程（同 --seed，不同 --session），
//      每个进程先用阶段二数值扫描定位目标，再首轮求解 + 两轮 RescanChains。
//
//   用法：test_stage3 [--noise N] [--soup-mb M] [--timeout-ms T] [--max-offset X] [--reps R] [--skip-build]
// =============================================================================
#include "common/profiler.h"
#include "common/types.h"
#include "core/csr_pointer_graph.h"
#include "core/memory_snapshot.h"
#include "core/pointer_solver.h"
#include "core/value_scanner.h"
#include "test_support.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

using namespace std::chrono_literals;
using mpl::CSRPointerGraph;
using mpl::GraphMetadata;
using mpl::MapPointerGraph;
using mpl::MemorySnapshot;
using mpl::PointerChain;
using mpl::PointerEdge;
using mpl::SolveResult;
using mpl::SolverAlgorithm;
using mpl::SolverConfig;
using mpl_test::Checker;
using mpl_test::GroundTruth;
using mpl_test::Median;

struct Env {
    std::filesystem::path sim_exe;
    std::filesystem::path out_dir;    // CSV / 图文件输出目录（可执行文件同目录）
    std::filesystem::path work_dir;   // ground_truth.json 临时目录
    int noise = 8;
    int stale = 512;                  // 陈旧对象数（死端分支）
    int soup_mb = 64;                 // 建图实验的指针汤规模
    double timeout_ms = 10000.0;
    std::int64_t max_offset = 0x800;  // 靶场对象 <= 0x800 字节，真值偏移必 < 0x800
    int reps = 3;
    unsigned threads = 0;
    bool skip_build = false;
};

// -----------------------------------------------------------------------------
// 一个 target_sim 进程
// -----------------------------------------------------------------------------
class Sim {
public:
    struct Params {
        int depth = 5;
        int noise = 16;
        std::uint64_t seed = 20251127;
        std::uint64_t session = 0;
        int soup_mb = 0;
        int stale = 0;
    };

    Sim(const Env& env, const Params& p, std::string_view tag) : gt_path_(env.work_dir / std::format("gt_{}.json", tag)) {
        std::error_code ec;
        std::filesystem::remove(gt_path_, ec);
        const std::wstring args = std::format(L"--depth {} --noise {} --seed {} --session {} --soup-mb {} --stale {} "
                                              L"--value 100 --value-decoys 32 --obfuscation none --out \"{}\"",
                                              p.depth, p.noise, p.seed, p.session, p.soup_mb, p.stale, gt_path_.wstring());
        std::string err;
        if (!proc_.Launch(env.sim_exe, args, err)) throw std::runtime_error(err);
        if (!proc_.WaitContains("READY pid=", 180s)) throw std::runtime_error("target_sim did not become READY");
    }

    void SetValue(std::int32_t v) {
        if (!proc_.Send(std::format("set {}", v)) || !proc_.WaitContains(std::format("plain={} ", v), 10s)) {
            throw std::runtime_error(std::format("target_sim did not confirm set {}", v));
        }
    }

    [[nodiscard]] MemorySnapshot Capture(unsigned threads = 8) const {
        mpl::SnapshotConfig cfg;
        cfg.thread_count = threads;
        MemorySnapshot snap;
        std::string err;
        if (!MemorySnapshot::Capture(proc_.pid(), cfg, snap, err)) throw std::runtime_error(err);
        return snap;
    }

    [[nodiscard]] GroundTruth Truth() const {
        auto gt = mpl_test::LoadGroundTruth(gt_path_);
        if (!gt) throw std::runtime_error("cannot parse " + gt_path_.string());
        return *gt;
    }

    [[nodiscard]] DWORD pid() const noexcept { return proc_.pid(); }

private:
    std::filesystem::path gt_path_;
    mpl_test::TargetProcess proc_;
};

SolverConfig MakeConfig(const Env& env, SolverAlgorithm algo, int max_depth, unsigned threads,
                        const std::string& module) {
    SolverConfig c = SolverConfig::For(algo);
    c.max_depth = max_depth;
    c.max_offset = env.max_offset;
    c.timeout_ms = env.timeout_ms;
    c.root_modules = {module};
    c.k_fwd = 2;
    if (algo == SolverAlgorithm::kAsymmetricMitM) c.threads = threads;
    return c;
}

std::string Mib(std::size_t bytes) { return std::format("{:.1f}", static_cast<double>(bytes) / (1024.0 * 1024.0)); }

// -----------------------------------------------------------------------------
// 1. 建图对比
// -----------------------------------------------------------------------------
void RunBuildBench(const Env& env, Checker& chk) {
    std::cout << std::format("\n=== 1. pointer graph construction (depth 7, noise {}, stale {}, pointer soup {} MiB) ===\n",
                             env.noise, env.stale, env.soup_mb);
    Sim sim(env, Sim::Params{7, env.noise, 20251127, 0, env.soup_mb, env.stale}, "build");
    const MemorySnapshot snap = sim.Capture(env.threads);
    const GroundTruth gt = sim.Truth();
    std::cout << std::format("  snapshot: {} regions, {:.1f} MiB, {:.1f} ms; root modules = {}\n",
                             snap.stats().region_count, snap.stats().total_mib(), snap.stats().total_ms, gt.module);

    // ---- 指针提取：标量 vs AVX2 -------------------------------------------
    std::cout << "\n extractor        | threads |  words (M) | coarse pass | non-ptr rejected | edges     | median ms | GiB/s\n";
    std::cout << "------------------+---------+------------+-------------+------------------+-----------+-----------+-------\n";
    std::vector<PointerEdge> edges;
    std::vector<PointerEdge> scalar_edges;
    for (const bool avx : {false, true}) {
        for (const unsigned t : {1u, env.threads}) {
            std::vector<double> ms;
            mpl::ExtractStats st;
            std::vector<PointerEdge> e;
            for (int r = 0; r < env.reps; ++r) {
                e = mpl::ExtractPointerEdges(snap, mpl::ExtractConfig{avx, t}, &st);
                ms.push_back(st.elapsed_ms);
            }
            const double med = Median(ms);
            const double gib = static_cast<double>(st.words_scanned * 8) / (1024.0 * 1024.0 * 1024.0) / (med / 1000.0);
            std::cout << std::format(" {:<16} | {:>7} | {:>10.2f} | {:>10.3f}% | {:>15.4f}% | {:>9} | {:>9.2f} | {:>5.2f}\n",
                                     avx ? "AVX2 + bsearch" : "scalar + bsearch", st.threads,
                                     static_cast<double>(st.words_scanned) / 1e6,
                                     100.0 * (1.0 - st.coarse_reject_ratio()), 100.0 * st.non_pointer_reject_ratio(),
                                     st.edges, med, gib);
            if (!avx && t == 1) scalar_edges = e;
            if (avx && t == env.threads) edges = std::move(e);
        }
    }
    chk.Check(edges == scalar_edges, std::format("AVX2 and scalar extraction yield identical edge lists ({} edges)", edges.size()));
    chk.Check(std::is_sorted(edges.begin(), edges.end(),
                             [](const PointerEdge& a, const PointerEdge& b) { return a.src_addr < b.src_addr; }),
              "extracted edges are ordered by src_addr");
    {
        mpl::ExtractStats st;
        (void)mpl::ExtractPointerEdges(snap, mpl::ExtractConfig{true, env.threads}, &st);
        chk.Check(st.non_pointer_reject_ratio() >= 0.95,
                  std::format("AVX2 coarse range filter rejects {:.4f}% of non-pointer words (>= 95%)",
                              100.0 * st.non_pointer_reject_ratio()));
    }

    // ---- 建图 ---------------------------------------------------------------
    const GraphMetadata meta = GraphMetadata::FromSnapshot(snap);
    std::cout << "\n structure            | threads | build ms | sort ms | peak +MiB | struct MiB | edges     | static roots\n";
    std::cout << "----------------------+---------+----------+---------+-----------+------------+-----------+-------------\n";
    auto print_row = [](std::string_view name, const mpl::GraphBuildStats& s, const mpl::prof::PhaseMeasurement& m) {
        std::cout << std::format(" {:<20} | {:>7} | {:>8.1f} | {:>7.1f} | {:>9.1f} | {:>10} | {:>9} | {:>11}\n", name,
                                 s.threads, s.total_ms, s.sort_ms, m.peak_delta_mib, Mib(s.structure_bytes), s.edges,
                                 s.static_slots);
    };

    std::size_t map_keys = 0;
    std::uint64_t map_static = 0;
    {
        mpl::GraphBuildStats st;
        std::optional<MapPointerGraph> g;
        const auto m = mpl::prof::MeasurePhase([&] { g.emplace(MapPointerGraph::Build(edges, meta, &st)); });
        print_row("std::map<dst,vec>", st, m);
        map_keys = g->key_count();
        map_static = st.static_slots;
    }

    CSRPointerGraph reference;
    std::vector<CSRPointerGraph> variants;
    struct Variant {
        std::string_view name;
        mpl::EdgeSortAlgorithm sort;
        unsigned threads;
    };
    for (const Variant v : {Variant{"CSR + std::sort", mpl::EdgeSortAlgorithm::kStdSort, 1},
                            Variant{"CSR + radix (1T)", mpl::EdgeSortAlgorithm::kRadix, 1},
                            Variant{"CSR + radix (NT)", mpl::EdgeSortAlgorithm::kRadix, env.threads}}) {
        std::vector<double> ms;
        std::vector<double> sort_ms;
        mpl::GraphBuildStats st;
        mpl::prof::PhaseMeasurement m;
        CSRPointerGraph g;
        for (int r = 0; r < env.reps; ++r) {
            std::vector<PointerEdge> copy = edges;  // 复制不计入建图时间 / 内存
            m = mpl::prof::MeasurePhase(
                [&] { g = CSRPointerGraph::Build(std::move(copy), meta, mpl::CsrBuildConfig{v.sort, v.threads}, &st); });
            ms.push_back(st.total_ms);
            sort_ms.push_back(st.sort_ms);
        }
        st.total_ms = Median(ms);
        st.sort_ms = Median(sort_ms);
        print_row(v.name, st, m);
        variants.push_back(std::move(g));
    }
    chk.Check(variants[0] == variants[1] && variants[1] == variants[2],
              "std::sort and radix sort (1T / NT) produce byte-identical CSR arrays");
    reference = std::move(variants[2]);
    std::vector<std::uint64_t> unique_dst;
    for (const PointerEdge& e : reference.reverse()) {
        if (unique_dst.empty() || unique_dst.back() != e.dst_addr) unique_dst.push_back(e.dst_addr);
    }
    chk.Check(map_keys == unique_dst.size() && map_static == reference.static_slots().size(),
              std::format("std::map and CSR agree on distinct targets ({}) and static roots ({})", map_keys, map_static));

    // ---- 范围查询正确性（与暴力扫描对照） -----------------------------------
    {
        bool ok = true;
        std::uint64_t x = 0x9E3779B97F4A7C15ull;
        const auto& rev = reference.reverse();
        for (int i = 0; i < 2000 && ok && !rev.empty(); ++i) {
            x ^= x << 13;
            x ^= x >> 7;
            x ^= x << 17;
            const std::uint64_t center = rev[x % rev.size()].dst_addr;
            const std::uint64_t lo = center - (x >> 40) % 0x2000;
            const std::uint64_t hi = lo + (x >> 20) % 0x2000;
            const auto span = reference.RangeQueryRev(lo, hi);
            const auto first = std::lower_bound(rev.begin(), rev.end(), lo,
                                                [](const PointerEdge& e, std::uint64_t v) { return e.dst_addr < v; });
            const auto last = std::upper_bound(rev.begin(), rev.end(), hi,
                                               [](std::uint64_t v, const PointerEdge& e) { return v < e.dst_addr; });
            ok = span.size() == static_cast<std::size_t>(last - first) && (span.empty() || span.data() == &*first);
        }
        chk.Check(ok, "CSR page-indexed RangeQueryRev matches plain binary search on 2000 random ranges");
    }

    // ---- 落盘 / 加载 ---------------------------------------------------------
    const std::filesystem::path file = env.out_dir / "stage3_graph.mplg";
    std::string err;
    const mpl::prof::Stopwatch save_sw;
    const bool saved = reference.SaveToFile(file, err);
    const double save_ms = save_sw.ElapsedMs();
    CSRPointerGraph loaded;
    const mpl::prof::Stopwatch load_sw;
    const bool load_ok = saved && CSRPointerGraph::LoadFromFile(file, loaded, err);
    const double load_ms = load_sw.ElapsedMs();
    std::error_code ec;
    const auto file_size = std::filesystem::file_size(file, ec);
    std::cout << std::format("\n  SaveToFile {:.1f} ms, LoadFromFile {:.1f} ms, file {} MiB ({})\n", save_ms, load_ms,
                             Mib(static_cast<std::size_t>(file_size)), file.string());
    chk.Check(saved && load_ok, "graph saved and reloaded" + (err.empty() ? std::string() : " (" + err + ")"));
    chk.Check(load_ok && loaded == reference, "reloaded graph equals the in-memory graph (modules, roots, both edge arrays)");

    // 依据真值链的前 5 级（深度 5 的子问题）验证：加载后的图与内存图求解结果逐条一致
    PointerChain probe = gt.chain;
    std::uint64_t probe_target = 0;
    {
        // 链 [m+o0 -> o1..o6] 的前缀 [m+o0 -> o1..o4, x] 终点是第 6 级槽位：用快照解出该槽位作为子问题目标
        PointerChain prefix = gt.chain;
        prefix.offsets.resize(5);
        probe_target = mpl::ResolveChain(prefix, snap).value_or(0);
        probe = prefix;
    }
    SolverConfig cfg = MakeConfig(env, SolverAlgorithm::kAsymmetricMitM, 5, env.threads, gt.module);
    cfg.timeout_ms = 0.0;
    const SolveResult a = mpl::PointerSolver(cfg).Solve(reference, probe_target);
    const SolveResult b = mpl::PointerSolver(cfg).Solve(loaded, probe_target);
    chk.Check(a.stats.status == mpl::SolveStatus::kComplete && a.SameChainSet(b) && b.Contains(probe, loaded.meta()),
              std::format("MitM (depth 5) on the reloaded graph reproduces all {} chains incl. the true prefix chain",
                          b.size()));

    // 损坏检测
    {
        std::fstream f(file, std::ios::in | std::ios::out | std::ios::binary);
        f.seekp(static_cast<std::streamoff>(file_size / 2));
        const char flip = 0x5A;
        f.write(&flip, 1);
    }
    CSRPointerGraph broken;
    std::string broken_err;
    const bool broken_loaded = CSRPointerGraph::LoadFromFile(file, broken, broken_err);
    chk.Check(!broken_loaded, "a corrupted graph file is rejected (" + broken_err + ")");
    std::filesystem::remove(file, ec);
}

// -----------------------------------------------------------------------------
// 2. 求解消融
// -----------------------------------------------------------------------------
struct ModeRun {
    std::string label;
    SolverAlgorithm algorithm;
    unsigned threads;
};

void RunAblation(const Env& env, Checker& chk) {
    std::cout << std::format("\n=== 2. solver ablation (noise {}, stale {}, max_offset 0x{:X}, timeout {:.0f} ms, k_fwd 2) ===\n",
                             env.noise, env.stale, env.max_offset, env.timeout_ms);
    const std::filesystem::path csv_path = env.out_dir / "stage3_ablation.csv";
    std::ofstream csv(csv_path, std::ios::trunc);
    csv << mpl::BenchmarkMetrics::CsvHeader() << '\n';

    std::cout << " depth | mode                 | thr | build ms | search ms | peak MiB |     chains | expansions | "
                 "pruned(a/c) | memo hits | status  | GT\n";
    std::cout << "-------+----------------------+-----+----------+-----------+----------+------------+------------+-"
                 "------------+-----------+---------+-----\n";

    const std::vector<ModeRun> modes = {
        {"BaselineMapDFS", SolverAlgorithm::kBaselineMapDFS, 1},
        {"CSRBwdOnly", SolverAlgorithm::kCSRBwdOnly, 1},
        {"CSRBwdPruned", SolverAlgorithm::kCSRBwdPruned, 1},
        {"AsymmetricMitM", SolverAlgorithm::kAsymmetricMitM, 1},
        {"AsymmetricMitM", SolverAlgorithm::kAsymmetricMitM, env.threads},
    };

    for (const int depth : {3, 5, 7}) {
        Sim sim(env, Sim::Params{depth, env.noise, 20251127, 0, 0, env.stale}, std::format("abl{}", depth));
        const MemorySnapshot snap = sim.Capture(env.threads);
        const GroundTruth gt = sim.Truth();
        mpl::ExtractStats xs;
        const std::vector<PointerEdge> edges = mpl::ExtractPointerEdges(snap, mpl::ExtractConfig{true, env.threads}, &xs);
        const GraphMetadata meta = GraphMetadata::FromSnapshot(snap);

        std::vector<SolveResult> results;
        for (const ModeRun& mr : modes) {
            const SolverConfig cfg = MakeConfig(env, mr.algorithm, depth, mr.threads, gt.module);
            SolveResult res;
            mpl::GraphBuildStats bs;
            bool hit = false;
            const auto m = mpl::prof::MeasurePhase([&] {
                if (mr.algorithm == SolverAlgorithm::kBaselineMapDFS) {
                    const MapPointerGraph g = MapPointerGraph::Build(edges, meta, &bs);
                    res = mpl::PointerSolver(cfg).Solve(g, gt.target);
                    hit = res.Contains(gt.chain, g.meta());
                } else {
                    const CSRPointerGraph g = CSRPointerGraph::Build(edges, meta, mpl::CsrBuildConfig{}, &bs);
                    res = mpl::PointerSolver(cfg).Solve(g, gt.target);
                    hit = res.Contains(gt.chain, g.meta());
                }
            });
            const bool complete = res.stats.status == mpl::SolveStatus::kComplete;
            std::cout << std::format(
                " {:>5} | {:<20} | {:>3} | {:>8.1f} | {:>9.1f} | {:>8.1f} | {:>10} | {:>10} | {:>5}/{:<5} | {:>9} | {:<7} | {}\n",
                depth, mr.label, res.stats.threads, xs.elapsed_ms + bs.total_ms, res.stats.elapsed_ms,
                m.peak_delta_mib, res.size(), res.stats.expansions, res.stats.pruned_alignment,
                res.stats.pruned_cycle, res.stats.memo_hits, mpl::ToString(res.stats.status),
                complete ? (hit ? "HIT" : "MISS") : "n/a");
            if (mr.algorithm == SolverAlgorithm::kAsymmetricMitM && mr.threads != 1) {
                std::cout << std::format("       |   fwd frontier: {} nodes from {} roots, k_eff={}, bwd depth={}, {:.2f} ms\n",
                                         res.stats.fwd_nodes, res.stats.root_count, res.stats.k_fwd_effective,
                                         res.stats.bwd_depth, res.stats.fwd_build_ms);
            }

            mpl::BenchmarkMetrics bm;
            bm.mode = mr.threads == 1 || mr.algorithm != SolverAlgorithm::kAsymmetricMitM
                          ? mr.label
                          : mr.label + "-mt";
            bm.depth = depth;
            bm.threads = res.stats.threads;
            bm.snapshot_ms = snap.stats().total_ms;
            bm.graph_build_ms = xs.elapsed_ms + bs.total_ms;
            bm.search_ms = res.stats.elapsed_ms;
            bm.peak_memory_mb = m.peak_delta_mib;
            bm.total_candidates = res.size();
            bm.ground_truth_hit = complete && hit;
            bm.status = std::string(mpl::ToString(res.stats.status));
            csv << bm.ToCsvRow() << '\n';

            if (complete) {
                chk.Check(hit, std::format("depth {} {} ({}T) recalls the ground-truth chain", depth, mr.label,
                                           res.stats.threads));
            }
            results.push_back(std::move(res));
        }

        auto done = [&](std::size_t i) { return results[i].stats.status == mpl::SolveStatus::kComplete; };
        if (done(0) && done(1)) {
            chk.Check(results[0].SameChainSet(results[1]),
                      std::format("depth {}: BaselineMapDFS == CSRBwdOnly (identical chain sets)", depth));
        }
        if (done(2) && done(3) && done(4)) {
            chk.Check(results[2].SameChainSet(results[3]) && results[2].SameChainSet(results[4]),
                      std::format("depth {}: CSRBwdPruned == AsymmetricMitM (1T) == AsymmetricMitM (NT)", depth));
        }
        if (done(1) && done(2)) {
            chk.Check(results[2].IsSubsetOf(results[1]),
                      std::format("depth {}: pruned chain set is a subset of the unpruned set", depth));
        }
    }
    std::cout << "  CSV written to " << csv_path.string() << '\n';
}

// -----------------------------------------------------------------------------
// 3. 跨进程重启收敛
// -----------------------------------------------------------------------------
struct Located {
    std::uint64_t target = 0;
    std::size_t candidates = 0;
    MemorySnapshot snap;
};

Located LocateByValueScan(Sim& sim, unsigned threads) {
    const mpl::ValueScanner scanner;
    Located out;
    MemorySnapshot s1 = sim.Capture(threads);
    auto r = scanner.FirstScanExact(s1, std::int32_t{100});
    sim.SetValue(250);
    MemorySnapshot s2 = sim.Capture(threads);
    r = scanner.NextScanExact(s2, r.addresses, std::int32_t{250});
    sim.SetValue(220);
    out.snap = sim.Capture(threads);
    r = scanner.NextScanExact(out.snap, r.addresses, std::int32_t{220});
    out.candidates = r.size();
    out.target = r.size() == 1 ? r.addresses.front() : 0;
    return out;
}

void RunRescan(const Env& env, Checker& chk) {
    constexpr int kDepth = 5;
    constexpr int kSolveDepth = kDepth;
    std::cout << std::format("\n=== 3. cross-process restart convergence (target depth {}, solver max_depth {}) ===\n",
                             kDepth, kSolveDepth);

    std::vector<PointerChain> chains;
    std::vector<std::size_t> history;
    std::string first_gt_text;
    for (int run = 1; run <= 3; ++run) {
        Sim sim(env, Sim::Params{kDepth, env.noise, 20251127, static_cast<std::uint64_t>(run), 0, env.stale},
                std::format("rescan{}", run));
        Located loc = LocateByValueScan(sim, env.threads);
        const GroundTruth gt = sim.Truth();
        const mpl::ModuleInfo* mod = loc.snap.FindModuleByName(gt.module);
        std::cout << std::format("  process {} (pid {}, --session {}): module base {}, target {} "
                                 "(value scan 100->250->220: {} candidate)\n",
                                 run, sim.pid(), run, mpl::FormatAddress(mod ? mod->base : 0),
                                 mpl::FormatAddress(loc.target), loc.candidates);
        chk.Check(loc.target == gt.target, std::format("process {}: value scan locates the ground-truth address", run));
        if (run == 1) {
            first_gt_text = gt.chain_text;
        } else {
            chk.Check(gt.chain_text == first_gt_text, std::format("process {}: same --seed gives the same true chain", run));
        }

        if (run == 1) {
            const std::vector<PointerEdge> edges = mpl::ExtractPointerEdges(loc.snap, mpl::ExtractConfig{true, env.threads});
            const CSRPointerGraph g =
                CSRPointerGraph::Build(edges, GraphMetadata::FromSnapshot(loc.snap), mpl::CsrBuildConfig{});
            SolverConfig cfg = MakeConfig(env, SolverAlgorithm::kAsymmetricMitM, kSolveDepth, env.threads, gt.module);
            cfg.timeout_ms = 0.0;
            const SolveResult res = mpl::PointerSolver(cfg).Solve(g, loc.target);
            chains = res.ToPointerChains(g.meta());
            std::cout << std::format("    initial MitM solve: {} chains in {:.1f} ms\n", chains.size(), res.stats.elapsed_ms);
        } else {
            const mpl::RescanResult rr = mpl::RescanChains(chains, loc.snap, loc.target, env.threads);
            std::cout << std::format("    RescanChains: {} -> {} alive ({} broken deref, {} wrong target, {} module missing) "
                                     "in {:.2f} ms\n",
                                     rr.stats.input, rr.stats.alive, rr.stats.broken_deref, rr.stats.wrong_target,
                                     rr.stats.module_missing, rr.stats.elapsed_ms);
            chains = rr.alive;
        }
        history.push_back(chains.size());
        const bool alive = std::find(chains.begin(), chains.end(), gt.chain) != chains.end();
        chk.Check(alive, std::format("process {}: ground-truth chain {} survives", run, gt.chain.ToString()));
    }

    std::cout << std::format("  convergence: {} -> {} -> {}\n", history[0], history[1], history[2]);
    std::cout << "  surviving chains:\n";
    for (std::size_t i = 0; i < std::min<std::size_t>(chains.size(), 10); ++i) {
        std::cout << "    " << chains[i].ToString() << '\n';
    }
    chk.Check(history[2] <= history[1] && history[1] <= history[0], "candidate count is monotonically non-increasing");
}

}  // namespace

int main(int argc, char** argv) {
    ::SetConsoleOutputCP(CP_UTF8);
    Env env;
    env.threads = std::max(1u, std::thread::hardware_concurrency());
    for (int i = 1; i < argc; ++i) {
        const std::string_view a = argv[i];
        auto next = [&]() -> const char* { return i + 1 < argc ? argv[++i] : "0"; };
        if (a == "--noise") {
            env.noise = std::atoi(next());
        } else if (a == "--stale") {
            env.stale = std::atoi(next());
        } else if (a == "--soup-mb") {
            env.soup_mb = std::atoi(next());
        } else if (a == "--timeout-ms") {
            env.timeout_ms = std::atof(next());
        } else if (a == "--max-offset") {
            env.max_offset = std::strtoll(next(), nullptr, 0);
        } else if (a == "--reps") {
            env.reps = std::max(1, std::atoi(next()));
        } else if (a == "--skip-build") {
            env.skip_build = true;
        } else {
            std::cerr << "usage: test_stage3 [--noise N] [--stale K] [--soup-mb M] [--timeout-ms T] [--max-offset X] [--reps R] "
                         "[--skip-build]\n";
            return 2;
        }
    }

    wchar_t self[MAX_PATH]{};
    ::GetModuleFileNameW(nullptr, self, MAX_PATH);
    env.out_dir = std::filesystem::path(self).parent_path();
    env.sim_exe = env.out_dir / L"target_sim.exe";
    if (!std::filesystem::exists(env.sim_exe)) {
        std::cerr << "error: target_sim.exe not found next to test_stage3.exe\n";
        return 2;
    }
    env.work_dir = std::filesystem::temp_directory_path() / L"mpl_stage3";
    std::filesystem::create_directories(env.work_dir);

    std::cout << "mem-pointer-lab :: test_stage3\n";
    std::cout << std::format("  host threads : {}\n", env.threads);

    Checker chk;
    try {
        if (!env.skip_build) RunBuildBench(env, chk);
        RunAblation(env, chk);
        RunRescan(env, chk);
    } catch (const std::exception& e) {
        chk.Check(false, std::string("exception: ") + e.what());
    }

    std::cout << std::format("\n=== summary ===\n  checks: {} passed, {} failed\n", chk.passed(), chk.failed());
    std::cout << (chk.failed() == 0 ? "RESULT: PASS\n" : "RESULT: FAIL\n");
    return chk.failed() == 0 ? 0 : 1;
}
