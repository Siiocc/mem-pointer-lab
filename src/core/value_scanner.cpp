// =============================================================================
// core/value_scanner.cpp
//
//   实现要点
//   - 多快照对齐：ForEachCommonSpan<N> 求 N 份快照在地址空间上的公共区间，
//     只在所有快照都有数据的地址上比较（区域被释放 / 新分配时自然跳过）。
//   - 标量 Baseline：逐地址 memcpy 读取 + 比较，步长可配。
//   - AVX2：每轮 4 个 256 位向量（128 字节），合并 movemask 为 64 位掩码，
//     全 0 时整轮跳过；命中位用 countr_zero 逐个弹出。尾部回落到同一个标量谓词，
//     保证两种实现逐地址一致。
// =============================================================================
#include "core/value_scanner.h"

#include "common/profiler.h"

#include <immintrin.h>
#include <intrin.h>

#include <array>
#include <bit>
#include <cstring>
#include <stdexcept>
#include <type_traits>

namespace mpl {
namespace {

using Addresses = std::vector<std::uintptr_t>;

template <class T>
[[nodiscard]] inline T Load(const std::uint8_t* p) noexcept {
    T v;
    std::memcpy(&v, p, sizeof(T));
    return v;
}

// ---------------------------------------------------------------------------
// N 份快照的公共区间遍历：fn(base, ptrs, len)，ptrs[k] 指向第 k 份快照中 base 处的数据
// 返回参与比较的总字节数（len * N 累计）
// ---------------------------------------------------------------------------
template <std::size_t N, class Fn>
std::uint64_t ForEachCommonSpan(const std::array<const MemorySnapshot*, N>& snaps, Fn&& fn) {
    std::uint64_t bytes = 0;
    for (const MemoryRegion& r0 : snaps[0]->regions()) {
        std::uintptr_t cur = r0.base_addr;
        const std::uintptr_t end = r0.end_addr();
        while (cur < end) {
            std::array<const std::uint8_t*, N> ptrs{};
            ptrs[0] = r0.data.data() + (cur - r0.base_addr);
            std::uintptr_t span_end = end;
            std::uintptr_t jump = 0;  // 非 0：某份快照在 cur 处缺数据，跳到下一个可能的公共起点
            for (std::size_t k = 1; k < N; ++k) {
                const MemoryRegion* rk = snaps[k]->FindRegion(cur);
                if (rk == nullptr) {
                    const std::size_t idx = snaps[k]->RegionIndexAtOrAfter(cur);
                    const std::uintptr_t next =
                        idx < snaps[k]->regions().size() ? snaps[k]->regions()[idx].base_addr : end;
                    jump = std::max(jump, std::min(next, end));
                    continue;
                }
                ptrs[k] = rk->data.data() + (cur - rk->base_addr);
                span_end = std::min(span_end, rk->end_addr());
            }
            if (jump != 0) {
                cur = jump;
                continue;
            }
            const auto len = static_cast<std::size_t>(span_end - cur);
            fn(cur, ptrs, len);
            bytes += static_cast<std::uint64_t>(len) * N;
            cur = span_end;
        }
    }
    return bytes;
}

inline void EmitMask(std::uint64_t mask, std::uintptr_t base, std::size_t first_index, std::size_t elem,
                     Addresses& out) {
    while (mask != 0) {
        const auto bit = static_cast<std::size_t>(std::countr_zero(mask));
        out.push_back(base + (first_index + bit) * elem);
        mask &= mask - 1;
    }
}

// 标量 Baseline：pred(byte_offset)
template <std::size_t Elem, class Pred>
void ScalarLoop(std::uintptr_t base, std::size_t len, std::size_t step, Pred&& pred, Addresses& out) {
    for (std::size_t off = 0; off + Elem <= len; off += step) {
        if (pred(off)) out.push_back(base + off);
    }
}

// AVX2 主循环：mask_at(element_index) 返回一个 256 位向量的 movemask（L 位）
template <std::size_t Elem, class MaskAt, class Pred>
void SimdLoop(std::uintptr_t base, std::size_t len, MaskAt&& mask_at, Pred&& pred, Addresses& out) {
    constexpr std::size_t L = 32 / Elem;  // 每个 __m256 的元素数
    const std::size_t n = len / Elem;
    std::size_t i = 0;
    for (; i + 4 * L <= n; i += 4 * L) {
        const std::uint64_t m = static_cast<std::uint64_t>(mask_at(i)) |
                                (static_cast<std::uint64_t>(mask_at(i + L)) << L) |
                                (static_cast<std::uint64_t>(mask_at(i + 2 * L)) << (2 * L)) |
                                (static_cast<std::uint64_t>(mask_at(i + 3 * L)) << (3 * L));
        if (m != 0) EmitMask(m, base, i, Elem, out);
    }
    for (; i + L <= n; i += L) {
        const auto m = static_cast<std::uint64_t>(mask_at(i));
        if (m != 0) EmitMask(m, base, i, Elem, out);
    }
    for (; i < n; ++i) {
        if (pred(i * Elem)) out.push_back(base + i * Elem);
    }
}

inline __m256i LoadSi256(const std::uint8_t* p) noexcept {
    return _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p));
}

inline unsigned Mask32(__m256i v) noexcept {
    return static_cast<unsigned>(_mm256_movemask_ps(_mm256_castsi256_ps(v)));
}

inline unsigned Mask64(__m256i v) noexcept {
    return static_cast<unsigned>(_mm256_movemask_pd(_mm256_castsi256_pd(v)));
}

// ---------------------------------------------------------------------------
// 明文精确匹配
// ---------------------------------------------------------------------------
template <class T>
void ExactSpan(std::uintptr_t base, const std::uint8_t* p, std::size_t len, T value, bool simd, std::size_t step,
               Addresses& out) {
    constexpr std::size_t E = sizeof(T);
    auto pred = [p, value](std::size_t off) { return Load<T>(p + off) == value; };
    if (!simd) {
        ScalarLoop<E>(base, len, step, pred, out);
        return;
    }
    if constexpr (std::is_same_v<T, std::int32_t>) {
        const __m256i needle = _mm256_set1_epi32(value);
        SimdLoop<E>(base, len, [&](std::size_t i) { return Mask32(_mm256_cmpeq_epi32(LoadSi256(p + i * E), needle)); },
                    pred, out);
    } else if constexpr (std::is_same_v<T, std::int64_t>) {
        const __m256i needle = _mm256_set1_epi64x(value);
        SimdLoop<E>(base, len, [&](std::size_t i) { return Mask64(_mm256_cmpeq_epi64(LoadSi256(p + i * E), needle)); },
                    pred, out);
    } else if constexpr (std::is_same_v<T, float>) {
        const __m256 needle = _mm256_set1_ps(value);
        SimdLoop<E>(base, len,
                    [&](std::size_t i) {
                        const __m256 v = _mm256_loadu_ps(reinterpret_cast<const float*>(p + i * E));
                        return static_cast<unsigned>(_mm256_movemask_ps(_mm256_cmp_ps(v, needle, _CMP_EQ_OQ)));
                    },
                    pred, out);
    } else {
        static_assert(std::is_same_v<T, double>);
        const __m256d needle = _mm256_set1_pd(value);
        SimdLoop<E>(base, len,
                    [&](std::size_t i) {
                        const __m256d v = _mm256_loadu_pd(reinterpret_cast<const double*>(p + i * E));
                        return static_cast<unsigned>(_mm256_movemask_pd(_mm256_cmp_pd(v, needle, _CMP_EQ_OQ)));
                    },
                    pred, out);
    }
}

// ---------------------------------------------------------------------------
// XOR 差分：(a ^ b) == t 且 a != b
// ---------------------------------------------------------------------------
template <class U>
[[nodiscard]] inline bool XorPred(U a, U b, U t) noexcept {
    return static_cast<U>(a ^ b) == t && a != b;
}

template <class U>
void XorSpan(std::uintptr_t base, const std::uint8_t* p1, const std::uint8_t* p2, std::size_t len, U t, bool simd,
             std::size_t step, Addresses& out) {
    constexpr std::size_t E = sizeof(U);
    auto pred = [p1, p2, t](std::size_t off) { return XorPred<U>(Load<U>(p1 + off), Load<U>(p2 + off), t); };
    if (!simd) {
        ScalarLoop<E>(base, len, step, pred, out);
        return;
    }
    // t != 0 已由调用方保证，故 (a^b)==t 蕴含 a!=b，向量路径无需额外比较
    if constexpr (E == 4) {
        const __m256i tv = _mm256_set1_epi32(static_cast<int>(t));
        SimdLoop<E>(base, len,
                    [&](std::size_t i) {
                        const __m256i x = _mm256_xor_si256(LoadSi256(p1 + i * E), LoadSi256(p2 + i * E));
                        return Mask32(_mm256_cmpeq_epi32(x, tv));
                    },
                    pred, out);
    } else {
        const __m256i tv = _mm256_set1_epi64x(static_cast<long long>(t));
        SimdLoop<E>(base, len,
                    [&](std::size_t i) {
                        const __m256i x = _mm256_xor_si256(LoadSi256(p1 + i * E), LoadSi256(p2 + i * E));
                        return Mask64(_mm256_cmpeq_epi64(x, tv));
                    },
                    pred, out);
    }
}

// ---------------------------------------------------------------------------
// 仿射三态比值
// ---------------------------------------------------------------------------
template <class U>
struct AffineParams {
    AffineArithmetic arithmetic = AffineArithmetic::kModular;
    U k21 = 0;                // (v2 - v1) mod 2^W
    U k32 = 0;                // (v3 - v2) mod 2^W
    std::int64_t dv21 = 0;    // v2 - v1（有符号整数）
    std::int64_t dv32 = 0;    // v3 - v2
};

template <class U>
[[nodiscard]] inline bool AffinePred(U a, U b, U c, const AffineParams<U>& k) noexcept {
    if (k.arithmetic == AffineArithmetic::kModular) {
        const U d21 = static_cast<U>(b - a);
        const U d32 = static_cast<U>(c - b);
        return d21 != 0 && d32 != 0 && static_cast<U>(d32 * k.k21) == static_cast<U>(d21 * k.k32);
    }
    // kInt64Exact：raw 视为有符号整数，差值与乘积均不回绕（_mul128 给出完整 128 位乘积）
    using S = std::make_signed_t<U>;
    const std::int64_t d21 = static_cast<std::int64_t>(static_cast<S>(b)) - static_cast<std::int64_t>(static_cast<S>(a));
    const std::int64_t d32 = static_cast<std::int64_t>(static_cast<S>(c)) - static_cast<std::int64_t>(static_cast<S>(b));
    if (d21 == 0 || d32 == 0) return false;
    long long hi1 = 0;
    long long hi2 = 0;
    const long long lo1 = _mul128(d32, k.dv21, &hi1);
    const long long lo2 = _mul128(d21, k.dv32, &hi2);
    return lo1 == lo2 && hi1 == hi2;
}

template <class U>
void AffineSpan(std::uintptr_t base, const std::array<const std::uint8_t*, 3>& p, std::size_t len,
                const AffineParams<U>& k, bool simd, std::size_t step, Addresses& out) {
    constexpr std::size_t E = sizeof(U);
    const std::uint8_t* p1 = p[0];
    const std::uint8_t* p2 = p[1];
    const std::uint8_t* p3 = p[2];
    auto pred = [p1, p2, p3, &k](std::size_t off) {
        return AffinePred<U>(Load<U>(p1 + off), Load<U>(p2 + off), Load<U>(p3 + off), k);
    };
    if constexpr (E == 4) {
        if (simd) {
            // mullo_epi32 取乘积低 32 位 —— 恰好就是模 2^32 乘法
            const __m256i k21 = _mm256_set1_epi32(static_cast<int>(k.k21));
            const __m256i k32 = _mm256_set1_epi32(static_cast<int>(k.k32));
            const __m256i zero = _mm256_setzero_si256();
            SimdLoop<E>(base, len,
                        [&](std::size_t i) {
                            const __m256i a = LoadSi256(p1 + i * E);
                            const __m256i b = LoadSi256(p2 + i * E);
                            const __m256i c = LoadSi256(p3 + i * E);
                            const __m256i d21 = _mm256_sub_epi32(b, a);
                            const __m256i d32 = _mm256_sub_epi32(c, b);
                            const __m256i eq = _mm256_cmpeq_epi32(_mm256_mullo_epi32(d32, k21),
                                                                  _mm256_mullo_epi32(d21, k32));
                            const __m256i degenerate =
                                _mm256_or_si256(_mm256_cmpeq_epi32(d21, zero), _mm256_cmpeq_epi32(d32, zero));
                            return Mask32(_mm256_andnot_si256(degenerate, eq));
                        },
                        pred, out);
            return;
        }
    }
    ScalarLoop<E>(base, len, step, pred, out);
}

// ---------------------------------------------------------------------------
// 字宽分派辅助
// ---------------------------------------------------------------------------
template <class U>
[[nodiscard]] constexpr U Narrow(std::int64_t v) noexcept {
    return static_cast<U>(static_cast<std::uint64_t>(v));
}

[[nodiscard]] std::size_t ResolveStep(const ScanConfig& cfg, std::size_t elem) noexcept {
    return cfg.alignment != 0 ? cfg.alignment : elem;
}

template <class U>
ScanResult XorScanImpl(const ScanConfig& cfg, const MemorySnapshot& s1, const MemorySnapshot& s2, std::int64_t v1,
                       std::int64_t v2) {
    const U t = static_cast<U>(Narrow<U>(v1) ^ Narrow<U>(v2));
    if (t == 0) throw std::invalid_argument("XorDiffScan: v1 and v2 must differ");
    const std::size_t step = ResolveStep(cfg, sizeof(U));
    const bool simd = cfg.backend == ScanBackend::kAvx2 && step == sizeof(U);

    ScanResult res;
    res.stats.algorithm = "xor-diff";
    res.stats.backend = simd ? ScanBackend::kAvx2 : ScanBackend::kScalar;
    const prof::Stopwatch sw;
    res.stats.bytes_scanned = ForEachCommonSpan<2>(
        {&s1, &s2}, [&](std::uintptr_t base, const std::array<const std::uint8_t*, 2>& p, std::size_t len) {
            XorSpan<U>(base, p[0], p[1], len, t, simd, step, res.addresses);
        });
    res.stats.elapsed_ms = sw.ElapsedMs();
    res.stats.output_candidates = res.addresses.size();
    return res;
}

template <class U>
ScanResult XorFilterImpl(std::span<const std::uintptr_t> cands, const MemorySnapshot& prev, const MemorySnapshot& cur,
                         std::int64_t v_prev, std::int64_t v_cur) {
    const U t = static_cast<U>(Narrow<U>(v_prev) ^ Narrow<U>(v_cur));
    if (t == 0) throw std::invalid_argument("XorDiffFilter: values must differ");
    ScanResult res;
    res.stats.algorithm = "xor-filter";
    res.stats.input_candidates = cands.size();
    const prof::Stopwatch sw;
    for (const std::uintptr_t addr : cands) {
        const auto a = prev.ReadValue<U>(addr);
        const auto b = cur.ReadValue<U>(addr);
        if (a && b && XorPred<U>(*a, *b, t)) res.addresses.push_back(addr);
    }
    res.stats.elapsed_ms = sw.ElapsedMs();
    res.stats.bytes_scanned = static_cast<std::uint64_t>(cands.size()) * sizeof(U) * 2;
    res.stats.output_candidates = res.addresses.size();
    return res;
}

template <class U>
AffineParams<U> MakeAffineParams(std::int64_t v1, std::int64_t v2, std::int64_t v3, AffineArithmetic arithmetic) {
    AffineParams<U> k;
    k.arithmetic = arithmetic;
    k.k21 = static_cast<U>(Narrow<U>(v2) - Narrow<U>(v1));
    k.k32 = static_cast<U>(Narrow<U>(v3) - Narrow<U>(v2));
    k.dv21 = v2 - v1;
    k.dv32 = v3 - v2;
    if (k.k21 == 0 || k.k32 == 0) throw std::invalid_argument("AffineRatio: require v1 != v2 and v2 != v3");
    return k;
}

template <class U>
ScanResult AffineScanImpl(const ScanConfig& cfg, const MemorySnapshot& s1, const MemorySnapshot& s2,
                          const MemorySnapshot& s3, std::int64_t v1, std::int64_t v2, std::int64_t v3,
                          AffineArithmetic arithmetic) {
    const AffineParams<U> k = MakeAffineParams<U>(v1, v2, v3, arithmetic);
    const std::size_t step = ResolveStep(cfg, sizeof(U));
    // 向量化只覆盖 32 位模运算（AVX2 无 64 位 mullo，int64-exact 需要 128 位乘积）
    const bool simd = cfg.backend == ScanBackend::kAvx2 && step == sizeof(U) && sizeof(U) == 4 &&
                      arithmetic == AffineArithmetic::kModular;

    ScanResult res;
    res.stats.algorithm = arithmetic == AffineArithmetic::kModular ? "affine-ratio" : "affine-ratio-int64";
    res.stats.backend = simd ? ScanBackend::kAvx2 : ScanBackend::kScalar;
    const prof::Stopwatch sw;
    res.stats.bytes_scanned = ForEachCommonSpan<3>(
        {&s1, &s2, &s3}, [&](std::uintptr_t base, const std::array<const std::uint8_t*, 3>& p, std::size_t len) {
            AffineSpan<U>(base, p, len, k, simd, step, res.addresses);
        });
    res.stats.elapsed_ms = sw.ElapsedMs();
    res.stats.output_candidates = res.addresses.size();
    return res;
}

template <class U>
ScanResult AffineFilterImpl(std::span<const std::uintptr_t> cands, const MemorySnapshot& s1, const MemorySnapshot& s2,
                            const MemorySnapshot& s3, std::int64_t v1, std::int64_t v2, std::int64_t v3,
                            AffineArithmetic arithmetic) {
    const AffineParams<U> k = MakeAffineParams<U>(v1, v2, v3, arithmetic);
    ScanResult res;
    res.stats.algorithm = "affine-filter";
    res.stats.input_candidates = cands.size();
    const prof::Stopwatch sw;
    for (const std::uintptr_t addr : cands) {
        const auto a = s1.ReadValue<U>(addr);
        const auto b = s2.ReadValue<U>(addr);
        const auto c = s3.ReadValue<U>(addr);
        if (a && b && c && AffinePred<U>(*a, *b, *c, k)) res.addresses.push_back(addr);
    }
    res.stats.elapsed_ms = sw.ElapsedMs();
    res.stats.bytes_scanned = static_cast<std::uint64_t>(cands.size()) * sizeof(U) * 3;
    res.stats.output_candidates = res.addresses.size();
    return res;
}

}  // namespace

// ===========================================================================
// 公共接口
// ===========================================================================
bool XorDiffMatch32(std::uint32_t raw1, std::uint32_t raw2, std::int64_t v1, std::int64_t v2) noexcept {
    const auto t = static_cast<std::uint32_t>(Narrow<std::uint32_t>(v1) ^ Narrow<std::uint32_t>(v2));
    return t != 0 && XorPred<std::uint32_t>(raw1, raw2, t);
}

bool AffineRatioMatch32(std::uint32_t raw1, std::uint32_t raw2, std::uint32_t raw3, std::int64_t v1, std::int64_t v2,
                        std::int64_t v3, AffineArithmetic arithmetic) noexcept {
    AffineParams<std::uint32_t> k;
    k.arithmetic = arithmetic;
    k.k21 = static_cast<std::uint32_t>(Narrow<std::uint32_t>(v2) - Narrow<std::uint32_t>(v1));
    k.k32 = static_cast<std::uint32_t>(Narrow<std::uint32_t>(v3) - Narrow<std::uint32_t>(v2));
    k.dv21 = v2 - v1;
    k.dv32 = v3 - v2;
    if (k.k21 == 0 || k.k32 == 0) return false;
    return AffinePred<std::uint32_t>(raw1, raw2, raw3, k);
}

ScanResult ValueScanner::FirstScanExact(const MemorySnapshot& snap, const ScanValue& value) const {
    ScanResult res;
    res.stats.algorithm = "exact-first";
    std::visit(
        [&](auto v) {
            using T = decltype(v);
            const std::size_t step = ResolveStep(config_, sizeof(T));
            const bool simd = config_.backend == ScanBackend::kAvx2 && step == sizeof(T);
            res.stats.backend = simd ? ScanBackend::kAvx2 : ScanBackend::kScalar;
            const prof::Stopwatch sw;
            res.stats.bytes_scanned = ForEachCommonSpan<1>(
                {&snap}, [&](std::uintptr_t base, const std::array<const std::uint8_t*, 1>& p, std::size_t len) {
                    ExactSpan<T>(base, p[0], len, v, simd, step, res.addresses);
                });
            res.stats.elapsed_ms = sw.ElapsedMs();
        },
        value);
    res.stats.output_candidates = res.addresses.size();
    return res;
}

ScanResult ValueScanner::NextScanExact(const MemorySnapshot& snap, std::span<const std::uintptr_t> candidates,
                                       const ScanValue& value) const {
    ScanResult res;
    res.stats.algorithm = "exact-next";
    res.stats.input_candidates = candidates.size();
    std::visit(
        [&](auto v) {
            using T = decltype(v);
            const prof::Stopwatch sw;
            for (const std::uintptr_t addr : candidates) {
                const auto cur = snap.ReadValue<T>(addr);
                if (cur && *cur == v) res.addresses.push_back(addr);
            }
            res.stats.elapsed_ms = sw.ElapsedMs();
            res.stats.bytes_scanned = static_cast<std::uint64_t>(candidates.size()) * sizeof(T);
        },
        value);
    res.stats.output_candidates = res.addresses.size();
    return res;
}

ScanResult ValueScanner::XorDiffScan(const MemorySnapshot& s1, const MemorySnapshot& s2, std::int64_t v1,
                                     std::int64_t v2, EncodedWidth width) const {
    return width == EncodedWidth::k32 ? XorScanImpl<std::uint32_t>(config_, s1, s2, v1, v2)
                                      : XorScanImpl<std::uint64_t>(config_, s1, s2, v1, v2);
}

ScanResult ValueScanner::XorDiffFilter(std::span<const std::uintptr_t> candidates, const MemorySnapshot& prev,
                                       const MemorySnapshot& cur, std::int64_t v_prev, std::int64_t v_cur,
                                       EncodedWidth width) const {
    return width == EncodedWidth::k32 ? XorFilterImpl<std::uint32_t>(candidates, prev, cur, v_prev, v_cur)
                                      : XorFilterImpl<std::uint64_t>(candidates, prev, cur, v_prev, v_cur);
}

ScanResult ValueScanner::AffineRatioScan(const MemorySnapshot& s1, const MemorySnapshot& s2, const MemorySnapshot& s3,
                                         std::int64_t v1, std::int64_t v2, std::int64_t v3, EncodedWidth width,
                                         AffineArithmetic arithmetic) const {
    return width == EncodedWidth::k32
               ? AffineScanImpl<std::uint32_t>(config_, s1, s2, s3, v1, v2, v3, arithmetic)
               : AffineScanImpl<std::uint64_t>(config_, s1, s2, s3, v1, v2, v3, arithmetic);
}

ScanResult ValueScanner::AffineRatioFilter(std::span<const std::uintptr_t> candidates, const MemorySnapshot& s1,
                                           const MemorySnapshot& s2, const MemorySnapshot& s3, std::int64_t v1,
                                           std::int64_t v2, std::int64_t v3, EncodedWidth width,
                                           AffineArithmetic arithmetic) const {
    return width == EncodedWidth::k32
               ? AffineFilterImpl<std::uint32_t>(candidates, s1, s2, s3, v1, v2, v3, arithmetic)
               : AffineFilterImpl<std::uint64_t>(candidates, s1, s2, s3, v1, v2, v3, arithmetic);
}

}  // namespace mpl
