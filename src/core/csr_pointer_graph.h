// =============================================================================
// core/csr_pointer_graph.h —— 紧凑指针图
//
//   1) ExtractPointerEdges：按 8 字节步长遍历快照所有可读写区域，
//      AVX2 范围粗筛 [min_valid, max_valid] → 二分查找确认 dst 落在已提交区域，
//      得到按 src 升序的 (src, dst) 有向边；同时依据 PE 节表标记静态根集合 R。
//   2) MapPointerGraph（Baseline）：std::map<dst, vector<src>> 反向映射。
//   3) CSRPointerGraph（优化版）：
//        fwd_ 按 src 排序、rev_ 按 dst 排序的连续 16 字节边数组；
//        排序可选 std::sort 或并行 LSD 基数排序（11 位一趟，跳过全同一位段）；
//        再以 4 KiB 页为 "行" 建立 CSR 行指针（pages_ + page_ptr_），
//        RangeQuery 先在很小的页表上二分，再在单页内二分。
//      支持二进制落盘 / 加载（魔数 + 版本 + 模块表 + 静态根 + 边数组 + 校验和），
//      使跨进程重启后的 Pointer Rescan 可以离线复用首轮建图。
// =============================================================================
#pragma once

#include "common/types.h"
#include "core/memory_snapshot.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace mpl {

// ---------------------------------------------------------------------------
// 图元数据：模块表 + 静态区间（从快照复制，使图可脱离快照独立求解 / 落盘）
// ---------------------------------------------------------------------------
struct GraphMetadata {
    std::uint32_t pid = 0;
    std::vector<ModuleInfo> modules;         // 按 base 升序
    std::vector<StaticRange> static_ranges;  // 按 begin 升序

    [[nodiscard]] static GraphMetadata FromSnapshot(const MemorySnapshot& snap);

    [[nodiscard]] const StaticRange* FindStaticRange(std::uint64_t addr) const noexcept;
    [[nodiscard]] const ModuleInfo* FindModule(std::uint64_t addr) const noexcept;
    [[nodiscard]] const ModuleInfo* FindModuleByName(std::string_view name) const noexcept;

    friend bool operator==(const GraphMetadata&, const GraphMetadata&) = default;
};

// ---------------------------------------------------------------------------
// 指针提取
// ---------------------------------------------------------------------------
struct ExtractConfig {
    bool use_avx2 = true;
    unsigned threads = 0;  // 0 = hardware_concurrency
};

struct ExtractStats {
    bool avx2 = false;
    unsigned threads = 0;
    std::uint64_t words_scanned = 0;      // 8 字节字总数
    std::uint64_t coarse_candidates = 0;  // 通过 [min, max] 粗筛的字数
    std::uint64_t edges = 0;              // 通过区域二分确认的合法指针
    double elapsed_ms = 0.0;

    [[nodiscard]] double coarse_reject_ratio() const noexcept {
        return words_scanned != 0 ? 1.0 - static_cast<double>(coarse_candidates) / static_cast<double>(words_scanned)
                                  : 0.0;
    }
    // 粗筛对 "非指针字" 的剔除率：(非指针字中被粗筛直接拒绝的数量) / 非指针字总数
    [[nodiscard]] double non_pointer_reject_ratio() const noexcept {
        const std::uint64_t non_ptr = words_scanned - edges;
        const std::uint64_t leaked = coarse_candidates - edges;  // 通过粗筛但二分确认失败
        return non_ptr != 0 ? 1.0 - static_cast<double>(leaked) / static_cast<double>(non_ptr) : 1.0;
    }
};

// 返回按 src_addr 严格升序的边（每个 src 至多一条：一个 8 字节槽只能存一个值）
[[nodiscard]] std::vector<PointerEdge> ExtractPointerEdges(const MemorySnapshot& snap, const ExtractConfig& config,
                                                           ExtractStats* stats = nullptr);

// ---------------------------------------------------------------------------
// 建图统计
// ---------------------------------------------------------------------------
struct GraphBuildStats {
    std::string_view structure;   // "std::map" / "CSR"
    std::string_view sort;        // "-" / "std::sort" / "radix"
    unsigned threads = 1;
    std::uint64_t edges = 0;
    std::uint64_t static_slots = 0;
    double sort_ms = 0.0;
    double index_ms = 0.0;
    double total_ms = 0.0;
    std::size_t structure_bytes = 0;  // 结构自身占用（估算 / 精确）
};

// ---------------------------------------------------------------------------
// Baseline：std::map<dst, vector<src>>
// ---------------------------------------------------------------------------
class MapPointerGraph {
public:
    [[nodiscard]] static MapPointerGraph Build(std::span<const PointerEdge> edges, GraphMetadata meta,
                                               GraphBuildStats* stats = nullptr);

    // dst ∈ [dst_lo, dst_hi]（闭区间）的所有边
    template <class Fn>
    void ForEachInRange(std::uint64_t dst_lo, std::uint64_t dst_hi, Fn&& fn) const {
        for (auto it = rev_.lower_bound(dst_lo); it != rev_.end() && it->first <= dst_hi; ++it) {
            for (const std::uint64_t src : it->second) fn(PointerEdge{src, it->first});
        }
    }

    [[nodiscard]] const GraphMetadata& meta() const noexcept { return meta_; }
    [[nodiscard]] const std::vector<std::uint64_t>& static_slots() const noexcept { return static_slots_; }
    [[nodiscard]] std::uint64_t edge_count() const noexcept { return edge_count_; }
    [[nodiscard]] std::size_t key_count() const noexcept { return rev_.size(); }
    // 估算：红黑树节点（含 key + vector 头）+ vector 堆块（含分配器头部）
    [[nodiscard]] std::size_t ApproxMemoryBytes() const noexcept;

private:
    std::map<std::uint64_t, std::vector<std::uint64_t>> rev_;
    std::vector<std::uint64_t> static_slots_;
    GraphMetadata meta_;
    std::uint64_t edge_count_ = 0;
};

// ---------------------------------------------------------------------------
// 优化版：CSR
// ---------------------------------------------------------------------------
enum class EdgeSortAlgorithm : std::uint8_t { kStdSort, kRadix };

constexpr std::string_view ToString(EdgeSortAlgorithm s) noexcept {
    return s == EdgeSortAlgorithm::kStdSort ? "std::sort" : "radix";
}

struct CsrBuildConfig {
    EdgeSortAlgorithm sort = EdgeSortAlgorithm::kRadix;
    unsigned threads = 0;  // 基数排序线程数；0 = hardware_concurrency（std::sort 恒为单线程）
};

class CSRPointerGraph {
public:
    // edges 按值传入（可 std::move 以避免复制）；不要求预先有序
    [[nodiscard]] static CSRPointerGraph Build(std::vector<PointerEdge> edges, GraphMetadata meta,
                                               const CsrBuildConfig& config, GraphBuildStats* stats = nullptr);

    // dst ∈ [dst_lo, dst_hi]：返回 rev_ 中连续的一段（按 dst, src 升序）
    [[nodiscard]] std::span<const PointerEdge> RangeQueryRev(std::uint64_t dst_lo, std::uint64_t dst_hi) const noexcept;
    // src ∈ [src_lo, src_hi]：返回 fwd_ 中连续的一段（按 src 升序）
    [[nodiscard]] std::span<const PointerEdge> RangeQueryFwd(std::uint64_t src_lo, std::uint64_t src_hi) const noexcept;

    // 与 MapPointerGraph 相同的遍历接口，便于求解器模板复用
    template <class Fn>
    void ForEachInRange(std::uint64_t dst_lo, std::uint64_t dst_hi, Fn&& fn) const {
        for (const PointerEdge& e : RangeQueryRev(dst_lo, dst_hi)) fn(e);
    }

    [[nodiscard]] const std::vector<PointerEdge>& forward() const noexcept { return fwd_; }
    [[nodiscard]] const std::vector<PointerEdge>& reverse() const noexcept { return rev_; }
    [[nodiscard]] const std::vector<std::uint64_t>& static_slots() const noexcept { return static_slots_; }
    [[nodiscard]] const GraphMetadata& meta() const noexcept { return meta_; }
    [[nodiscard]] std::uint64_t edge_count() const noexcept { return fwd_.size(); }
    [[nodiscard]] std::size_t MemoryBytes() const noexcept;

    bool SaveToFile(const std::filesystem::path& path, std::string& error) const;
    static bool LoadFromFile(const std::filesystem::path& path, CSRPointerGraph& out, std::string& error);

    friend bool operator==(const CSRPointerGraph& a, const CSRPointerGraph& b) noexcept {
        return a.meta_ == b.meta_ && a.static_slots_ == b.static_slots_ && a.fwd_ == b.fwd_ && a.rev_ == b.rev_;
    }

private:
    struct PageIndex {
        std::vector<std::uint64_t> pages;  // 唯一页号（key >> 12），升序
        std::vector<std::size_t> ptr;      // CSR 行指针，size = pages.size() + 1
    };

    void BuildIndexes();
    void CollectStaticSlots();

    std::vector<PointerEdge> fwd_;
    std::vector<PointerEdge> rev_;
    PageIndex fwd_index_;
    PageIndex rev_index_;
    std::vector<std::uint64_t> static_slots_;
    GraphMetadata meta_;
};

// 并行 LSD 基数排序（稳定）。by_dst = true 时按 dst 排序，否则按 src 排序。
void RadixSortEdges(std::vector<PointerEdge>& edges, bool by_dst, unsigned threads);

}  // namespace mpl
