// =============================================================================
// core/value_scanner.h —— 抗混淆数值扫描层
//
//   (1) 明文精确扫描 + 多轮过滤（Rescan）       int32 / int64 / float / double
//   (2) XOR 差分消元   stored = v ^ K           (raw1 ^ raw2) == (v1 ^ v2) 且 raw1 != raw2
//   (3) 仿射三态比值   stored = a*v + b         (raw3-raw2)(v2-v1) == (raw2-raw1)(v3-v2)
//                                               同时 raw2 != raw1 且 raw3 != raw2
//
//   每种扫描均提供 ScanBackend::kScalar（逐元素 Baseline）与 kAvx2（256 位向量化）
//   两个实现，结果逐地址一致，供论文消融对比。
//
//   仿射扫描的算术域（AffineArithmetic）：
//     kModular   —— 在编码字宽（2^32 / 2^64）的模环上交叉相乘。
//                   若 stored = a*v + b (mod 2^W)，则 Δs = a*Δv (mod 2^W)，
//                   于是 Δs32*Δv21 ≡ a*Δv32*Δv21 ≡ Δs21*Δv32，恒等成立，a、b 被完全消去。
//                   这是 32 位整型字段上真实混淆（乘法会回绕）的正确判定式。
//     kInt64Exact —— 把 raw 视为有符号整数，在 64 位整数（128 位乘积，无溢出）中交叉相乘。
//                   只有当两次差值 Δs21、Δs32 在整数域中都未发生 2^W 回绕时才成立；
//                   命中率随系数 a 与 Δv 的比值变化，会随机漏检。保留它用于在论文中
//                   量化 "忽略模回绕" 的漏检率（见 test_stage2 的 Monte-Carlo 实验）。
// =============================================================================
#pragma once

#include "common/types.h"
#include "core/memory_snapshot.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <variant>
#include <vector>

namespace mpl {

enum class ScanBackend : std::uint8_t { kScalar, kAvx2 };

constexpr std::string_view ToString(ScanBackend b) noexcept { return b == ScanBackend::kScalar ? "scalar" : "avx2"; }

enum class AffineArithmetic : std::uint8_t { kModular, kInt64Exact };

constexpr std::string_view ToString(AffineArithmetic a) noexcept {
    return a == AffineArithmetic::kModular ? "modular" : "int64-exact";
}

// 混淆字段的字宽（XOR / 仿射）
enum class EncodedWidth : std::uint8_t { k32 = 4, k64 = 8 };

using ScanValue = std::variant<std::int32_t, std::int64_t, float, double>;

[[nodiscard]] constexpr ValueType TypeOf(const ScanValue& v) noexcept {
    switch (v.index()) {
        case 0:  return ValueType::kInt32;
        case 1:  return ValueType::kInt64;
        case 2:  return ValueType::kFloat;
        default: return ValueType::kDouble;
    }
}

struct ScanConfig {
    ScanBackend backend = ScanBackend::kAvx2;
    // 扫描步长（字节）。0 = 自然对齐（= 元素宽度）。
    // AVX2 路径要求自然对齐；非自然对齐时自动回退标量实现（stats.backend 会如实记录）。
    std::size_t alignment = 0;
};

struct ScanStats {
    std::string_view algorithm;          // "exact-first" / "xor-diff" / ...
    ScanBackend backend = ScanBackend::kScalar;  // 实际使用的实现
    double elapsed_ms = 0.0;
    std::uint64_t bytes_scanned = 0;     // 参与比较的快照字节（多快照累计）
    std::uint64_t input_candidates = 0;  // 过滤类操作的输入规模（首次扫描为 0）
    std::uint64_t output_candidates = 0;

    [[nodiscard]] double throughput_gib_s() const noexcept {
        return elapsed_ms > 0.0 ? static_cast<double>(bytes_scanned) / (1024.0 * 1024.0 * 1024.0) / (elapsed_ms / 1000.0)
                                : 0.0;
    }
};

struct ScanResult {
    std::vector<std::uintptr_t> addresses;  // 升序
    ScanStats stats;

    [[nodiscard]] std::size_t size() const noexcept { return addresses.size(); }
    [[nodiscard]] bool Contains(std::uintptr_t addr) const noexcept {
        return std::binary_search(addresses.begin(), addresses.end(), addr);
    }
};

// 单点判定谓词（与扫描内核共用同一实现），便于单元测试与 Monte-Carlo 实验
[[nodiscard]] bool XorDiffMatch32(std::uint32_t raw1, std::uint32_t raw2, std::int64_t v1, std::int64_t v2) noexcept;
[[nodiscard]] bool AffineRatioMatch32(std::uint32_t raw1, std::uint32_t raw2, std::uint32_t raw3, std::int64_t v1,
                                      std::int64_t v2, std::int64_t v3, AffineArithmetic arithmetic) noexcept;

class ValueScanner {
public:
    explicit ValueScanner(ScanConfig config = {}) noexcept : config_(config) {}

    [[nodiscard]] const ScanConfig& config() const noexcept { return config_; }
    void set_backend(ScanBackend b) noexcept { config_.backend = b; }

    // ---- 明文 -------------------------------------------------------------
    [[nodiscard]] ScanResult FirstScanExact(const MemorySnapshot& snap, const ScanValue& value) const;
    [[nodiscard]] ScanResult NextScanExact(const MemorySnapshot& snap, std::span<const std::uintptr_t> candidates,
                                           const ScanValue& value) const;

    // ---- XOR 差分消元 -------------------------------------------------------
    // 要求 v1 != v2（否则差分恒为 0，无信息量），违反时抛 std::invalid_argument
    [[nodiscard]] ScanResult XorDiffScan(const MemorySnapshot& s1, const MemorySnapshot& s2, std::int64_t v1,
                                         std::int64_t v2, EncodedWidth width = EncodedWidth::k32) const;
    // 继续收敛：用相邻两次快照 (prev, cur) 过滤已有候选
    [[nodiscard]] ScanResult XorDiffFilter(std::span<const std::uintptr_t> candidates, const MemorySnapshot& prev,
                                           const MemorySnapshot& cur, std::int64_t v_prev, std::int64_t v_cur,
                                           EncodedWidth width = EncodedWidth::k32) const;

    // ---- 仿射三态比值 -------------------------------------------------------
    // 要求 v1 != v2 且 v2 != v3，违反时抛 std::invalid_argument
    [[nodiscard]] ScanResult AffineRatioScan(const MemorySnapshot& s1, const MemorySnapshot& s2,
                                             const MemorySnapshot& s3, std::int64_t v1, std::int64_t v2,
                                             std::int64_t v3, EncodedWidth width = EncodedWidth::k32,
                                             AffineArithmetic arithmetic = AffineArithmetic::kModular) const;
    // 继续收敛：用最近三次快照过滤已有候选
    [[nodiscard]] ScanResult AffineRatioFilter(std::span<const std::uintptr_t> candidates, const MemorySnapshot& s1,
                                               const MemorySnapshot& s2, const MemorySnapshot& s3, std::int64_t v1,
                                               std::int64_t v2, std::int64_t v3,
                                               EncodedWidth width = EncodedWidth::k32,
                                               AffineArithmetic arithmetic = AffineArithmetic::kModular) const;

private:
    ScanConfig config_;
};

}  // namespace mpl
