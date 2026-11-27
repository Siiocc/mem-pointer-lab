// =============================================================================
// tests/test_stage2.cpp —— 阶段二自动化闭环测试
//
//   A. 功能闭环（none / xor / affine 三种混淆）：
//      CreateProcess + 匿名管道拉起 target_sim.exe → 驱动其修改目标值 →
//      多次快照 → 对应扫描算法逐轮收敛 → 读取 ground_truth.json 断言命中真实地址；
//      同时校验 ReadValue / 静态段解析 / 标量与 AVX2 结果逐地址一致。
//   B. 快照并发度实验：1/2/4/8/16 线程读取耗时与吞吐（目标带 --ballast-mb 资源堆）。
//   C. 扫描后端实验：标量 vs AVX2（exact int32/int64/float/double、xor-diff、affine-ratio）。
//
//   用法：test_stage2 [--ballast-mb 256] [--reps 5] [--skip-bench]
//   退出码：0 = 全部断言通过；1 = 存在失败；2 = 环境错误
// =============================================================================
#include "common/profiler.h"
#include "common/types.h"
#include "core/memory_snapshot.h"
#include "core/value_scanner.h"
#include "test_support.h"

#include <intrin.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <mutex>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

using namespace std::chrono_literals;
using mpl::AffineArithmetic;
using mpl::EncodedWidth;
using mpl::MemorySnapshot;
using mpl::ObfuscationMode;
using mpl::ScanBackend;
using mpl::ScanConfig;
using mpl::ScanResult;
using mpl::SnapshotConfig;
using mpl::ValueScanner;
using mpl_test::Checker;
using mpl_test::GroundTruth;
using mpl_test::LoadGroundTruth;
using mpl_test::Median;
using mpl_test::TargetProcess;

// -----------------------------------------------------------------------------
// 测试辅助
// -----------------------------------------------------------------------------
struct Env {
    std::filesystem::path sim_exe;
    std::filesystem::path work_dir;
    int ballast_mb = 256;
    int reps = 5;
};

class Session {
public:
    Session(const Env& env, ObfuscationMode mode, int ballast_mb, std::string_view tag)
        : gt_path_(env.work_dir / std::format("gt_{}.json", tag)) {
        std::error_code ec;
        std::filesystem::remove(gt_path_, ec);
        const std::wstring args = L"--depth 6 --noise 32 --seed 20251127 --value 100 --value-decoys 32 --obfuscation " +
                                  std::wstring(mpl::ToString(mode).begin(), mpl::ToString(mode).end()) +
                                  L" --ballast-mb " + std::to_wstring(ballast_mb) + L" --out \"" +
                                  gt_path_.wstring() + L"\"";
        std::string err;
        if (!proc_.Launch(env.sim_exe, args, err)) throw std::runtime_error(err);
        if (!proc_.WaitContains("READY pid=", 180s)) throw std::runtime_error("target_sim did not become READY");
    }

    void SetValue(std::int32_t v) {
        if (!proc_.Send(std::format("set {}", v))) throw std::runtime_error("send failed");
        if (!proc_.WaitContains(std::format("plain={} ", v), 10s)) {
            throw std::runtime_error(std::format("target_sim did not confirm set {}", v));
        }
    }

    MemorySnapshot Capture(unsigned threads = 8) const {
        SnapshotConfig cfg;
        cfg.thread_count = threads;
        MemorySnapshot snap;
        std::string err;
        if (!MemorySnapshot::Capture(proc_.pid(), cfg, snap, err)) throw std::runtime_error(err);
        return snap;
    }

    [[nodiscard]] std::optional<GroundTruth> Truth() const { return LoadGroundTruth(gt_path_); }
    [[nodiscard]] DWORD pid() const noexcept { return proc_.pid(); }

private:
    std::filesystem::path gt_path_;
    TargetProcess proc_;
};

void PrintRound(int round, std::string_view what, const ScanResult& r) {
    const std::string_view impl = r.stats.input_candidates > 0 ? std::string_view("lookup") : mpl::ToString(r.stats.backend);
    std::cout << std::format("  round {} {:<34} -> {:>9} candidates  [{:<13} {:<6} {:>8.3f} ms]\n", round, what,
                             r.size(), r.stats.algorithm, impl, r.stats.elapsed_ms);
}

void PrintCandidates(const MemorySnapshot& snap, const ScanResult& r, std::uintptr_t truth) {
    const std::size_t shown = std::min<std::size_t>(r.size(), 8);
    for (std::size_t i = 0; i < shown; ++i) {
        const std::uintptr_t a = r.addresses[i];
        const mpl::MemoryRegion* reg = snap.FindRegion(a);
        const auto raw = snap.ReadValue<std::uint32_t>(a);
        std::cout << std::format("      {}  raw=0x{:08X}  {}/{}{}\n", mpl::FormatAddress(a), raw.value_or(0),
                                 reg ? mpl::MemTypeToString(reg->type) : "?", reg ? mpl::ProtectToString(reg->protect) : "?",
                                 a == truth ? "   <== ground truth" : "");
    }
    if (r.size() > shown) std::cout << std::format("      ... {} more\n", r.size() - shown);
}

void CheckSnapshotMetadata(Checker& chk, const MemorySnapshot& snap, const GroundTruth& gt) {
    const auto stored = snap.ReadValue<std::uint32_t>(gt.target);
    chk.Check(stored && *stored == gt.stored_value,
              std::format("ReadValue<uint32_t>(target) == stored_value 0x{:08X}", gt.stored_value));

    const mpl::MemoryRegion* reg = snap.FindRegion(gt.target);
    chk.Check(reg != nullptr && reg->Contains(gt.target, 4), "FindRegion(target) locates the heap region");

    const mpl::StaticRange* sr = snap.FindStaticRange(gt.root);
    const bool static_ok = sr != nullptr && sr->section == gt.root_section &&
                           snap.modules()[sr->module_index].name == gt.module;
    chk.Check(static_ok, std::format("static root {} lies in {}!{} (PE section table)", mpl::FormatAddress(gt.root),
                                     gt.module, gt.root_section));
    if (sr != nullptr) {
        std::cout << std::format("         static range [{}, {}) size 0x{:X}\n", mpl::FormatAddress(sr->begin),
                                 mpl::FormatAddress(sr->end), sr->end - sr->begin);
    }
}

// -----------------------------------------------------------------------------
// A. 功能闭环
// -----------------------------------------------------------------------------
struct CaseSummary {
    std::string mode;
    std::vector<std::size_t> rounds;
    bool hit = false;
};

CaseSummary RunCase(const Env& env, ObfuscationMode mode, Checker& chk) {
    CaseSummary sum;
    sum.mode = std::string(mpl::ToString(mode));
    std::cout << std::format("\n=== A. functional case: --obfuscation {} ===\n", sum.mode);

    Session s(env, mode, 0, sum.mode);
    const ValueScanner avx(ScanConfig{ScanBackend::kAvx2, 0});
    const ValueScanner scalar(ScanConfig{ScanBackend::kScalar, 0});

    ScanResult final_result;
    MemorySnapshot last;

    if (mode == ObfuscationMode::kNone) {
        MemorySnapshot s1 = s.Capture();
        std::cout << std::format("  snapshot: {} regions, {:.2f} MiB, {} modules, {} static ranges, {:.2f} ms\n",
                                 s1.stats().region_count, s1.stats().total_mib(), s1.modules().size(),
                                 s1.static_ranges().size(), s1.stats().total_ms);
        const ScanResult r1 = avx.FirstScanExact(s1, std::int32_t{100});
        PrintRound(1, "exact int32 == 100", r1);
        chk.Check(scalar.FirstScanExact(s1, std::int32_t{100}).addresses == r1.addresses,
                  "scalar and AVX2 first scan produce identical address sets");
        s.SetValue(250);
        MemorySnapshot s2 = s.Capture();
        const ScanResult r2 = avx.NextScanExact(s2, r1.addresses, std::int32_t{250});
        PrintRound(2, "rescan == 250", r2);
        s.SetValue(220);
        MemorySnapshot s3 = s.Capture();
        final_result = avx.NextScanExact(s3, r2.addresses, std::int32_t{220});
        PrintRound(3, "rescan == 220", final_result);
        sum.rounds = {r1.size(), r2.size(), final_result.size()};
        last = std::move(s3);
    } else if (mode == ObfuscationMode::kXor) {
        MemorySnapshot s1 = s.Capture();
        s.SetValue(250);
        MemorySnapshot s2 = s.Capture();
        const ScanResult r1 = avx.XorDiffScan(s1, s2, 100, 250);
        PrintRound(1, "xor-diff (S1,S2) v=100->250", r1);
        chk.Check(scalar.XorDiffScan(s1, s2, 100, 250).addresses == r1.addresses,
                  "scalar and AVX2 xor-diff produce identical address sets");
        s.SetValue(220);
        MemorySnapshot s3 = s.Capture();
        final_result = avx.XorDiffFilter(r1.addresses, s2, s3, 250, 220);
        PrintRound(2, "xor-filter (S2,S3) v=250->220", final_result);
        sum.rounds = {r1.size(), final_result.size()};

        const ScanResult plain = avx.FirstScanExact(s3, std::int32_t{220});
        last = std::move(s3);
        const auto gt = s.Truth();
        chk.Check(gt && !plain.Contains(gt->target),
                  std::format("plain exact scan for 220 misses the XOR-encoded target ({} unrelated hits)", plain.size()));
    } else {
        MemorySnapshot s1 = s.Capture();
        s.SetValue(250);
        MemorySnapshot s2 = s.Capture();
        s.SetValue(220);
        MemorySnapshot s3 = s.Capture();
        const ScanResult r1 = avx.AffineRatioScan(s1, s2, s3, 100, 250, 220);
        PrintRound(1, "affine-ratio mod 2^32 (S1,S2,S3)", r1);
        chk.Check(scalar.AffineRatioScan(s1, s2, s3, 100, 250, 220).addresses == r1.addresses,
                  "scalar and AVX2 affine-ratio produce identical address sets");
        const ScanResult r64 =
            scalar.AffineRatioScan(s1, s2, s3, 100, 250, 220, EncodedWidth::k32, AffineArithmetic::kInt64Exact);
        s.SetValue(777);
        MemorySnapshot s4 = s.Capture();
        final_result = avx.AffineRatioFilter(r1.addresses, s2, s3, s4, 250, 220, 777);
        PrintRound(2, "affine-filter (S2,S3,S4) ->777", final_result);
        sum.rounds = {r1.size(), final_result.size()};

        const auto gt = s.Truth();
        const bool int64_hit = gt && r64.Contains(gt->target);
        std::cout << std::format("  ablation: int64-exact cross-multiplication -> {} candidates, ground truth {}\n",
                                 r64.size(), int64_hit ? "HIT (no wrap for this key)" : "MISSED (wrap mod 2^32)");
        last = std::move(s4);
    }

    const auto gt = s.Truth();
    if (!chk.Check(gt.has_value(), "ground_truth.json parsed")) return sum;
    std::cout << std::format("  ground truth chain : {}\n", gt->chain_text);
    std::cout << std::format("  ground truth target: {}\n", mpl::FormatAddress(gt->target));
    PrintCandidates(last, final_result, gt->target);

    sum.hit = final_result.Contains(gt->target);
    chk.Check(sum.hit, std::format("final candidate set ({} addresses) contains the ground-truth address", final_result.size()));
    CheckSnapshotMetadata(chk, last, *gt);
    return sum;
}

// -----------------------------------------------------------------------------
// B. 快照并发度实验
// -----------------------------------------------------------------------------
void RunSnapshotBench(const Env& env, Session& s, Checker& chk) {
    std::cout << std::format("\n=== B. snapshot concurrency (target ballast {} MiB, chunk 2 MiB, median of {}) ===\n",
                             env.ballast_mb, env.reps);
    std::cout << " threads | regions | chunks |  MiB read | alloc ms |  read ms | total ms | read MiB/s | speedup\n";
    std::cout << "---------+---------+--------+-----------+----------+----------+----------+------------+--------\n";

    { MemorySnapshot warm = s.Capture(8); }  // 预热：页表 / 工作集 / 分配器

    double base_read = 0.0;
    std::uint64_t base_bytes = 0;
    bool bytes_consistent = true;
    for (const unsigned threads : {1u, 2u, 4u, 8u, 16u}) {
        std::vector<double> alloc, read, total;
        std::size_t regions = 0, chunks = 0;
        std::uint64_t bytes = 0;
        for (int r = 0; r < env.reps; ++r) {
            const MemorySnapshot snap = s.Capture(threads);
            alloc.push_back(snap.stats().alloc_ms);
            read.push_back(snap.stats().read_ms);
            total.push_back(snap.stats().total_ms);
            regions = snap.stats().region_count;
            chunks = snap.stats().chunk_count;
            bytes = snap.stats().bytes_total;
        }
        const double rd = Median(read);
        if (threads == 1) {
            base_read = rd;
            base_bytes = bytes;
        }
        // 靶场静止时快照规模应稳定（允许线程栈等少量波动）
        if (base_bytes != 0 && (bytes > base_bytes + (8u << 20) || bytes + (8u << 20) < base_bytes)) {
            bytes_consistent = false;
        }
        const double mib = static_cast<double>(bytes) / (1024.0 * 1024.0);
        std::cout << std::format(" {:>7} | {:>7} | {:>6} | {:>9.2f} | {:>8.2f} | {:>8.2f} | {:>8.2f} | {:>10.1f} | {:>5.2f}x\n",
                                 threads, regions, chunks, mib, Median(alloc), rd, Median(total),
                                 rd > 0 ? mib / (rd / 1000.0) : 0.0, rd > 0 ? base_read / rd : 0.0);
    }
    chk.Check(bytes_consistent, "snapshot size is stable across thread counts");
}

// -----------------------------------------------------------------------------
// C. 扫描后端实验
// -----------------------------------------------------------------------------
void RunScanBench(const Env& env, Session& s, Checker& chk) {
    std::cout << std::format("\n=== C. scanner backends: scalar vs AVX2 (median of {}) ===\n", env.reps);
    MemorySnapshot s1 = s.Capture(8);
    s.SetValue(250);
    MemorySnapshot s2 = s.Capture(8);
    s.SetValue(220);
    MemorySnapshot s3 = s.Capture(8);
    std::cout << std::format("  3 snapshots x {:.2f} MiB\n", s1.stats().total_mib());
    std::cout << " kernel                  | scalar ms |  avx2 ms | speedup | avx2 GiB/s | candidates | identical\n";
    std::cout << "-------------------------+-----------+----------+---------+------------+------------+----------\n";

    const ValueScanner avx(ScanConfig{ScanBackend::kAvx2, 0});
    const ValueScanner scalar(ScanConfig{ScanBackend::kScalar, 0});

    struct Kernel {
        std::string_view name;
        std::function<ScanResult(const ValueScanner&)> run;
    };
    const std::vector<Kernel> kernels = {
        {"exact int32", [&](const ValueScanner& v) { return v.FirstScanExact(s1, std::int32_t{100}); }},
        {"exact int64", [&](const ValueScanner& v) { return v.FirstScanExact(s1, std::int64_t{100}); }},
        {"exact float", [&](const ValueScanner& v) { return v.FirstScanExact(s1, 1.5f); }},
        {"exact double", [&](const ValueScanner& v) { return v.FirstScanExact(s1, 1.5); }},
        {"xor-diff u32 (2 snaps)", [&](const ValueScanner& v) { return v.XorDiffScan(s1, s2, 100, 250); }},
        {"affine u32 (3 snaps)", [&](const ValueScanner& v) { return v.AffineRatioScan(s1, s2, s3, 100, 250, 220); }},
    };

    bool all_identical = true;
    for (const Kernel& k : kernels) {
        std::vector<double> ts, tv;
        ScanResult rs, rv;
        for (int r = 0; r < env.reps; ++r) {
            rs = k.run(scalar);
            ts.push_back(rs.stats.elapsed_ms);
            rv = k.run(avx);
            tv.push_back(rv.stats.elapsed_ms);
        }
        const bool same = rs.addresses == rv.addresses;
        all_identical = all_identical && same;
        const double ms_s = Median(ts);
        const double ms_v = Median(tv);
        const double gib = ms_v > 0 ? static_cast<double>(rv.stats.bytes_scanned) / (1024.0 * 1024.0 * 1024.0) / (ms_v / 1000.0) : 0.0;
        std::cout << std::format(" {:<23} | {:>9.2f} | {:>8.2f} | {:>6.2f}x | {:>10.2f} | {:>10} | {}\n", k.name, ms_s,
                                 ms_v, ms_v > 0 ? ms_s / ms_v : 0.0, gib, rv.size(), same ? "yes" : "NO");
    }
    chk.Check(all_identical, "scalar and AVX2 kernels agree on every benchmark input");
}

// -----------------------------------------------------------------------------
// D. 仿射算术消融：随机 (a, b, v1, v2, v3) 下 modular 与 int64-exact 的召回率
// -----------------------------------------------------------------------------
void RunAffineArithmeticAblation(Checker& chk) {
    constexpr int kTrials = 1'000'000;
    std::cout << std::format("\n=== D. affine arithmetic ablation (Monte-Carlo, {} random keys per row) ===\n", kTrials);
    std::uint64_t x = 0x243F6A8885A308D3ull;  // 固定种子，结果可复现
    auto next = [&x]() {
        x ^= x << 13;
        x ^= x >> 7;
        x ^= x << 17;
        return x;
    };
    struct Scenario {
        std::string_view name;
        std::uint64_t span;  // v 在 [1, span] 内取值，模拟不同的数值变化幅度
    };
    std::cout << " value range          | modular recall | int64-exact recall\n";
    std::cout << "----------------------+----------------+-------------------\n";
    bool modular_perfect = true;
    for (const Scenario sc : {Scenario{"HP-like [1,1000]", 1000}, Scenario{"gold-like [1,1e6]", 1'000'000}}) {
        int hit_mod = 0;
        int hit_int = 0;
        int trials = 0;
        while (trials < kTrials) {
            const std::uint32_t a = static_cast<std::uint32_t>(next()) | 1u;
            const auto b = static_cast<std::uint32_t>(next());
            const auto v1 = static_cast<std::int64_t>(1 + next() % sc.span);
            const auto v2 = static_cast<std::int64_t>(1 + next() % sc.span);
            const auto v3 = static_cast<std::int64_t>(1 + next() % sc.span);
            if (v1 == v2 || v2 == v3) continue;
            auto enc = [a, b](std::int64_t v) { return a * static_cast<std::uint32_t>(v) + b; };
            const std::uint32_t r1 = enc(v1);
            const std::uint32_t r2 = enc(v2);
            const std::uint32_t r3 = enc(v3);
            if (r1 == r2 || r2 == r3) continue;  // a*dv == 0 (mod 2^32) 的退化样本，极少
            ++trials;
            hit_mod += mpl::AffineRatioMatch32(r1, r2, r3, v1, v2, v3, AffineArithmetic::kModular) ? 1 : 0;
            hit_int += mpl::AffineRatioMatch32(r1, r2, r3, v1, v2, v3, AffineArithmetic::kInt64Exact) ? 1 : 0;
        }
        modular_perfect = modular_perfect && hit_mod == trials;
        std::cout << std::format(" {:<20} | {:>13.4f}% | {:>17.4f}%\n", sc.name, 100.0 * hit_mod / trials,
                                 100.0 * hit_int / trials);
    }
    chk.Check(modular_perfect, "modular cross-multiplication recalls 100% of affine-encoded fields");
}

bool CpuHasAvx2() {
    int regs[4]{};
    __cpuid(regs, 0);
    if (regs[0] < 7) return false;
    __cpuidex(regs, 7, 0);
    return (regs[1] & (1 << 5)) != 0;
}

}  // namespace

int main(int argc, char** argv) {
    ::SetConsoleOutputCP(CP_UTF8);

    Env env;
    bool skip_bench = false;
    for (int i = 1; i < argc; ++i) {
        const std::string_view a = argv[i];
        if (a == "--ballast-mb" && i + 1 < argc) {
            env.ballast_mb = std::max(0, std::atoi(argv[++i]));
        } else if (a == "--reps" && i + 1 < argc) {
            env.reps = std::max(1, std::atoi(argv[++i]));
        } else if (a == "--skip-bench") {
            skip_bench = true;
        } else {
            std::cerr << "usage: test_stage2 [--ballast-mb N] [--reps N] [--skip-bench]\n";
            return 2;
        }
    }

    if (!CpuHasAvx2()) {
        std::cerr << "error: this CPU does not support AVX2\n";
        return 2;
    }

    wchar_t self[MAX_PATH]{};
    ::GetModuleFileNameW(nullptr, self, MAX_PATH);
    env.sim_exe = std::filesystem::path(self).parent_path() / L"target_sim.exe";
    if (!std::filesystem::exists(env.sim_exe)) {
        std::cerr << "error: target_sim.exe not found next to test_stage2.exe\n";
        return 2;
    }
    env.work_dir = std::filesystem::temp_directory_path() / L"mpl_stage2";
    std::filesystem::create_directories(env.work_dir);

    std::cout << "mem-pointer-lab :: test_stage2\n";
    std::cout << std::format("  host threads : {}\n", std::thread::hardware_concurrency());
    std::cout << std::format("  target       : {}\n", env.sim_exe.string());

    Checker chk;
    std::vector<CaseSummary> cases;
    try {
        for (const ObfuscationMode m : {ObfuscationMode::kNone, ObfuscationMode::kXor, ObfuscationMode::kAffine}) {
            cases.push_back(RunCase(env, m, chk));
        }
        if (!skip_bench) {
            Session bench(env, ObfuscationMode::kNone, env.ballast_mb, "bench");
            RunSnapshotBench(env, bench, chk);
            RunScanBench(env, bench, chk);
        }
        RunAffineArithmeticAblation(chk);
    } catch (const std::exception& e) {
        chk.Check(false, std::string("exception: ") + e.what());
    }

    std::cout << "\n=== summary ===\n";
    for (const CaseSummary& c : cases) {
        std::string rounds;
        for (std::size_t i = 0; i < c.rounds.size(); ++i) rounds += std::format("{}{}", i ? " -> " : "", c.rounds[i]);
        std::cout << std::format("  {:<7} convergence: {:<28} ground truth {}\n", c.mode, rounds, c.hit ? "HIT" : "MISS");
    }
    std::cout << std::format("  checks: {} passed, {} failed\n", chk.passed(), chk.failed());
    std::cout << (chk.failed() == 0 ? "RESULT: PASS\n" : "RESULT: FAIL\n");
    return chk.failed() == 0 ? 0 : 1;
}
