// =============================================================================
// core/pointer_solver.h —— 多级指针链求解器
//
// 链语义（与 target_sim / Cheat Engine 一致）：
//     s0 = module_base + module_offset                    （静态根槽位）
//     s(i+1) = *s(i) + off(i)          i = 0 .. d-2        （中间指针槽位）
//     T      = *s(d-1) + off(d-1)                         （目标数据地址）
//   深度 d = 偏移个数 = 反向回溯步数；off(d-1) 为 "叶偏移"，其余为 "指针偏移"。
//
// 反向一步：在 cur 处，找所有 dst ∈ [cur - max_offset, cur] 的边 (src, dst)，
//            偏移 = cur - dst，前驱槽位 = src。
// 正向一步：在槽位 x（值为 p）处，找所有 src ∈ [p, p + max_offset] 的边，
//            偏移 = src - p，后继槽位 = src。
//
// 剪枝（Mode 2 / 3，全部保持结果集合不变 —— 只裁掉不满足约束的分支）：
//   (1) 对齐：叶偏移 % leaf_align == 0，指针偏移 % ptr_align == 0
//   (2) 环检测：同一条链内槽位不重复
//   (3) 死端记忆化：(槽位, 剩余深度) 已证明无法到达静态根 / 正向前沿 → 直接返回。
//       子树内若因环检测剪过枝，结果与路径相关，此时不写入记忆（保证正确性）。
//
// MitM 唯一性规则（每条链恰好产生一次，因此 Mode 3 与 Mode 2 结果集合相等）：
//   B = max_depth - k_eff 为反向层数。
//   - 反向 b < B 时：槽位属于静态根 R → 产出（链深 d = b）
//   - 反向 b = B 时：与正向前沿 FwdFrontier（第 0..k_eff 层，第 0 层即 R）求交 → 产出（d = j + B）
//   正向前沿超过 max_fwd_nodes 时整层丢弃并令 k_eff 减一（B 相应加一），召回率不受影响。
// =============================================================================
#pragma once

#include "common/types.h"
#include "core/csr_pointer_graph.h"
#include "core/memory_snapshot.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

namespace mpl {

enum class SolveStatus : std::uint8_t { kComplete, kTimeout, kResultCap };

constexpr std::string_view ToString(SolveStatus s) noexcept {
    switch (s) {
        case SolveStatus::kComplete:  return "OK";
        case SolveStatus::kTimeout:   return "TIMEOUT";
        case SolveStatus::kResultCap: return "CAPPED";
    }
    return "?";
}

// 紧凑链：静态根槽位地址 + 偏移池中的一段（偏移按正向顺序 off0..off(d-1)）
struct CompactChain {
    std::uint64_t root_slot = 0;
    std::uint32_t offset_begin = 0;
    std::uint8_t depth = 0;
};

struct SolveStats {
    SolverAlgorithm algorithm = SolverAlgorithm::kAsymmetricMitM;
    SolveStatus status = SolveStatus::kComplete;
    unsigned threads = 1;
    double elapsed_ms = 0.0;        // 总耗时（含正向前沿构建）
    double fwd_build_ms = 0.0;      // MitM 正向前沿构建
    std::size_t root_count = 0;     // 参与的静态根槽位数
    int k_fwd_effective = 0;        // MitM 实际正向层数（熔断后可能小于配置）
    int bwd_depth = 0;              // 反向最大层数
    std::uint64_t fwd_nodes = 0;    // 正向前沿条目数
    std::uint64_t expansions = 0;   // 反向展开的节点次数
    std::uint64_t range_queries = 0;
    std::uint64_t edges_examined = 0;
    std::uint64_t pruned_alignment = 0;
    std::uint64_t pruned_cycle = 0;
    std::uint64_t memo_hits = 0;
    std::uint64_t memo_entries = 0;
};

class SolveResult {
public:
    std::vector<CompactChain> chains;
    std::vector<std::int32_t> offsets;  // 偏移池
    SolveStats stats;

    [[nodiscard]] std::size_t size() const noexcept { return chains.size(); }
    [[nodiscard]] std::span<const std::int32_t> OffsetsOf(const CompactChain& c) const noexcept {
        return {offsets.data() + c.offset_begin, c.depth};
    }
    [[nodiscard]] PointerChain ToPointerChain(std::size_t index, const GraphMetadata& meta) const;
    [[nodiscard]] std::vector<PointerChain> ToPointerChains(const GraphMetadata& meta) const;
    // chain.module_name + module_offset 在 meta 中解析为根槽位后比较
    [[nodiscard]] bool Contains(const PointerChain& chain, const GraphMetadata& meta) const;
    // 规范化（排序后的 [root_slot, off0, ...] 列表）；仅适合小结果集，大结果集请用 SameChainSet
    [[nodiscard]] std::vector<std::vector<std::int64_t>> CanonicalSorted() const;
    // 精确集合比较：对两侧的下标置换按 (root_slot, offsets) 字典序排序后逐条比较，额外内存 4 B/链
    [[nodiscard]] bool SameChainSet(const SolveResult& other) const;
    [[nodiscard]] bool IsSubsetOf(const SolveResult& other) const;
};

class PointerSolver {
public:
    explicit PointerSolver(SolverConfig config) : config_(std::move(config)) {}

    [[nodiscard]] const SolverConfig& config() const noexcept { return config_; }

    // Mode 0 专用
    [[nodiscard]] SolveResult Solve(const MapPointerGraph& graph, std::uint64_t target) const;
    // Mode 1 / 2 / 3
    [[nodiscard]] SolveResult Solve(const CSRPointerGraph& graph, std::uint64_t target) const;

private:
    SolverConfig config_;
};

// ---------------------------------------------------------------------------
// 跨会话重启收敛：在新进程快照中按 "模块名 + 偏移" 逐级解引用
// ---------------------------------------------------------------------------
struct RescanStats {
    std::size_t input = 0;
    std::size_t alive = 0;
    std::size_t module_missing = 0;    // 新进程中找不到该模块
    std::size_t broken_deref = 0;      // 某一级读到未快照 / 非法地址
    std::size_t wrong_target = 0;      // 能解析，但不指向新目标
    double elapsed_ms = 0.0;
};

struct RescanResult {
    std::vector<PointerChain> alive;
    RescanStats stats;
};

// 在快照中解析一条链，返回最终地址
[[nodiscard]] std::optional<std::uint64_t> ResolveChain(const PointerChain& chain, const MemorySnapshot& snap);

[[nodiscard]] RescanResult RescanChains(std::span<const PointerChain> chains, const MemorySnapshot& snap,
                                        std::uint64_t target, unsigned threads = 1);

// ---------------------------------------------------------------------------
// 候选链文件（pscan → rescan 的跨会话载体）
//   魔数 "MPLCHN01" + 版本 + 元信息 + 链列表 + 64 位分组 FNV-1a 校验和
//   链以 "模块名 + 模块偏移 + 偏移序列" 存储，与 ASLR 基址无关
// ---------------------------------------------------------------------------
struct ChainFileInfo {
    std::string process;          // 产生该文件的进程映像名
    std::uint32_t pid = 0;
    std::uint64_t target = 0;     // 首轮目标地址（仅供参考，重启后会变）
    std::uint64_t created_unix = 0;
    std::int32_t max_depth = 0;
    std::int64_t max_offset = 0;
};

bool SaveChains(const std::filesystem::path& path, std::span<const PointerChain> chains, const ChainFileInfo& info,
                std::string& error);
bool LoadChains(const std::filesystem::path& path, std::vector<PointerChain>& chains, ChainFileInfo* info,
                std::string& error);

}  // namespace mpl
