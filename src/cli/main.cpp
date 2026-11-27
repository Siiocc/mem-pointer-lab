// =============================================================================
// cli/main.cpp —— mem_pointer_cli：面向任意 64 位 Windows 进程的端到端分析工具
//
//   scan    交互式多轮快照 + 数值扫描（exact / xor / affine）→ 目标地址
//   pscan   快照 → CSR 建图 → AsymmetricMitM 指针链求解 → chains.bin（可选落盘图）
//   rescan  重启后的新进程中逐级解引用验证 chains.bin，输出存活链
//   bench   拉起 target_sim 跑完论文全部实验，导出 CSV（见 cli/bench.cpp）
// =============================================================================
#include "cli/bench.h"
#include "cli/cli_common.h"
#include "core/csr_pointer_graph.h"
#include "core/memory_snapshot.h"
#include "core/pointer_solver.h"
#include "core/value_scanner.h"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <deque>
#include <exception>
#include <format>
#include <fstream>
#include <iostream>
#include <numeric>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace mpl;
using mpl::cli::Args;

void PrintUsage() {
    std::cout <<
        R"(mem_pointer_cli — dynamic memory identification & multi-level pointer chain localization

USAGE
  mem_pointer_cli scan   (--process <name.exe> | --pid <pid>) --type <i32|i64|f32|f64> --mode <exact|xor|affine>
                         [--threads N] [--out candidates.txt]
  mem_pointer_cli pscan  (--process <name.exe> | --pid <pid> | --from-graph <graph.csr>) --target <hex>
                         [--depth 5] [--max-offset 0x1000] [--kfwd 2] [--root-module <name|all>]...
                         [--threads N] [--max-results 5000000] [--timeout-ms 0] [--top 20]
                         [--out chains.bin] [--save-graph graph.csr]
  mem_pointer_cli rescan (--process <name.exe> | --pid <pid>) --target <hex> --in chains.bin
                         [--out chains_v2.bin] [--threads N] [--top 50]
  mem_pointer_cli bench  [--out-dir results] [--reps 5] [--timeout-ms 30000] [--noise 8] [--stale 512]
                         [--ballast-mb 256] [--soup-mb 64] [--max-offset 0x800]

NOTES
  * Addresses are hexadecimal (0x prefix optional). Values in `scan` are decimal.
  * pscan roots default to the main executable's writable sections; use --root-module all
    (or a DLL name, repeatable) to change the static root set.
  * Only analyse processes you own and are permitted to inspect. Processes protected by
    anti-tamper / kernel anti-cheat will refuse OpenProcess; this tool does not bypass that.
)";
}

void EnableDebugPrivilege() {
    // 管理员权限下可读取其他用户 / 服务进程；非管理员时静默失败，不影响同用户进程
    HANDLE token = nullptr;
    if (::OpenProcessToken(::GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &token) == FALSE) return;
    TOKEN_PRIVILEGES tp{};
    tp.PrivilegeCount = 1;
    tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
    if (::LookupPrivilegeValueW(nullptr, L"SeDebugPrivilege", &tp.Privileges[0].Luid) != FALSE) {
        ::AdjustTokenPrivileges(token, FALSE, &tp, static_cast<DWORD>(sizeof(tp)), nullptr, nullptr);
    }
    ::CloseHandle(token);
}

std::string Trim(std::string s) {
    const auto b = s.find_first_not_of(" \t\r\n");
    const auto e = s.find_last_not_of(" \t\r\n");
    return b == std::string::npos ? std::string() : s.substr(b, e - b + 1);
}

// =============================================================================
// scan
// =============================================================================
enum class ScanType { kI32, kI64, kF32, kF64 };
enum class ScanMode { kExact, kXor, kAffine };

std::optional<ScanValue> ParseScanValue(ScanType t, std::string_view s) {
    const char* b = s.data();
    const char* e = s.data() + s.size();
    switch (t) {
        case ScanType::kI32: {
            std::int32_t v = 0;
            const auto [p, ec] = std::from_chars(b, e, v);
            if (ec == std::errc{} && p == e) return ScanValue{v};
            break;
        }
        case ScanType::kI64: {
            std::int64_t v = 0;
            const auto [p, ec] = std::from_chars(b, e, v);
            if (ec == std::errc{} && p == e) return ScanValue{v};
            break;
        }
        case ScanType::kF32: {
            float v = 0.0f;
            const auto [p, ec] = std::from_chars(b, e, v);
            if (ec == std::errc{} && p == e) return ScanValue{v};
            break;
        }
        case ScanType::kF64: {
            double v = 0.0;
            const auto [p, ec] = std::from_chars(b, e, v);
            if (ec == std::errc{} && p == e) return ScanValue{v};
            break;
        }
    }
    return std::nullopt;
}

std::int64_t AsInt(const ScanValue& v) {
    if (const auto* i = std::get_if<std::int32_t>(&v)) return *i;
    if (const auto* l = std::get_if<std::int64_t>(&v)) return *l;
    return 0;
}

std::string FormatRaw(const MemorySnapshot& snap, std::uintptr_t addr, ScanType t, ScanMode m) {
    if (m != ScanMode::kExact) {
        if (t == ScanType::kI64) return std::format("raw=0x{:016X}", snap.ReadValue<std::uint64_t>(addr).value_or(0));
        return std::format("raw=0x{:08X}", snap.ReadValue<std::uint32_t>(addr).value_or(0));
    }
    switch (t) {
        case ScanType::kI32: return std::format("value={}", snap.ReadValue<std::int32_t>(addr).value_or(0));
        case ScanType::kI64: return std::format("value={}", snap.ReadValue<std::int64_t>(addr).value_or(0));
        case ScanType::kF32: return std::format("value={}", snap.ReadValue<float>(addr).value_or(0.0f));
        case ScanType::kF64: return std::format("value={}", snap.ReadValue<double>(addr).value_or(0.0));
    }
    return {};
}

void ListCandidates(const MemorySnapshot& snap, const std::vector<std::uintptr_t>& c, ScanType t, ScanMode m,
                    std::size_t limit) {
    for (std::size_t i = 0; i < std::min(limit, c.size()); ++i) {
        const MemoryRegion* r = snap.FindRegion(c[i]);
        const ModuleInfo* mod = snap.FindModule(c[i]);
        std::cout << std::format("    {}  {}  [{}{}]\n", FormatAddress(c[i]), FormatRaw(snap, c[i], t, m),
                                 r ? MemTypeToString(r->type) : "?",
                                 mod ? std::format(" {}+0x{:X}", mod->name, c[i] - mod->base) : std::string());
    }
    if (c.size() > limit) std::cout << std::format("    ... {} more\n", c.size() - limit);
}

int CmdScan(const Args& a) {
    std::string err;
    const auto proc = cli::ResolveProcess(a, err);
    if (!proc) throw std::runtime_error(err);

    const std::string type_s = a.GetOr("type", "i32");
    const std::string mode_s = a.GetOr("mode", "exact");
    ScanType type{};
    if (type_s == "i32") type = ScanType::kI32;
    else if (type_s == "i64") type = ScanType::kI64;
    else if (type_s == "f32") type = ScanType::kF32;
    else if (type_s == "f64") type = ScanType::kF64;
    else throw std::invalid_argument("--type must be i32, i64, f32 or f64");
    ScanMode mode{};
    if (mode_s == "exact") mode = ScanMode::kExact;
    else if (mode_s == "xor") mode = ScanMode::kXor;
    else if (mode_s == "affine") mode = ScanMode::kAffine;
    else throw std::invalid_argument("--mode must be exact, xor or affine");
    if (mode != ScanMode::kExact && (type == ScanType::kF32 || type == ScanType::kF64)) {
        throw std::invalid_argument("xor / affine modes require an integer --type (i32 or i64)");
    }
    const auto width = type == ScanType::kI64 ? EncodedWidth::k64 : EncodedWidth::k32;
    const auto threads = static_cast<unsigned>(a.GetInt("threads").value_or(0));
    const std::size_t needed = mode == ScanMode::kExact ? 1 : mode == ScanMode::kXor ? 2 : 3;

    std::cout << std::format("scan: pid {} ({}), type {}, mode {}\n", proc->pid, proc->image_name, type_s, mode_s);
    std::cout << "  Enter the value currently shown in the target, press Enter, then change it in the target\n"
                 "  and enter the new value. Commands: list | q\n";
    if (needed > 1) {
        std::cout << std::format("  ({} mode needs {} differing values before the first candidate set)\n", mode_s, needed);
    }

    const ValueScanner scanner;
    std::deque<MemorySnapshot> snaps;  // 最近 3 份快照
    std::deque<ScanValue> values;
    std::vector<std::uintptr_t> cands;
    bool have = false;
    int round = 0;
    std::string line;
    for (;;) {
        std::cout << std::format("[round {}] value> ", round + 1) << std::flush;
        if (!std::getline(std::cin, line)) break;
        line = Trim(line);
        if (line.empty()) continue;
        if (line == "q" || line == "quit" || line == "exit") break;
        if (line == "list") {
            if (have && !snaps.empty()) ListCandidates(snaps.back(), cands, type, mode, 100);
            else std::cout << "  no candidate set yet\n";
            continue;
        }
        const auto v = ParseScanValue(type, line);
        if (!v) {
            std::cout << std::format("  '{}' is not a valid {} value\n", line, type_s);
            continue;
        }
        if (mode != ScanMode::kExact && !values.empty() && AsInt(*v) == AsInt(values.back())) {
            std::cout << "  the value must change between rounds in xor/affine mode\n";
            continue;
        }

        snaps.push_back(cli::CaptureSnapshot(proc->pid, threads));
        values.push_back(*v);
        if (snaps.size() > 3) {
            snaps.pop_front();
            values.pop_front();
        }
        ++round;
        const std::size_t n = snaps.size();

        ScanResult r;
        if (mode == ScanMode::kExact) {
            r = have ? scanner.NextScanExact(snaps.back(), cands, *v) : scanner.FirstScanExact(snaps.back(), *v);
        } else if (mode == ScanMode::kXor) {
            if (n < 2) {
                std::cout << "  recorded; change the value and enter it again\n";
                continue;
            }
            const auto& s1 = snaps[n - 2];
            const auto& s2 = snaps[n - 1];
            r = have ? scanner.XorDiffFilter(cands, s1, s2, AsInt(values[n - 2]), AsInt(values[n - 1]), width)
                     : scanner.XorDiffScan(s1, s2, AsInt(values[n - 2]), AsInt(values[n - 1]), width);
        } else {
            if (n < 3) {
                std::cout << std::format("  recorded ({}/3); change the value and enter it again\n", n);
                continue;
            }
            const auto& s1 = snaps[n - 3];
            const auto& s2 = snaps[n - 2];
            const auto& s3 = snaps[n - 1];
            const std::int64_t v1 = AsInt(values[n - 3]);
            const std::int64_t v2 = AsInt(values[n - 2]);
            const std::int64_t v3 = AsInt(values[n - 1]);
            r = have ? scanner.AffineRatioFilter(cands, s1, s2, s3, v1, v2, v3, width)
                     : scanner.AffineRatioScan(s1, s2, s3, v1, v2, v3, width);
        }
        cands = std::move(r.addresses);
        have = true;
        std::cout << std::format("  {} -> {} candidates ({} / {}, {:.2f} ms)\n", r.stats.algorithm, cands.size(),
                                 ToString(r.stats.backend), r.stats.input_candidates ? "lookup" : "full scan",
                                 r.stats.elapsed_ms);
        if (cands.empty()) {
            std::cout << "  no candidates left: the value may be stored differently (try another --type or --mode)\n";
            break;
        }
        if (cands.size() <= 20) ListCandidates(snaps.back(), cands, type, mode, 20);
    }

    std::cout << std::format("\nfinal: {} candidate address(es)\n", cands.size());
    if (!snaps.empty()) ListCandidates(snaps.back(), cands, type, mode, 50);
    if (const auto out = a.Get("out")) {
        std::ofstream f(*out, std::ios::trunc);
        for (const auto c : cands) f << FormatAddress(c) << '\n';
        std::cout << "  written to " << *out << '\n';
    }
    return cands.empty() ? 1 : 0;
}

// =============================================================================
// pscan
// =============================================================================
std::vector<std::size_t> DisplayOrder(const std::vector<PointerChain>& chains, std::size_t top) {
    std::vector<std::size_t> idx(chains.size());
    std::iota(idx.begin(), idx.end(), std::size_t{0});
    const std::size_t k = std::min(top, idx.size());
    // 短链优先，其次按模块偏移 / 偏移序列（同深度下的稳定、可读顺序）
    std::partial_sort(idx.begin(), idx.begin() + static_cast<std::ptrdiff_t>(k), idx.end(),
                      [&](std::size_t x, std::size_t y) {
                          const PointerChain& a = chains[x];
                          const PointerChain& b = chains[y];
                          if (a.depth() != b.depth()) return a.depth() < b.depth();
                          if (a.module_name != b.module_name) return a.module_name < b.module_name;
                          if (a.module_offset != b.module_offset) return a.module_offset < b.module_offset;
                          return a.offsets < b.offsets;
                      });
    idx.resize(k);
    return idx;
}

int CmdPscan(const Args& a) {
    const auto target = a.GetHex("target");
    if (!target) throw std::invalid_argument("--target <hex address> is required");
    const int depth = static_cast<int>(a.GetInt("depth").value_or(5));
    const std::int64_t max_offset = static_cast<std::int64_t>(a.GetHex("max-offset").value_or(0x1000));
    const int kfwd = static_cast<int>(a.GetInt("kfwd").value_or(2));
    const auto threads = static_cast<unsigned>(a.GetInt("threads").value_or(0));
    const auto top = static_cast<std::size_t>(a.GetInt("top").value_or(20));
    const std::string out = a.GetOr("out", "chains.bin");

    const auto t0 = std::chrono::steady_clock::now();
    CSRPointerGraph graph;
    std::optional<MemorySnapshot> snap;
    ChainFileInfo info;
    if (const auto from = a.Get("from-graph")) {
        std::string err;
        const prof::Stopwatch sw;
        if (!CSRPointerGraph::LoadFromFile(*from, graph, err)) throw std::runtime_error(err);
        std::cout << std::format("pscan: offline graph {} ({} edges, {} static roots) loaded in {:.1f} ms\n", *from,
                                 graph.edge_count(), graph.static_slots().size(), sw.ElapsedMs());
        info.pid = graph.meta().pid;
        info.process = graph.meta().modules.empty() ? "" : graph.meta().modules.front().name;
    } else {
        std::string err;
        const auto proc = cli::ResolveProcess(a, err);
        if (!proc) throw std::runtime_error(err);
        info.pid = proc->pid;
        info.process = proc->image_name;
        std::cout << std::format("pscan: pid {} ({}), target {}\n", proc->pid, proc->image_name, FormatAddress(*target));
        snap.emplace(cli::CaptureSnapshot(proc->pid, threads));
        if (snap->FindRegion(*target) == nullptr) {
            std::cerr << "warning: the target address is not inside any captured writable region\n";
        }
        ExtractStats xs;
        std::vector<PointerEdge> edges = ExtractPointerEdges(*snap, ExtractConfig{true, threads}, &xs);
        std::cout << std::format("  extract : {} pointers from {:.1f} M words ({:.4f}% non-pointers rejected by AVX2), "
                                 "{:.1f} ms\n",
                                 xs.edges, static_cast<double>(xs.words_scanned) / 1e6,
                                 100.0 * xs.non_pointer_reject_ratio(), xs.elapsed_ms);
        GraphBuildStats bs;
        graph = CSRPointerGraph::Build(std::move(edges), GraphMetadata::FromSnapshot(*snap),
                                       CsrBuildConfig{EdgeSortAlgorithm::kRadix, threads}, &bs);
        std::cout << std::format("  graph   : CSR {} edges, {} static roots, {}, radix sort {:.1f} ms, total {:.1f} ms\n",
                                 bs.edges, bs.static_slots, cli::HumanBytes(bs.structure_bytes), bs.sort_ms,
                                 bs.total_ms);
    }
    if (const auto g = a.Get("save-graph")) {
        std::string err;
        if (!graph.SaveToFile(*g, err)) throw std::runtime_error(err);
        std::cout << "  graph saved to " << *g << '\n';
    }

    SolverConfig cfg = SolverConfig::For(SolverAlgorithm::kAsymmetricMitM);
    cfg.max_depth = depth;
    cfg.max_offset = max_offset;
    cfg.k_fwd = kfwd;
    cfg.threads = threads;
    cfg.max_results = static_cast<std::size_t>(a.GetInt("max-results").value_or(5'000'000));
    cfg.max_fwd_nodes = static_cast<std::size_t>(a.GetInt("max-fwd-nodes").value_or(2'000'000));
    cfg.timeout_ms = a.GetDouble("timeout-ms").value_or(0.0);
    std::vector<std::string> roots = a.GetAll("root-module");
    roots.erase(std::remove(roots.begin(), roots.end(), std::string()), roots.end());
    if (roots.empty() && !info.process.empty() && !a.Has("from-graph")) roots.push_back(info.process);
    if (std::find(roots.begin(), roots.end(), "all") != roots.end()) roots.clear();
    cfg.root_modules = roots;
    std::string roots_text = roots.empty() ? std::string("all modules") : std::string();
    for (const auto& r : roots) roots_text += (roots_text.empty() ? "" : ", ") + r;

    const SolveResult res = PointerSolver(cfg).Solve(graph, *target);
    const SolveStats& st = res.stats;
    std::cout << std::format("  solve   : AsymmetricMitM depth {} max_offset 0x{:X} k_fwd {} (effective {}), roots: {} "
                             "({} slots)\n",
                             depth, max_offset, kfwd, st.k_fwd_effective, roots_text, st.root_count);
    std::cout << std::format("            forward frontier {} nodes in {:.1f} ms; backward depth {}, {} expansions; "
                             "{} threads; {:.1f} ms total -> {}\n",
                             st.fwd_nodes, st.fwd_build_ms, st.bwd_depth, st.expansions, st.threads, st.elapsed_ms,
                             ToString(st.status));
    if (st.status != SolveStatus::kComplete) {
        std::cerr << "warning: the search stopped early; raise --max-results / --timeout-ms or tighten --depth / "
                     "--max-offset\n";
    }

    const std::vector<PointerChain> chains = res.ToPointerChains(graph.meta());
    std::cout << std::format("\n{} pointer chain(s); showing {}:\n", chains.size(), std::min(top, chains.size()));
    for (const std::size_t i : DisplayOrder(chains, top)) std::cout << "  " << chains[i].ToString() << '\n';

    info.target = *target;
    info.max_depth = depth;
    info.max_offset = max_offset;
    info.created_unix = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count());
    std::string err;
    if (!SaveChains(out, chains, info, err)) throw std::runtime_error(err);
    const double total = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    std::cout << std::format("\nsaved {} chains to {} (end-to-end {:.1f} ms)\n", chains.size(), out, total);
    return chains.empty() ? 1 : 0;
}

// =============================================================================
// rescan
// =============================================================================
int CmdRescan(const Args& a) {
    const auto target = a.GetHex("target");
    if (!target) throw std::invalid_argument("--target <hex address> is required");
    const auto in = a.Get("in");
    if (!in) throw std::invalid_argument("--in <chains.bin> is required");
    const auto threads = static_cast<unsigned>(a.GetInt("threads").value_or(0));
    const auto top = static_cast<std::size_t>(a.GetInt("top").value_or(50));

    std::vector<PointerChain> chains;
    ChainFileInfo info;
    std::string err;
    if (!LoadChains(*in, chains, &info, err)) throw std::runtime_error(err);
    const auto proc = cli::ResolveProcess(a, err);
    if (!proc) throw std::runtime_error(err);
    std::cout << std::format("rescan: {} chains from {} (recorded from {} pid {}, target {})\n", chains.size(), *in,
                             info.process, info.pid, FormatAddress(info.target));
    std::cout << std::format("        new process pid {} ({}), new target {}\n", proc->pid, proc->image_name,
                             FormatAddress(*target));
    const MemorySnapshot snap = cli::CaptureSnapshot(proc->pid, threads);
    const RescanResult rr = RescanChains(chains, snap, *target, threads == 0 ? 0u : threads);
    std::cout << std::format("  {} -> {} alive  (broken dereference {}, wrong target {}, module missing {}) in {:.2f} ms\n",
                             rr.stats.input, rr.stats.alive, rr.stats.broken_deref, rr.stats.wrong_target,
                             rr.stats.module_missing, rr.stats.elapsed_ms);
    std::cout << std::format("\nsurviving chains (showing {}):\n", std::min(top, rr.alive.size()));
    for (const std::size_t i : DisplayOrder(rr.alive, top)) std::cout << "  " << rr.alive[i].ToString() << '\n';

    if (const auto out = a.Get("out")) {
        ChainFileInfo next = info;
        next.process = proc->image_name;
        next.pid = proc->pid;
        next.target = *target;
        if (!SaveChains(*out, rr.alive, next, err)) throw std::runtime_error(err);
        std::cout << std::format("\nsaved {} chains to {}\n", rr.alive.size(), *out);
    }
    return rr.alive.empty() ? 1 : 0;
}

}  // namespace

int main(int argc, char** argv) {
    ::SetConsoleOutputCP(CP_UTF8);
    if (argc < 2 || std::string_view(argv[1]) == "help" || std::string_view(argv[1]) == "--help") {
        PrintUsage();
        return argc < 2 ? 2 : 0;
    }
    const std::string_view cmd = argv[1];
    try {
        const Args args(argc, argv, 2);
        std::vector<std::string_view> known;
        if (cmd == "scan") {
            known = {"process", "pid", "type", "mode", "threads", "out"};
        } else if (cmd == "pscan") {
            known = {"process", "pid", "from-graph", "target", "depth", "max-offset", "kfwd", "root-module", "threads",
                     "max-results", "max-fwd-nodes", "timeout-ms", "top", "out", "save-graph"};
        } else if (cmd == "rescan") {
            known = {"process", "pid", "target", "in", "out", "threads", "top"};
        } else if (cmd == "bench") {
            known = {"out-dir", "reps", "timeout-ms", "noise", "stale", "ballast-mb", "soup-mb", "max-offset", "threads"};
        } else {
            std::cerr << "unknown command '" << cmd << "'\n\n";
            PrintUsage();
            return 2;
        }
        if (const auto bad = args.Unknown(known); !bad.empty()) {
            throw std::invalid_argument(std::format("unknown option --{} for '{}'", bad.front(), cmd));
        }
        EnableDebugPrivilege();
        if (cmd == "scan") return CmdScan(args);
        if (cmd == "pscan") return CmdPscan(args);
        if (cmd == "rescan") return CmdRescan(args);
        return mpl::cli::RunBench(args);
    } catch (const std::invalid_argument& e) {
        std::cerr << "error: " << e.what() << "\n(run `mem_pointer_cli help` for usage)\n";
        return 2;
    } catch (const std::exception& e) {
        std::cerr << "error: " << e.what() << '\n';
        return 1;
    }
}
