// =============================================================================
// common/types.h
//   mem-pointer-lab 全工程共享的基础类型：
//     - MemoryRegion      : 目标进程内存区域快照
//     - PointerEdge       : 指针图的一条边（16 字节紧凑对齐，便于 SIMD / 基数排序）
//     - PointerChain      : 多级指针链  module+offset -> [off1, off2, ...]
//     - SolverConfig      : 求解器配置（Baseline / 优化版及消融开关）
//     - BenchmarkMetrics  : 一次实验的计时 + 峰值内存 + 命中情况，可直接导出 CSV
// =============================================================================
#pragma once

#include <cstddef>
#include <cstdint>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

static_assert(sizeof(void*) == 8, "mem-pointer-lab only supports x64 targets");

namespace mpl {

using Address = std::uintptr_t;

inline constexpr std::size_t kPointerSize = 8;

// x64 Windows 用户态规范地址上界（47 位用户空间）
inline constexpr std::uint64_t kUserSpaceMin = 0x0000'0000'0001'0000ull;
inline constexpr std::uint64_t kUserSpaceMax = 0x0000'7FFF'FFFF'FFFFull;

// ---------------------------------------------------------------------------
// 数值类型
// ---------------------------------------------------------------------------
enum class ValueType : std::uint8_t { kInt32, kInt64, kFloat, kDouble };

constexpr std::size_t ValueSize(ValueType t) noexcept {
    switch (t) {
        case ValueType::kInt32:  return 4;
        case ValueType::kInt64:  return 8;
        case ValueType::kFloat:  return 4;
        case ValueType::kDouble: return 8;
    }
    return 0;
}

constexpr std::string_view ToString(ValueType t) noexcept {
    switch (t) {
        case ValueType::kInt32:  return "int32";
        case ValueType::kInt64:  return "int64";
        case ValueType::kFloat:  return "float";
        case ValueType::kDouble: return "double";
    }
    return "unknown";
}

// ---------------------------------------------------------------------------
// 目标数值的混淆模式（靶场与扫描器共用）
//   none   : stored = v
//   xor    : stored = v ^ key                 —— 由 XOR 差分消元识别
//   affine : stored = a * v + b  (mod 2^32)   —— 由仿射三态比值扫描识别
// ---------------------------------------------------------------------------
enum class ObfuscationMode : std::uint8_t { kNone, kXor, kAffine };

constexpr std::string_view ToString(ObfuscationMode m) noexcept {
    switch (m) {
        case ObfuscationMode::kNone:   return "none";
        case ObfuscationMode::kXor:    return "xor";
        case ObfuscationMode::kAffine: return "affine";
    }
    return "unknown";
}

constexpr std::optional<ObfuscationMode> ParseObfuscationMode(std::string_view s) noexcept {
    if (s == "none")   return ObfuscationMode::kNone;
    if (s == "xor")    return ObfuscationMode::kXor;
    if (s == "affine") return ObfuscationMode::kAffine;
    return std::nullopt;
}

// ---------------------------------------------------------------------------
// MemoryRegion：VirtualQueryEx 过滤后读取到本地的一段连续内存
// ---------------------------------------------------------------------------
struct MemoryRegion {
    std::uintptr_t base_addr = 0;
    std::size_t size = 0;
    std::uint32_t protect = 0;          // PAGE_* 保护属性
    std::vector<std::uint8_t> data;     // 本地副本（size 字节，读取失败的页填 0）
    std::uint32_t type = 0;             // MEM_PRIVATE / MEM_IMAGE / MEM_MAPPED
    std::uint64_t unreadable_bytes = 0; // 读取失败（已填 0）的字节数

    [[nodiscard]] std::uintptr_t end_addr() const noexcept { return base_addr + size; }
    [[nodiscard]] bool Contains(std::uintptr_t addr) const noexcept {
        return addr >= base_addr && addr < base_addr + size;
    }
    [[nodiscard]] bool Contains(std::uintptr_t addr, std::size_t len) const noexcept {
        return addr >= base_addr && len <= size && addr - base_addr <= size - len;
    }
};

// ---------------------------------------------------------------------------
// PointerEdge：src 处存放的 8 字节值 == dst（指向另一可读区域）
// 16 字节对齐，保证一条 cache line 4 条边、AVX2 一次装载 2 条边
// ---------------------------------------------------------------------------
// 不带默认成员初始化器 → 平凡类型，可无初始化批量分配（基数排序临时缓冲）
struct alignas(16) PointerEdge {
    std::uint64_t src_addr;
    std::uint64_t dst_addr;

    friend constexpr bool operator==(const PointerEdge&, const PointerEdge&) noexcept = default;
};

static_assert(sizeof(PointerEdge) == 16, "PointerEdge must stay 16 bytes");
static_assert(alignof(PointerEdge) == 16, "PointerEdge must be 16-byte aligned");
static_assert(std::is_trivially_copyable_v<PointerEdge>, "PointerEdge is serialized with raw memcpy");
static_assert(std::is_standard_layout_v<PointerEdge>);
static_assert(std::is_trivial_v<PointerEdge>, "PointerEdge must be trivial for uninitialized buffers");

// ---------------------------------------------------------------------------
// 偏移格式化：负偏移输出为 -0x..，避免 INT64_MIN 取负的未定义行为
// ---------------------------------------------------------------------------
inline std::string FormatOffset(std::int64_t off) {
    if (off < 0) {
        const std::uint64_t mag = std::uint64_t{0} - static_cast<std::uint64_t>(off);
        return std::format("-0x{:X}", mag);
    }
    return std::format("0x{:X}", static_cast<std::uint64_t>(off));
}

inline std::string FormatAddress(std::uint64_t addr) { return std::format("0x{:016X}", addr); }

// ---------------------------------------------------------------------------
// PointerChain：[[module+module_offset] + off1] + off2 ... + offN = 目标地址
//   offsets.size() == 链深度；最后一个偏移不解引用，直接得到目标地址
// ---------------------------------------------------------------------------
struct PointerChain {
    std::string module_name;
    std::uintptr_t module_offset = 0;
    std::vector<std::int64_t> offsets;

    [[nodiscard]] std::size_t depth() const noexcept { return offsets.size(); }

    // Cheat-Engine 风格文本： "game.exe"+0x1A2B0 -> [0x88, 0x10, 0x1C4]
    [[nodiscard]] std::string ToString() const {
        std::string s = std::format("\"{}\"+0x{:X} -> [", module_name, module_offset);
        for (std::size_t i = 0; i < offsets.size(); ++i) {
            if (i != 0) s += ", ";
            s += FormatOffset(offsets[i]);
        }
        s += ']';
        return s;
    }

    friend bool operator==(const PointerChain&, const PointerChain&) = default;
};

// FNV-1a，用于结果去重（unordered_set<PointerChain, PointerChainHash>）
struct PointerChainHash {
    [[nodiscard]] std::size_t operator()(const PointerChain& c) const noexcept {
        std::uint64_t h = 0xCBF29CE484222325ull;
        auto mix = [&h](std::uint64_t v) noexcept {
            for (int i = 0; i < 8; ++i) {
                h ^= (v >> (i * 8)) & 0xFFu;
                h *= 0x100000001B3ull;
            }
        };
        for (const char ch : c.module_name) mix(static_cast<unsigned char>(ch));
        mix(c.module_offset);
        for (const std::int64_t o : c.offsets) mix(static_cast<std::uint64_t>(o));
        return static_cast<std::size_t>(h);
    }
};

// ---------------------------------------------------------------------------
// SolverConfig：指针链求解的控制变量（论文第 5 章逐层消融）
//   Mode 0  kBaselineMapDFS  : std::map 反向图 + 单线程单向反向 DFS（仅 max_depth / max_offset）
//   Mode 1  kCSRBwdOnly      : CSR 反向图 + 单向反向搜索（无对齐剪枝、允许环）
//   Mode 2  kCSRBwdPruned    : Mode 1 + 对齐剪枝（leaf_align / ptr_align）+ 环检测 + 死端记忆化
//   Mode 3  kAsymmetricMitM  : Mode 2 约束 + 静态根正向受限展开（k_fwd）+ 反向并行回溯求交
//   Mode 0≡1、Mode 2≡3 在相同约束下结果集合严格相等（test_stage3 断言）。
// ---------------------------------------------------------------------------
enum class SolverAlgorithm : std::uint8_t {
    kBaselineMapDFS = 0,
    kCSRBwdOnly = 1,
    kCSRBwdPruned = 2,
    kAsymmetricMitM = 3,
};

constexpr std::string_view ToString(SolverAlgorithm a) noexcept {
    switch (a) {
        case SolverAlgorithm::kBaselineMapDFS: return "BaselineMapDFS";
        case SolverAlgorithm::kCSRBwdOnly:     return "CSRBwdOnly";
        case SolverAlgorithm::kCSRBwdPruned:   return "CSRBwdPruned";
        case SolverAlgorithm::kAsymmetricMitM: return "AsymmetricMitM";
    }
    return "unknown";
}

struct SolverConfig {
    SolverAlgorithm algorithm = SolverAlgorithm::kAsymmetricMitM;

    int max_depth = 5;                          // 链最大深度（偏移个数），上限 16
    std::int64_t max_offset = 0x1000;           // 每层允许的最大非负偏移
    std::uint32_t leaf_align = 4;               // 最末级偏移（指向数据字段）的对齐要求
    std::uint32_t ptr_align = 8;                // 中间级偏移（指向指针字段）的对齐要求

    int k_fwd = 2;                              // MitM 正向展开层数
    std::size_t max_fwd_nodes = 2'000'000;      // 正向前沿熔断阈值：超限则整层回退，k_fwd 自动减 1
    std::size_t max_results = 5'000'000;        // 候选链上限（超出标记 kResultCap）
    double timeout_ms = 0.0;                    // 0 = 不限时
    unsigned threads = 0;                       // 仅 MitM 使用；0 = hardware_concurrency
    std::vector<std::string> root_modules;      // 静态根只取这些模块（不区分大小写）；空 = 全部模块

    [[nodiscard]] bool prunes() const noexcept { return algorithm >= SolverAlgorithm::kCSRBwdPruned; }

    [[nodiscard]] static SolverConfig For(SolverAlgorithm a) {
        SolverConfig c;
        c.algorithm = a;
        if (a != SolverAlgorithm::kAsymmetricMitM) c.threads = 1;
        return c;
    }

    // 写入 CSV mode 列
    [[nodiscard]] std::string AblationTag() const { return std::string(ToString(algorithm)); }
};

// ---------------------------------------------------------------------------
// BenchmarkMetrics：单次实验结果，一行 CSV
// ---------------------------------------------------------------------------
inline std::string CsvEscape(std::string_view s) {
    if (s.find_first_of(",\"\r\n") == std::string_view::npos) return std::string(s);
    std::string out;
    out.reserve(s.size() + 2);
    out += '"';
    for (const char ch : s) {
        if (ch == '"') out += '"';
        out += ch;
    }
    out += '"';
    return out;
}

struct BenchmarkMetrics {
    std::string mode;                   // SolverConfig::AblationTag()
    int depth = 0;
    unsigned threads = 0;

    double snapshot_ms = 0.0;           // 内存快照（VirtualQueryEx + ReadProcessMemory）
    double graph_build_ms = 0.0;        // 指针提取 + 排序 + 建图
    double search_ms = 0.0;             // 指针链求解
    double peak_memory_mb = 0.0;        // 实验期间扫描器自身峰值私有提交内存（MiB）

    std::uint64_t total_candidates = 0; // 求解得到的候选链数量
    bool ground_truth_hit = false;      // 候选中是否包含靶场导出的真实链
    std::string status = "OK";          // OK / TIMEOUT / CAPPED（非 OK 时 ground_truth_hit 无意义）

    [[nodiscard]] double total_ms() const noexcept { return snapshot_ms + graph_build_ms + search_ms; }

    [[nodiscard]] static constexpr std::string_view CsvHeader() noexcept {
        return "mode,depth,threads,snapshot_ms,graph_build_ms,search_ms,"
               "peak_memory_mb,total_candidates,ground_truth_hit,status";
    }

    [[nodiscard]] std::string ToCsvRow() const {
        return std::format("{},{},{},{:.3f},{:.3f},{:.3f},{:.2f},{},{},{}",
                           CsvEscape(mode), depth, threads, snapshot_ms, graph_build_ms,
                           search_ms, peak_memory_mb, total_candidates,
                           ground_truth_hit ? 1 : 0, CsvEscape(status));
    }
};

}  // namespace mpl
