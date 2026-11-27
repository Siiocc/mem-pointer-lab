// =============================================================================
// cli/bench.cpp —— 论文第 5 章全量实验
//
//   bench_snapshot_threads.csv   快照并发度：1/2/4/8/16 线程读取耗时与吞吐
//   bench_scanner_simd.csv       数值扫描：标量 vs AVX2（exact×4 / xor-diff / affine-ratio）
//   bench_pointer_extract.csv    指针提取：标量 vs AVX2 粗筛，单线程 vs 多线程
//   bench_graph_build.csv        建图：std::map / CSR+std::sort / CSR+radix 1T / NT
//   bench_solver_ablation.csv    求解消融：depth 3/5/7 × Mode 0~3（+ MitM 多线程）
//   bench_kfwd_sensitivity.csv   非对称划分：depth 7 下 k_fwd = 0..5
//   bench_rescan_convergence.csv 4 次独立进程重启的候选链收敛
//
//   所有计时取 reps 次中位数（单次超过 5 s 的配置自动降为 3 次，超时配置只跑 1 次）。
// =============================================================================
#include "cli/bench.h"

#include "core/csr_pointer_graph.h"
#include "core/memory_snapshot.h"
#include "core/pointer_solver.h"
#include "core/value_scanner.h"
#include "harness/sim_harness.h"

#include <algorithm>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace mpl::cli {
namespace {

namespace fs = std::filesystem;
using namespace std::chrono_literals;
using harness::GroundTruth;
using harness::Median;

struct BenchEnv {
    fs::path sim_exe;
    fs::path out_dir;
    fs::path work_dir;
    int reps = 5;
    double timeout_ms = 30000.0;
    int noise = 8;
    int stale = 512;
    int ballast_mb = 256;
    int soup_mb = 64;
    std::int64_t max_offset = 0x800;
    unsigned threads = 1;
    int gt_misses = 0;
};

// -----------------------------------------------------------------------------
// 靶场进程
// -----------------------------------------------------------------------------
struct SimParams {
    int depth = 5;
    int noise = 8;
    std::uint64_t session = 0;
    int stale = 0;
    int soup_mb = 0;
    int ballast_mb = 0;
};

class Sim {
public:
    Sim(const BenchEnv& env, const SimParams& p, std::string_view tag)
        : gt_path_(env.work_dir / std::format("gt_{}.json", tag)) {
        std::error_code ec;
        fs::remove(gt_path_, ec);
        const std::wstring args = std::format(
            L"--depth {} --noise {} --seed 20251127 --session {} --stale {} --soup-mb {} --ballast-mb {} --value 100 "
            L"--value-decoys 32 --obfuscation none --out \"{}\"",
            p.depth, p.noise, p.session, p.stale, p.soup_mb, p.ballast_mb, gt_path_.wstring());
        std::string err;
        if (!proc_.Launch(env.sim_exe, args, err)) throw std::runtime_error(err);
        if (!proc_.WaitContains("READY pid=", 180s)) throw std::runtime_error("target_sim did not become READY");
    }

    void SetValue(std::int32_t v) {
        if (!proc_.Send(std::format("set {}", v)) || !proc_.WaitContains(std::format("plain={} ", v), 10s)) {
            throw std::runtime_error(std::format("target_sim did not confirm set {}", v));
        }
    }

    [[nodiscard]] MemorySnapshot Capture(unsigned threads) const { return CaptureSnapshot(proc_.pid(), threads, false); }

    [[nodiscard]] GroundTruth Truth() const {
        auto gt = harness::LoadGroundTruth(gt_path_);
        if (!gt) throw std::runtime_error("cannot parse " + gt_path_.string());
        return *gt;
    }

    [[nodiscard]] std::uint32_t pid() const noexcept { return proc_.pid(); }

private:
    fs::path gt_path_;
    harness::TargetProcess proc_;
};

class Csv {
public:
    Csv(const fs::path& path, std::string_view header) : path_(path), f_(path, std::ios::trunc) {
        if (!f_) throw std::runtime_error("cannot write " + path.string());
        f_ << header << '\n';
    }
    void Row(const std::string& row) {
        f_ << row << '\n';
        f_.flush();
    }

private:
    fs::path path_;
    std::ofstream f_;
};

void Section(std::string_view title) { std::cout << "\n=== " << title << " ===\n"; }

int AdaptiveReps(const BenchEnv& env, double first_ms) { return first_ms > 5000.0 ? std::min(env.reps, 3) : env.reps; }

// -----------------------------------------------------------------------------
// 1 + 2. 快照并发度 / 数值扫描 SIMD
// -----------------------------------------------------------------------------
void ExpSnapshotAndScanner(const BenchEnv& env) {
    Section(std::format("snapshot concurrency + scanner SIMD (target ballast {} MiB)", env.ballast_mb));
    Sim sim(env, SimParams{5, env.noise, 0, 0, 0, env.ballast_mb}, "snap");

    Csv csv(env.out_dir / "bench_snapshot_threads.csv",
            "threads,regions,chunks,mib,alloc_ms,read_ms,total_ms,read_mib_s,speedup");
    { const MemorySnapshot warm = sim.Capture(8); }
    double base = 0.0;
    std::cout << " threads |  MiB   | read ms | total ms | read MiB/s | speedup\n";
    for (const unsigned t : {1u, 2u, 4u, 8u, 16u}) {
        std::vector<double> alloc, read, total;
        SnapshotStats st;
        for (int r = 0; r < env.reps; ++r) {
            const MemorySnapshot s = sim.Capture(t);
            st = s.stats();
            alloc.push_back(st.alloc_ms);
            read.push_back(st.read_ms);
            total.push_back(st.total_ms);
        }
        const double rd = Median(read);
        if (t == 1) base = rd;
        const double tput = st.total_mib() / (rd / 1000.0);
        csv.Row(std::format("{},{},{},{:.2f},{:.3f},{:.3f},{:.3f},{:.1f},{:.3f}", t, st.region_count, st.chunk_count,
                            st.total_mib(), Median(alloc), rd, Median(total), tput, base / rd));
        std::cout << std::format(" {:>7} | {:>6.1f} | {:>7.2f} | {:>8.2f} | {:>10.1f} | {:>6.2f}x\n", t, st.total_mib(),
                                 rd, Median(total), tput, base / rd);
    }

    Csv scsv(env.out_dir / "bench_scanner_simd.csv",
             "kernel,snapshots,bytes_scanned,scalar_ms,avx2_ms,speedup,scalar_gib_s,avx2_gib_s,candidates,identical");
    const MemorySnapshot s1 = sim.Capture(env.threads);
    sim.SetValue(250);
    const MemorySnapshot s2 = sim.Capture(env.threads);
    sim.SetValue(220);
    const MemorySnapshot s3 = sim.Capture(env.threads);
    const ValueScanner avx(ScanConfig{ScanBackend::kAvx2, 0});
    const ValueScanner scalar(ScanConfig{ScanBackend::kScalar, 0});
    struct Kernel {
        std::string_view name;
        int snapshots;
        std::function<ScanResult(const ValueScanner&)> run;
    };
    const std::vector<Kernel> kernels = {
        {"exact-i32", 1, [&](const ValueScanner& v) { return v.FirstScanExact(s1, std::int32_t{100}); }},
        {"exact-i64", 1, [&](const ValueScanner& v) { return v.FirstScanExact(s1, std::int64_t{100}); }},
        {"exact-f32", 1, [&](const ValueScanner& v) { return v.FirstScanExact(s1, 1.5f); }},
        {"exact-f64", 1, [&](const ValueScanner& v) { return v.FirstScanExact(s1, 1.5); }},
        {"xor-diff-u32", 2, [&](const ValueScanner& v) { return v.XorDiffScan(s1, s2, 100, 250); }},
        {"affine-ratio-u32", 3, [&](const ValueScanner& v) { return v.AffineRatioScan(s1, s2, s3, 100, 250, 220); }},
    };
    std::cout << " kernel            | scalar ms | avx2 ms | speedup | avx2 GiB/s\n";
    for (const Kernel& k : kernels) {
        std::vector<double> ts, tv;
        ScanResult rs, rv;
        for (int r = 0; r < env.reps; ++r) {
            rs = k.run(scalar);
            ts.push_back(rs.stats.elapsed_ms);
            rv = k.run(avx);
            tv.push_back(rv.stats.elapsed_ms);
        }
        const double ms_s = Median(ts);
        const double ms_v = Median(tv);
        const double gib = static_cast<double>(rv.stats.bytes_scanned) / (1024.0 * 1024.0 * 1024.0);
        scsv.Row(std::format("{},{},{},{:.3f},{:.3f},{:.3f},{:.3f},{:.3f},{},{}", k.name, k.snapshots,
                             rv.stats.bytes_scanned, ms_s, ms_v, ms_s / ms_v, gib / (ms_s / 1000.0),
                             gib / (ms_v / 1000.0), rv.size(), rs.addresses == rv.addresses ? 1 : 0));
        std::cout << std::format(" {:<17} | {:>9.2f} | {:>7.2f} | {:>6.2f}x | {:>10.2f}\n", k.name, ms_s, ms_v,
                                 ms_s / ms_v, gib / (ms_v / 1000.0));
    }
}

// -----------------------------------------------------------------------------
// 3. 指针提取 + 建图
// -----------------------------------------------------------------------------
void ExpGraphBuild(const BenchEnv& env) {
    Section(std::format("pointer extraction + graph construction (soup {} MiB, stale {})", env.soup_mb, env.stale));
    Sim sim(env, SimParams{7, env.noise, 0, env.stale, env.soup_mb, 0}, "graph");
    const MemorySnapshot snap = sim.Capture(env.threads);

    Csv xcsv(env.out_dir / "bench_pointer_extract.csv",
             "extractor,threads,words,coarse_pass_ratio,non_pointer_reject_ratio,edges,median_ms,gib_s");
    std::vector<PointerEdge> edges;
    for (const bool use_avx : {false, true}) {
        for (const unsigned t : {1u, env.threads}) {
            std::vector<double> ms;
            ExtractStats st;
            for (int r = 0; r < env.reps; ++r) {
                std::vector<PointerEdge> e = ExtractPointerEdges(snap, ExtractConfig{use_avx, t}, &st);
                ms.push_back(st.elapsed_ms);
                if (use_avx && t == env.threads) edges = std::move(e);
            }
            const double med = Median(ms);
            const double gib = static_cast<double>(st.words_scanned * 8) / (1024.0 * 1024.0 * 1024.0) / (med / 1000.0);
            xcsv.Row(std::format("{},{},{},{:.6f},{:.6f},{},{:.3f},{:.3f}", use_avx ? "avx2" : "scalar", st.threads,
                                 st.words_scanned, 1.0 - st.coarse_reject_ratio(), st.non_pointer_reject_ratio(),
                                 st.edges, med, gib));
        }
    }

    const GraphMetadata meta = GraphMetadata::FromSnapshot(snap);
    Csv csv(env.out_dir / "bench_graph_build.csv",
            "structure,sort,threads,edges,static_roots,build_ms,sort_ms,peak_mib,structure_mib");
    std::cout << std::format("  {} edges\n structure            | build ms | peak +MiB | struct MiB\n", edges.size());
    auto emit = [&](std::string_view name, std::string_view sort, unsigned threads, const std::vector<double>& build,
                    const std::vector<double>& sort_ms, const std::vector<double>& peak, const GraphBuildStats& st) {
        const double mib = static_cast<double>(st.structure_bytes) / (1024.0 * 1024.0);
        csv.Row(std::format("{},{},{},{},{},{:.3f},{:.3f},{:.2f},{:.2f}", name, sort, threads, st.edges,
                            st.static_slots, Median(build), Median(sort_ms), Median(peak), mib));
        std::cout << std::format(" {:<20} | {:>8.1f} | {:>9.1f} | {:>10.1f}\n",
                                 std::format("{} {}", name, sort), Median(build), Median(peak), mib);
    };
    {
        std::vector<double> build, peak;
        GraphBuildStats st;
        for (int r = 0; r < env.reps; ++r) {
            std::optional<MapPointerGraph> g;
            const auto m = prof::MeasurePhase([&] { g.emplace(MapPointerGraph::Build(edges, meta, &st)); });
            build.push_back(st.total_ms);
            peak.push_back(m.peak_delta_mib);
        }
        emit("std::map", "-", 1, build, build, peak, st);
    }
    struct Variant {
        EdgeSortAlgorithm sort;
        unsigned threads;
    };
    for (const Variant v : {Variant{EdgeSortAlgorithm::kStdSort, 1}, Variant{EdgeSortAlgorithm::kRadix, 1},
                            Variant{EdgeSortAlgorithm::kRadix, env.threads}}) {
        std::vector<double> build, sort_ms, peak;
        GraphBuildStats st;
        for (int r = 0; r < env.reps; ++r) {
            std::vector<PointerEdge> copy = edges;
            const auto m = prof::MeasurePhase(
                [&] { (void)CSRPointerGraph::Build(std::move(copy), meta, CsrBuildConfig{v.sort, v.threads}, &st); });
            build.push_back(st.total_ms);
            sort_ms.push_back(st.sort_ms);
            peak.push_back(m.peak_delta_mib);
        }
        emit("CSR", ToString(v.sort), st.threads, build, sort_ms, peak, st);
    }
}

// -----------------------------------------------------------------------------
// 4. 求解消融（保留 depth 7 的图供 k_fwd 实验使用）
// -----------------------------------------------------------------------------
struct DepthCase {
    GroundTruth gt;
    std::vector<PointerEdge> edges;
    GraphMetadata meta;
};

SolverConfig MakeConfig(const BenchEnv& env, SolverAlgorithm algo, int depth, unsigned threads, const GroundTruth& gt) {
    SolverConfig c = SolverConfig::For(algo);
    c.max_depth = depth;
    c.max_offset = env.max_offset;
    c.timeout_ms = env.timeout_ms;
    c.root_modules = {gt.module};
    c.k_fwd = 2;
    if (algo == SolverAlgorithm::kAsymmetricMitM) c.threads = threads;
    return c;
}

DepthCase ExpAblation(BenchEnv& env) {
    Section(std::format("solver ablation (noise {}, stale {}, max_offset 0x{:X}, timeout {:.0f} ms)", env.noise,
                        env.stale, env.max_offset, env.timeout_ms));
    Csv csv(env.out_dir / "bench_solver_ablation.csv",
            std::string(BenchmarkMetrics::CsvHeader()) + ",reps,expansions,pruned_alignment,pruned_cycle,memo_hits");
    struct ModeRun {
        std::string tag;
        SolverAlgorithm algo;
        unsigned threads;
    };
    const std::vector<ModeRun> modes = {
        {"BaselineMapDFS", SolverAlgorithm::kBaselineMapDFS, 1},
        {"CSRBwdOnly", SolverAlgorithm::kCSRBwdOnly, 1},
        {"CSRBwdPruned", SolverAlgorithm::kCSRBwdPruned, 1},
        {"AsymmetricMitM", SolverAlgorithm::kAsymmetricMitM, 1},
        {"AsymmetricMitM-mt", SolverAlgorithm::kAsymmetricMitM, env.threads},
    };
    std::cout << " depth | mode               | search ms | chains    | status  | GT\n";
    DepthCase keep;
    for (const int depth : {3, 5, 7}) {
        Sim sim(env, SimParams{depth, env.noise, 0, env.stale, 0, 0}, std::format("abl{}", depth));
        const MemorySnapshot snap = sim.Capture(env.threads);
        DepthCase dc;
        dc.gt = sim.Truth();
        ExtractStats xs;
        dc.edges = ExtractPointerEdges(snap, ExtractConfig{true, env.threads}, &xs);
        dc.meta = GraphMetadata::FromSnapshot(snap);

        for (const ModeRun& mr : modes) {
            const SolverConfig cfg = MakeConfig(env, mr.algo, depth, mr.threads, dc.gt);
            std::vector<double> search, build, peak;
            SolveResult res;
            bool hit = false;
            int reps = env.reps;
            for (int r = 0; r < reps; ++r) {
                GraphBuildStats bs;
                const auto m = prof::MeasurePhase([&] {
                    if (mr.algo == SolverAlgorithm::kBaselineMapDFS) {
                        const MapPointerGraph g = MapPointerGraph::Build(dc.edges, dc.meta, &bs);
                        res = PointerSolver(cfg).Solve(g, dc.gt.target);
                        hit = res.Contains(dc.gt.chain, g.meta());
                    } else {
                        const CSRPointerGraph g = CSRPointerGraph::Build(dc.edges, dc.meta, CsrBuildConfig{}, &bs);
                        res = PointerSolver(cfg).Solve(g, dc.gt.target);
                        hit = res.Contains(dc.gt.chain, g.meta());
                    }
                });
                search.push_back(res.stats.elapsed_ms);
                build.push_back(xs.elapsed_ms + bs.total_ms);
                peak.push_back(m.peak_delta_mib);
                if (res.stats.status != SolveStatus::kComplete) break;  // 超时 / 封顶：单次即可
                if (r == 0) reps = AdaptiveReps(env, res.stats.elapsed_ms);
            }
            const bool complete = res.stats.status == SolveStatus::kComplete;
            if (complete && !hit) ++env.gt_misses;
            BenchmarkMetrics bm;
            bm.mode = mr.tag;
            bm.depth = depth;
            bm.threads = res.stats.threads;
            bm.snapshot_ms = snap.stats().total_ms;
            bm.graph_build_ms = Median(build);
            bm.search_ms = Median(search);
            bm.peak_memory_mb = Median(peak);
            bm.total_candidates = res.size();
            bm.ground_truth_hit = complete && hit;
            bm.status = std::string(ToString(res.stats.status));
            csv.Row(std::format("{},{},{},{},{},{}", bm.ToCsvRow(), search.size(), res.stats.expansions,
                                res.stats.pruned_alignment, res.stats.pruned_cycle, res.stats.memo_hits));
            std::cout << std::format(" {:>5} | {:<18} | {:>9.1f} | {:>9} | {:<7} | {}\n", depth, mr.tag, bm.search_ms,
                                     res.size(), bm.status, complete ? (hit ? "HIT" : "MISS") : "n/a");
        }
        if (depth == 7) keep = std::move(dc);
    }
    return keep;
}

// -----------------------------------------------------------------------------
// 5. k_fwd 敏感性
// -----------------------------------------------------------------------------
void ExpKfwd(BenchEnv& env, const DepthCase& dc) {
    Section("k_fwd sensitivity (depth 7, single thread, AsymmetricMitM)");
    Csv csv(env.out_dir / "bench_kfwd_sensitivity.csv",
            "k_fwd,k_eff,bwd_depth,fwd_nodes,fwd_ms,bwd_ms,total_ms,expansions,memo_hits,chains,ground_truth_hit,status,"
            "reps");
    const CSRPointerGraph g = CSRPointerGraph::Build(dc.edges, dc.meta, CsrBuildConfig{});
    std::cout << " k_fwd | fwd nodes  | fwd ms   | bwd ms    | total ms  | chains    | status\n";
    for (int k = 0; k <= 5; ++k) {
        SolverConfig cfg = MakeConfig(env, SolverAlgorithm::kAsymmetricMitM, 7, 1, dc.gt);
        cfg.k_fwd = k;
        cfg.max_fwd_nodes = 20'000'000;
        std::vector<double> fwd, bwd, total;
        SolveResult res;
        int reps = env.reps;
        for (int r = 0; r < reps; ++r) {
            res = PointerSolver(cfg).Solve(g, dc.gt.target);
            fwd.push_back(res.stats.fwd_build_ms);
            bwd.push_back(res.stats.elapsed_ms - res.stats.fwd_build_ms);
            total.push_back(res.stats.elapsed_ms);
            if (res.stats.status != SolveStatus::kComplete) break;
            if (r == 0) reps = AdaptiveReps(env, res.stats.elapsed_ms);
        }
        const bool complete = res.stats.status == SolveStatus::kComplete;
        const bool hit = complete && res.Contains(dc.gt.chain, g.meta());
        if (complete && !hit) ++env.gt_misses;
        csv.Row(std::format("{},{},{},{},{:.3f},{:.3f},{:.3f},{},{},{},{},{},{}", k, res.stats.k_fwd_effective,
                            res.stats.bwd_depth, res.stats.fwd_nodes, Median(fwd), Median(bwd), Median(total),
                            res.stats.expansions, res.stats.memo_hits, res.size(), hit ? 1 : 0,
                            ToString(res.stats.status), total.size()));
        std::cout << std::format(" {:>5} | {:>10} | {:>8.2f} | {:>9.2f} | {:>9.2f} | {:>9} | {}{}\n", k,
                                 res.stats.fwd_nodes, Median(fwd), Median(bwd), Median(total), res.size(),
                                 ToString(res.stats.status),
                                 res.stats.k_fwd_effective < k ? std::format(" (fuse: k_eff={})", res.stats.k_fwd_effective)
                                                               : std::string());
    }
}

// -----------------------------------------------------------------------------
// 6. 跨进程重启收敛
// -----------------------------------------------------------------------------
void ExpRescan(BenchEnv& env) {
    constexpr int kDepth = 5;
    Section("cross-process restart convergence (4 independent processes, same --seed, --session 1..4)");
    Csv csv(env.out_dir / "bench_rescan_convergence.csv",
            "run,session,pid,module_base,target,locate_candidates,chains_in,chains_out,broken_deref,wrong_target,"
            "module_missing,ground_truth_alive,elapsed_ms");
    std::vector<PointerChain> chains;
    for (int run = 1; run <= 4; ++run) {
        Sim sim(env, SimParams{kDepth, env.noise, static_cast<std::uint64_t>(run), env.stale, 0, 0},
                std::format("rescan{}", run));
        // 阶段二数值扫描定位目标（不读取 ground truth）
        const ValueScanner scanner;
        MemorySnapshot s = sim.Capture(env.threads);
        ScanResult r = scanner.FirstScanExact(s, std::int32_t{100});
        sim.SetValue(250);
        s = sim.Capture(env.threads);
        r = scanner.NextScanExact(s, r.addresses, std::int32_t{250});
        sim.SetValue(220);
        s = sim.Capture(env.threads);
        r = scanner.NextScanExact(s, r.addresses, std::int32_t{220});
        const GroundTruth gt = sim.Truth();
        const std::uint64_t target = r.size() == 1 ? r.addresses.front() : gt.target;
        const ModuleInfo* mod = s.FindModuleByName(gt.module);

        const std::size_t in = chains.size();
        double ms = 0.0;
        RescanStats rs;
        if (run == 1) {
            const CSRPointerGraph g = CSRPointerGraph::Build(ExtractPointerEdges(s, ExtractConfig{true, env.threads}),
                                                             GraphMetadata::FromSnapshot(s), CsrBuildConfig{});
            SolverConfig cfg = MakeConfig(env, SolverAlgorithm::kAsymmetricMitM, kDepth, env.threads, gt);
            cfg.timeout_ms = 0.0;
            const SolveResult res = PointerSolver(cfg).Solve(g, target);
            chains = res.ToPointerChains(g.meta());
            ms = res.stats.elapsed_ms;
        } else {
            const RescanResult rr = RescanChains(chains, s, target, env.threads);
            chains = rr.alive;
            rs = rr.stats;
            ms = rr.stats.elapsed_ms;
        }
        const bool alive = std::find(chains.begin(), chains.end(), gt.chain) != chains.end();
        if (!alive) ++env.gt_misses;
        csv.Row(std::format("{},{},{},{},{},{},{},{},{},{},{},{},{:.3f}", run, run, sim.pid(),
                            FormatAddress(mod ? mod->base : 0), FormatAddress(target), r.size(), in, chains.size(),
                            rs.broken_deref, rs.wrong_target, rs.module_missing, alive ? 1 : 0, ms));
        std::cout << std::format("  run {} pid {:>6}: target {} -> {} chains (ground truth {})\n", run, sim.pid(),
                                 FormatAddress(target), chains.size(), alive ? "alive" : "LOST");
    }
}

}  // namespace

int RunBench(const Args& args) {
    BenchEnv env;
    env.out_dir = fs::absolute(args.GetOr("out-dir", "results"));
    env.reps = static_cast<int>(std::max<std::int64_t>(1, args.GetInt("reps").value_or(5)));
    env.timeout_ms = args.GetDouble("timeout-ms").value_or(30000.0);
    env.noise = static_cast<int>(args.GetInt("noise").value_or(8));
    env.stale = static_cast<int>(args.GetInt("stale").value_or(512));
    env.ballast_mb = static_cast<int>(args.GetInt("ballast-mb").value_or(256));
    env.soup_mb = static_cast<int>(args.GetInt("soup-mb").value_or(64));
    env.max_offset = static_cast<std::int64_t>(args.GetHex("max-offset").value_or(0x800));
    env.threads = static_cast<unsigned>(
        args.GetInt("threads").value_or(static_cast<std::int64_t>(std::max(1u, std::thread::hardware_concurrency()))));

    wchar_t self[MAX_PATH]{};
    ::GetModuleFileNameW(nullptr, self, MAX_PATH);
    env.sim_exe = fs::path(self).parent_path() / L"target_sim.exe";
    if (!fs::exists(env.sim_exe)) throw std::runtime_error("target_sim.exe must be next to mem_pointer_cli.exe");
    fs::create_directories(env.out_dir);
    env.work_dir = fs::temp_directory_path() / L"mpl_bench";
    fs::create_directories(env.work_dir);

    std::cout << std::format("bench: {} host threads, {} reps (median), output -> {}\n", env.threads, env.reps,
                             env.out_dir.string());
    const prof::Stopwatch sw;
    ExpSnapshotAndScanner(env);
    ExpGraphBuild(env);
    const DepthCase d7 = ExpAblation(env);
    ExpKfwd(env, d7);
    ExpRescan(env);

    std::cout << std::format("\nbench finished in {:.1f} s; CSV files:\n", sw.ElapsedMs() / 1000.0);
    for (const auto& e : fs::directory_iterator(env.out_dir)) {
        if (e.path().extension() == ".csv") {
            std::cout << std::format("  {:<32} {:>6} bytes\n", e.path().filename().string(), fs::file_size(e.path()));
        }
    }
    if (env.gt_misses != 0) {
        std::cout << std::format("WARNING: {} completed run(s) missed the ground truth\n", env.gt_misses);
        return 1;
    }
    std::cout << "all completed runs recalled the ground-truth chain\n";
    return 0;
}

}  // namespace mpl::cli
