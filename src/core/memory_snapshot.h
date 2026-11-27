// =============================================================================
// core/memory_snapshot.h —— 虚拟内存快照层
//
//   1) VirtualQueryEx 枚举目标进程地址空间，按 State / Protect / Type 过滤
//   2) EnumProcessModulesEx + 远程 PE 节表解析，记录各模块可读写静态数据段
//      （.data / .bss 等），作为阶段三指针求解的静态根集合 R
//   3) 超大区域按 chunk_size 切块，thread_count 个线程并发 ReadProcessMemory
//   4) 区域按 base_addr 升序，FindRegion 二分查找，ReadValue<T> 离线读取
//
//   快照完成后不再持有目标进程句柄：之后的扫描 / 建图全部是离线计算，
//   可重复、可序列化，也不会被目标进程状态变化干扰。
// =============================================================================
#pragma once

#include "common/types.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace mpl {

enum class RegionFilter : std::uint8_t {
    kWritableOnly,  // 仅可读写数据区（RW / WC / RWX / WCX）—— 指针与动态数值只会在这里
    kAllReadable,   // 所有可读区（额外包含 R / RX，如 .rdata / .text）
};

constexpr std::string_view ToString(RegionFilter f) noexcept {
    return f == RegionFilter::kWritableOnly ? "writable" : "readable";
}

struct SnapshotConfig {
    RegionFilter filter = RegionFilter::kWritableOnly;
    std::size_t chunk_size = std::size_t{2} << 20;  // 2 MiB 分块
    unsigned thread_count = 1;                      // 0 = hardware_concurrency
    bool include_private = true;                    // MEM_PRIVATE（堆 / 栈 / VirtualAlloc）
    bool include_image = true;                      // MEM_IMAGE（模块内 .data 等）
    bool include_mapped = false;                    // MEM_MAPPED（文件映射，通常与游戏数据无关）
    std::size_t max_region_size = 0;                // >0 时跳过超过该尺寸的区域
    bool collect_modules = true;                    // 是否解析模块与 PE 节表
};

struct ModuleSection {
    std::string name;
    std::uintptr_t begin = 0;
    std::uintptr_t end = 0;           // 开区间
    std::uint32_t characteristics = 0;

    [[nodiscard]] bool readable() const noexcept;
    [[nodiscard]] bool writable() const noexcept;
    [[nodiscard]] bool executable() const noexcept;

    friend bool operator==(const ModuleSection&, const ModuleSection&) = default;
};

struct ModuleInfo {
    std::string name;                 // 例如 target_sim.exe
    std::string path;                 // 完整路径（UTF-8）
    std::uintptr_t base = 0;
    std::size_t size = 0;             // SizeOfImage
    std::vector<ModuleSection> sections;
    bool pe_parsed = false;

    [[nodiscard]] bool Contains(std::uintptr_t addr) const noexcept { return addr >= base && addr - base < size; }

    friend bool operator==(const ModuleInfo&, const ModuleInfo&) = default;
};

// 静态根候选区间：模块中 "可读 + 可写 + 不可执行" 的节
struct StaticRange {
    std::uintptr_t begin = 0;
    std::uintptr_t end = 0;           // 开区间
    std::size_t module_index = 0;     // 指向 MemorySnapshot::modules()
    std::string section;

    [[nodiscard]] bool Contains(std::uintptr_t addr) const noexcept { return addr >= begin && addr < end; }

    friend bool operator==(const StaticRange&, const StaticRange&) = default;
};

struct SnapshotStats {
    std::size_t regions_seen = 0;        // VirtualQueryEx 返回的区域总数
    std::size_t region_count = 0;        // 过滤后保留的区域
    std::size_t chunk_count = 0;
    std::size_t failed_chunks = 0;       // 整块读取失败、回退逐页读取的块数
    std::uint64_t bytes_total = 0;       // 保留区域总字节
    std::uint64_t bytes_unreadable = 0;  // 读取失败填 0 的字节
    unsigned threads = 0;

    double enumerate_ms = 0.0;           // VirtualQueryEx 枚举
    double modules_ms = 0.0;             // 模块 + PE 节表
    double alloc_ms = 0.0;               // 本地缓冲分配（并行）
    double read_ms = 0.0;                // 并发 ReadProcessMemory
    double total_ms = 0.0;

    [[nodiscard]] double total_mib() const noexcept { return static_cast<double>(bytes_total) / (1024.0 * 1024.0); }
    [[nodiscard]] double read_throughput_mib_s() const noexcept {
        return read_ms > 0.0 ? total_mib() / (read_ms / 1000.0) : 0.0;
    }
};

class MemorySnapshot {
public:
    MemorySnapshot() = default;
    MemorySnapshot(MemorySnapshot&&) noexcept = default;
    MemorySnapshot& operator=(MemorySnapshot&&) noexcept = default;
    MemorySnapshot(const MemorySnapshot&) = delete;
    MemorySnapshot& operator=(const MemorySnapshot&) = delete;

    // 采集快照。失败时返回 false，error 给出原因（例如 OpenProcess 拒绝访问）。
    static bool Capture(std::uint32_t pid, const SnapshotConfig& config, MemorySnapshot& out, std::string& error);

    [[nodiscard]] std::uint32_t pid() const noexcept { return pid_; }
    [[nodiscard]] const SnapshotConfig& config() const noexcept { return config_; }
    [[nodiscard]] const SnapshotStats& stats() const noexcept { return stats_; }
    [[nodiscard]] const std::vector<MemoryRegion>& regions() const noexcept { return regions_; }
    [[nodiscard]] const std::vector<ModuleInfo>& modules() const noexcept { return modules_; }
    [[nodiscard]] const std::vector<StaticRange>& static_ranges() const noexcept { return static_ranges_; }

    // 二分查找：包含 addr 的区域；不存在返回 nullptr
    [[nodiscard]] const MemoryRegion* FindRegion(std::uintptr_t addr) const noexcept;
    // 第一个 end_addr() > addr 的区域下标（可能等于 regions().size()）
    [[nodiscard]] std::size_t RegionIndexAtOrAfter(std::uintptr_t addr) const noexcept;

    [[nodiscard]] const ModuleInfo* FindModule(std::uintptr_t addr) const noexcept;
    [[nodiscard]] const ModuleInfo* FindModuleByName(std::string_view name) const noexcept;  // 不区分大小写
    [[nodiscard]] const StaticRange* FindStaticRange(std::uintptr_t addr) const noexcept;

    [[nodiscard]] bool ReadBytes(std::uintptr_t addr, void* dst, std::size_t len) const noexcept {
        const MemoryRegion* r = FindRegion(addr);
        if (r == nullptr || !r->Contains(addr, len)) return false;
        std::memcpy(dst, r->data.data() + (addr - r->base_addr), len);
        return true;
    }

    template <class T>
        requires std::is_trivially_copyable_v<T>
    [[nodiscard]] std::optional<T> ReadValue(std::uintptr_t addr) const noexcept {
        T value{};
        if (!ReadBytes(addr, &value, sizeof(T))) return std::nullopt;
        return value;
    }

private:
    std::uint32_t pid_ = 0;
    SnapshotConfig config_{};
    SnapshotStats stats_{};
    std::vector<MemoryRegion> regions_;
    std::vector<ModuleInfo> modules_;
    std::vector<StaticRange> static_ranges_;
};

// 调试 / 日志辅助：PAGE_* → "rw-" 样式，MEM_* → "private"/"image"/"mapped"
[[nodiscard]] std::string ProtectToString(std::uint32_t protect);
[[nodiscard]] std::string_view MemTypeToString(std::uint32_t type) noexcept;

}  // namespace mpl
