// =============================================================================
// core/csr_pointer_graph.cpp
// =============================================================================
#include "core/csr_pointer_graph.h"

#include "common/profiler.h"

#include <immintrin.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <cctype>
#include <cstring>
#include <fstream>
#include <limits>
#include <memory>
#include <stdexcept>
#include <thread>
#include <utility>

namespace mpl {
namespace {

constexpr unsigned kPageShift = 12;  // CSR 行粒度：4 KiB 页

unsigned ResolveThreads(unsigned requested) noexcept {
    if (requested == 0) requested = std::thread::hardware_concurrency();
    return std::max(1u, requested);
}

// 动态领取任务
template <class Fn>
void ParallelFor(unsigned threads, std::size_t items, Fn&& fn) {
    if (items == 0) return;
    std::atomic<std::size_t> next{0};
    auto worker = [&]() {
        for (;;) {
            const std::size_t i = next.fetch_add(1, std::memory_order_relaxed);
            if (i >= items) break;
            fn(i);
        }
    };
    const auto n = static_cast<unsigned>(std::min<std::size_t>(threads, items));
    if (n <= 1) {
        worker();
        return;
    }
    std::vector<std::jthread> pool;
    pool.reserve(n - 1);
    for (unsigned k = 0; k + 1 < n; ++k) pool.emplace_back(worker);
    worker();
}

// 静态分片：fn(t) 由第 t 个线程执行（基数排序需要固定的线程-分片对应关系）
template <class Fn>
void RunThreads(unsigned threads, Fn&& fn) {
    if (threads <= 1) {
        fn(0u);
        return;
    }
    std::vector<std::jthread> pool;
    pool.reserve(threads - 1);
    for (unsigned t = 1; t < threads; ++t) pool.emplace_back([&fn, t] { fn(t); });
    fn(0u);
}

template <class T>
[[nodiscard]] inline T Load(const std::uint8_t* p) noexcept {
    T v;
    std::memcpy(&v, p, sizeof(T));
    return v;
}

template <bool ByDst>
[[nodiscard]] inline std::uint64_t Key(const PointerEdge& e) noexcept {
    if constexpr (ByDst) {
        return e.dst_addr;
    } else {
        return e.src_addr;
    }
}

bool LessBySrc(const PointerEdge& a, const PointerEdge& b) noexcept {
    return a.src_addr < b.src_addr || (a.src_addr == b.src_addr && a.dst_addr < b.dst_addr);
}

bool LessByDst(const PointerEdge& a, const PointerEdge& b) noexcept {
    return a.dst_addr < b.dst_addr || (a.dst_addr == b.dst_addr && a.src_addr < b.src_addr);
}

bool EqualsIgnoreCase(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

// ---------------------------------------------------------------------------
// 并行 LSD 基数排序（11 位一趟，键先减去最小值以减少趟数）
// ---------------------------------------------------------------------------
template <bool ByDst>
void RadixSortImpl(std::vector<PointerEdge>& a, unsigned threads) {
    const std::size_t n = a.size();
    if (n < 2) return;
    constexpr unsigned kDigitBits = 11;
    constexpr std::size_t kBuckets = std::size_t{1} << kDigitBits;
    constexpr std::uint64_t kMask = kBuckets - 1;

    const unsigned T = static_cast<unsigned>(
        std::clamp<std::size_t>(std::min<std::size_t>(threads, n / 32768 + 1), 1, 256));
    auto slice_begin = [n, T](unsigned t) { return n * t / T; };

    std::vector<std::uint64_t> tmin(T, std::numeric_limits<std::uint64_t>::max());
    std::vector<std::uint64_t> tmax(T, 0);
    RunThreads(T, [&](unsigned t) {
        std::uint64_t lo = std::numeric_limits<std::uint64_t>::max();
        std::uint64_t hi = 0;
        for (std::size_t i = slice_begin(t); i < slice_begin(t + 1); ++i) {
            const std::uint64_t k = Key<ByDst>(a[i]);
            lo = std::min(lo, k);
            hi = std::max(hi, k);
        }
        tmin[t] = lo;
        tmax[t] = hi;
    });
    const std::uint64_t mn = *std::min_element(tmin.begin(), tmin.end());
    const std::uint64_t mx = *std::max_element(tmax.begin(), tmax.end());
    if (mn == mx) return;
    const auto bits = static_cast<unsigned>(64 - std::countl_zero(mx - mn));
    const unsigned passes = (bits + kDigitBits - 1) / kDigitBits;

    auto buffer = std::make_unique_for_overwrite<PointerEdge[]>(n);
    PointerEdge* src = a.data();
    PointerEdge* dst = buffer.get();
    std::vector<std::size_t> hist(static_cast<std::size_t>(T) * kBuckets);

    for (unsigned pass = 0; pass < passes; ++pass) {
        const unsigned shift = pass * kDigitBits;
        RunThreads(T, [&](unsigned t) {
            std::size_t* h = hist.data() + static_cast<std::size_t>(t) * kBuckets;
            std::fill(h, h + kBuckets, std::size_t{0});
            for (std::size_t i = slice_begin(t); i < slice_begin(t + 1); ++i) {
                ++h[((Key<ByDst>(src[i]) - mn) >> shift) & kMask];
            }
        });
        // 该位段全部相同则跳过本趟（地址高位常常一致）
        bool trivial = false;
        for (std::size_t d = 0; d < kBuckets && !trivial; ++d) {
            std::size_t total = 0;
            for (unsigned t = 0; t < T; ++t) total += hist[t * kBuckets + d];
            trivial = total == n;
        }
        if (trivial) continue;

        std::size_t running = 0;
        for (std::size_t d = 0; d < kBuckets; ++d) {
            for (unsigned t = 0; t < T; ++t) {
                const std::size_t c = hist[t * kBuckets + d];
                hist[t * kBuckets + d] = running;
                running += c;
            }
        }
        RunThreads(T, [&](unsigned t) {
            std::size_t* h = hist.data() + static_cast<std::size_t>(t) * kBuckets;
            for (std::size_t i = slice_begin(t); i < slice_begin(t + 1); ++i) {
                const PointerEdge e = src[i];
                dst[h[((Key<ByDst>(e) - mn) >> shift) & kMask]++] = e;
            }
        });
        std::swap(src, dst);
    }
    if (src != a.data()) {
        RunThreads(T, [&](unsigned t) {
            const std::size_t b = slice_begin(t);
            std::memcpy(a.data() + b, src + b, (slice_begin(t + 1) - b) * sizeof(PointerEdge));
        });
    }
}

// ---------------------------------------------------------------------------
// 页索引（CSR 行指针）
// ---------------------------------------------------------------------------
template <bool ByDst>
void MakePageIndex(const std::vector<PointerEdge>& arr, std::vector<std::uint64_t>& pages,
                   std::vector<std::size_t>& ptr) {
    pages.clear();
    ptr.clear();
    for (std::size_t i = 0; i < arr.size(); ++i) {
        const std::uint64_t page = Key<ByDst>(arr[i]) >> kPageShift;
        if (pages.empty() || pages.back() != page) {
            pages.push_back(page);
            ptr.push_back(i);
        }
    }
    ptr.push_back(arr.size());
}

// 第一个 key >= x 的下标
template <bool ByDst>
std::size_t LowerBoundKey(const std::vector<PointerEdge>& arr, const std::vector<std::uint64_t>& pages,
                          const std::vector<std::size_t>& ptr, std::uint64_t x) noexcept {
    const std::uint64_t page = x >> kPageShift;
    const auto pit = std::lower_bound(pages.begin(), pages.end(), page);
    if (pit == pages.end()) return arr.size();
    const auto pi = static_cast<std::size_t>(pit - pages.begin());
    if (*pit > page) return ptr[pi];
    const auto first = arr.begin() + static_cast<std::ptrdiff_t>(ptr[pi]);
    const auto last = arr.begin() + static_cast<std::ptrdiff_t>(ptr[pi + 1]);
    const auto it = std::lower_bound(first, last, x,
                                     [](const PointerEdge& e, std::uint64_t v) { return Key<ByDst>(e) < v; });
    return static_cast<std::size_t>(it - arr.begin());
}

template <bool ByDst>
std::span<const PointerEdge> RangeQueryImpl(const std::vector<PointerEdge>& arr, const std::vector<std::uint64_t>& pages,
                                            const std::vector<std::size_t>& ptr, std::uint64_t lo,
                                            std::uint64_t hi) noexcept {
    if (lo > hi || arr.empty()) return {};
    const std::size_t b = LowerBoundKey<ByDst>(arr, pages, ptr, lo);
    const std::size_t e = hi == std::numeric_limits<std::uint64_t>::max()
                              ? arr.size()
                              : LowerBoundKey<ByDst>(arr, pages, ptr, hi + 1);
    if (b >= e) return {};
    return {arr.data() + b, e - b};
}

// ---------------------------------------------------------------------------
// 序列化：顺序写入 + 64 位分组 FNV-1a 校验和
// ---------------------------------------------------------------------------
constexpr char kMagic[8] = {'M', 'P', 'L', 'C', 'S', 'R', 'G', '1'};
constexpr std::uint32_t kFormatVersion = 1;
constexpr std::uint64_t kFnvBasis = 0xCBF29CE484222325ull;
constexpr std::uint64_t kFnvPrime = 0x100000001B3ull;

std::uint64_t HashBytes(std::uint64_t h, const std::uint8_t* p, std::size_t n) noexcept {
    std::size_t i = 0;
    for (; i + 8 <= n; i += 8) h = (h ^ Load<std::uint64_t>(p + i)) * kFnvPrime;
    for (; i < n; ++i) h = (h ^ p[i]) * kFnvPrime;
    return h;
}

class HashedWriter {
public:
    explicit HashedWriter(std::ofstream& os) : os_(os) {}

    void Bytes(const void* p, std::size_t n) {
        // 以 1 MiB 为单位写，保证校验和与读取端按整块计算时一致（读取端对整个文件一次性计算）
        buffer_.insert(buffer_.end(), static_cast<const std::uint8_t*>(p), static_cast<const std::uint8_t*>(p) + n);
        if (buffer_.size() >= (std::size_t{1} << 20)) Flush();
    }
    template <class T>
    void Pod(const T& v) {
        static_assert(std::is_trivially_copyable_v<T>);
        Bytes(&v, sizeof(T));
    }
    void Str(const std::string& s) {
        Pod(static_cast<std::uint32_t>(s.size()));
        Bytes(s.data(), s.size());
    }
    void Flush() {
        // 只哈希 8 字节对齐的前缀，余下字节留到下次，保证分块方式不影响结果
        const std::size_t aligned = buffer_.size() / 8 * 8;
        hash_ = HashBytes(hash_, buffer_.data(), aligned);
        os_.write(reinterpret_cast<const char*>(buffer_.data()), static_cast<std::streamsize>(aligned));
        buffer_.erase(buffer_.begin(), buffer_.begin() + static_cast<std::ptrdiff_t>(aligned));
    }
    std::uint64_t Finish() {
        Flush();
        hash_ = HashBytes(hash_, buffer_.data(), buffer_.size());
        os_.write(reinterpret_cast<const char*>(buffer_.data()), static_cast<std::streamsize>(buffer_.size()));
        buffer_.clear();
        return hash_;
    }

private:
    std::ofstream& os_;
    std::vector<std::uint8_t> buffer_;
    std::uint64_t hash_ = kFnvBasis;
};

class Reader {
public:
    Reader(const std::uint8_t* p, std::size_t n) : p_(p), n_(n) {}

    void Bytes(void* dst, std::size_t n) {
        if (n > n_ - pos_) throw std::runtime_error("truncated graph file");
        std::memcpy(dst, p_ + pos_, n);
        pos_ += n;
    }
    template <class T>
    T Pod() {
        T v{};
        Bytes(&v, sizeof(T));
        return v;
    }
    std::string Str() {
        const auto len = Pod<std::uint32_t>();
        if (len > (1u << 20)) throw std::runtime_error("string too long");
        std::string s(len, '\0');
        Bytes(s.data(), len);
        return s;
    }
    [[nodiscard]] std::size_t remaining() const noexcept { return n_ - pos_; }

private:
    const std::uint8_t* p_;
    std::size_t n_;
    std::size_t pos_ = 0;
};

}  // namespace

// ===========================================================================
// GraphMetadata
// ===========================================================================
GraphMetadata GraphMetadata::FromSnapshot(const MemorySnapshot& snap) {
    GraphMetadata m;
    m.pid = snap.pid();
    m.modules = snap.modules();
    m.static_ranges = snap.static_ranges();
    return m;
}

const StaticRange* GraphMetadata::FindStaticRange(std::uint64_t addr) const noexcept {
    auto it = std::upper_bound(static_ranges.begin(), static_ranges.end(), addr,
                               [](std::uint64_t a, const StaticRange& r) { return a < r.begin; });
    if (it == static_ranges.begin()) return nullptr;
    --it;
    return it->Contains(addr) ? &*it : nullptr;
}

const ModuleInfo* GraphMetadata::FindModule(std::uint64_t addr) const noexcept {
    auto it = std::upper_bound(modules.begin(), modules.end(), addr,
                               [](std::uint64_t a, const ModuleInfo& m) { return a < m.base; });
    if (it == modules.begin()) return nullptr;
    --it;
    return it->Contains(addr) ? &*it : nullptr;
}

const ModuleInfo* GraphMetadata::FindModuleByName(std::string_view name) const noexcept {
    for (const ModuleInfo& m : modules) {
        if (EqualsIgnoreCase(m.name, name)) return &m;
    }
    return nullptr;
}

// ===========================================================================
// 指针提取
// ===========================================================================
std::vector<PointerEdge> ExtractPointerEdges(const MemorySnapshot& snap, const ExtractConfig& config,
                                             ExtractStats* stats) {
    ExtractStats st;
    st.avx2 = config.use_avx2;
    st.threads = ResolveThreads(config.threads);
    const std::vector<MemoryRegion>& regions = snap.regions();
    std::vector<PointerEdge> edges;
    if (regions.empty()) {
        if (stats != nullptr) *stats = st;
        return edges;
    }

    const prof::Stopwatch sw;
    // 粗筛区间：所有已快照区域的包络。用户态地址 < 2^47，可安全使用有符号 64 位比较。
    const std::uint64_t lo = regions.front().base_addr;
    const std::uint64_t hi = regions.back().end_addr() - 1;

    struct Slice {
        std::size_t region;
        std::size_t offset;
        std::size_t length;
    };
    constexpr std::size_t kSliceBytes = std::size_t{1} << 20;
    std::vector<Slice> slices;
    for (std::size_t ri = 0; ri < regions.size(); ++ri) {
        const std::size_t size = regions[ri].size / 8 * 8;
        for (std::size_t off = 0; off < size; off += kSliceBytes) {
            slices.push_back(Slice{ri, off, std::min(kSliceBytes, size - off)});
        }
    }

    std::vector<std::vector<PointerEdge>> parts(slices.size());
    std::vector<std::uint64_t> coarse(slices.size(), 0);
    std::vector<std::uint64_t> words(slices.size(), 0);

    ParallelFor(st.threads, slices.size(), [&](std::size_t si) {
        const Slice& s = slices[si];
        const MemoryRegion& r = regions[s.region];
        const std::uint8_t* p = r.data.data() + s.offset;
        const std::uintptr_t base = r.base_addr + s.offset;
        const std::size_t n = s.length / 8;
        std::vector<PointerEdge>& out = parts[si];
        std::uint64_t passed = 0;
        const MemoryRegion* cache = nullptr;  // 局部性：相邻指针常指向同一区域

        auto validate = [&](std::size_t w) {
            const std::uint64_t v = Load<std::uint64_t>(p + w * 8);
            ++passed;
            const MemoryRegion* hit = (cache != nullptr && cache->Contains(v)) ? cache : snap.FindRegion(v);
            if (hit == nullptr) return;
            cache = hit;
            out.push_back(PointerEdge{base + w * 8, v});
        };

        std::size_t w = 0;
        if (config.use_avx2) {
            const __m256i vlo = _mm256_set1_epi64x(static_cast<long long>(lo));
            const __m256i vhi = _mm256_set1_epi64x(static_cast<long long>(hi));
            auto in_range4 = [&](std::size_t word) -> unsigned {
                const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + word * 8));
                const __m256i bad = _mm256_or_si256(_mm256_cmpgt_epi64(vlo, v), _mm256_cmpgt_epi64(v, vhi));
                return ~static_cast<unsigned>(_mm256_movemask_pd(_mm256_castsi256_pd(bad))) & 0xFu;
            };
            for (; w + 16 <= n; w += 16) {
                std::uint32_t m = in_range4(w) | (in_range4(w + 4) << 4) | (in_range4(w + 8) << 8) |
                                  (in_range4(w + 12) << 12);
                while (m != 0) {
                    validate(w + static_cast<std::size_t>(std::countr_zero(m)));
                    m &= m - 1;
                }
            }
        }
        for (; w < n; ++w) {
            const std::uint64_t v = Load<std::uint64_t>(p + w * 8);
            if (v >= lo && v <= hi) validate(w);
        }
        coarse[si] = passed;
        words[si] = n;
    });

    std::size_t total = 0;
    for (const auto& part : parts) total += part.size();
    edges.reserve(total);
    for (auto& part : parts) {
        edges.insert(edges.end(), part.begin(), part.end());
        std::vector<PointerEdge>().swap(part);
    }
    for (std::size_t i = 0; i < slices.size(); ++i) {
        st.coarse_candidates += coarse[i];
        st.words_scanned += words[i];
    }
    st.edges = edges.size();
    st.elapsed_ms = sw.ElapsedMs();
    if (stats != nullptr) *stats = st;
    return edges;
}

// ===========================================================================
// MapPointerGraph
// ===========================================================================
MapPointerGraph MapPointerGraph::Build(std::span<const PointerEdge> edges, GraphMetadata meta, GraphBuildStats* stats) {
    const prof::Stopwatch sw;
    MapPointerGraph g;
    g.meta_ = std::move(meta);
    for (const PointerEdge& e : edges) g.rev_[e.dst_addr].push_back(e.src_addr);
    g.edge_count_ = edges.size();
    for (const PointerEdge& e : edges) {
        if (g.meta_.FindStaticRange(e.src_addr) != nullptr) g.static_slots_.push_back(e.src_addr);
    }
    std::sort(g.static_slots_.begin(), g.static_slots_.end());
    g.static_slots_.erase(std::unique(g.static_slots_.begin(), g.static_slots_.end()), g.static_slots_.end());
    if (stats != nullptr) {
        stats->structure = "std::map";
        stats->sort = "-";
        stats->threads = 1;
        stats->edges = g.edge_count_;
        stats->static_slots = g.static_slots_.size();
        stats->total_ms = sw.ElapsedMs();
        stats->sort_ms = stats->total_ms;  // 插入即排序
        stats->index_ms = 0.0;
        stats->structure_bytes = g.ApproxMemoryBytes();
    }
    return g;
}

std::size_t MapPointerGraph::ApproxMemoryBytes() const noexcept {
    // MSVC _Tree_node<pair<const u64, vector<u64>>>：3 指针 + 2 字节标记（对齐到 8）+ 32 字节值 ≈ 64 B，
    // 外加每次堆分配约 16 B 头部
    constexpr std::size_t kNodeBytes = 64 + 16;
    std::size_t bytes = rev_.size() * kNodeBytes;
    for (const auto& [dst, srcs] : rev_) bytes += srcs.capacity() * sizeof(std::uint64_t) + 16;
    return bytes + static_slots_.capacity() * sizeof(std::uint64_t);
}

// ===========================================================================
// CSRPointerGraph
// ===========================================================================
void RadixSortEdges(std::vector<PointerEdge>& edges, bool by_dst, unsigned threads) {
    if (by_dst) {
        RadixSortImpl<true>(edges, ResolveThreads(threads));
    } else {
        RadixSortImpl<false>(edges, ResolveThreads(threads));
    }
}

CSRPointerGraph CSRPointerGraph::Build(std::vector<PointerEdge> edges, GraphMetadata meta, const CsrBuildConfig& config,
                                       GraphBuildStats* stats) {
    const prof::Stopwatch total;
    CSRPointerGraph g;
    g.meta_ = std::move(meta);
    g.fwd_ = std::move(edges);
    const unsigned threads = config.sort == EdgeSortAlgorithm::kRadix ? ResolveThreads(config.threads) : 1u;

    const prof::Stopwatch sort_sw;
    // 正向：提取结果天然按 src 升序；仅当输入来源未排序时才排序
    if (!std::is_sorted(g.fwd_.begin(), g.fwd_.end(), LessBySrc)) {
        if (config.sort == EdgeSortAlgorithm::kRadix) {
            RadixSortEdges(g.fwd_, false, threads);
        } else {
            std::sort(g.fwd_.begin(), g.fwd_.end(), LessBySrc);
        }
    }
    // 反向：按 (dst, src)。LSD 基数排序稳定，输入按 src 有序，故与 std::sort 结果逐元素一致
    g.rev_ = g.fwd_;
    if (config.sort == EdgeSortAlgorithm::kRadix) {
        RadixSortEdges(g.rev_, true, threads);
    } else {
        std::sort(g.rev_.begin(), g.rev_.end(), LessByDst);
    }
    const double sort_ms = sort_sw.ElapsedMs();

    const prof::Stopwatch index_sw;
    g.BuildIndexes();
    g.CollectStaticSlots();
    const double index_ms = index_sw.ElapsedMs();

    if (stats != nullptr) {
        stats->structure = "CSR";
        stats->sort = ToString(config.sort);
        stats->threads = threads;
        stats->edges = g.fwd_.size();
        stats->static_slots = g.static_slots_.size();
        stats->sort_ms = sort_ms;
        stats->index_ms = index_ms;
        stats->total_ms = total.ElapsedMs();
        stats->structure_bytes = g.MemoryBytes();
    }
    return g;
}

void CSRPointerGraph::BuildIndexes() {
    MakePageIndex<false>(fwd_, fwd_index_.pages, fwd_index_.ptr);
    MakePageIndex<true>(rev_, rev_index_.pages, rev_index_.ptr);
}

void CSRPointerGraph::CollectStaticSlots() {
    static_slots_.clear();
    for (const PointerEdge& e : fwd_) {
        if (meta_.FindStaticRange(e.src_addr) != nullptr) static_slots_.push_back(e.src_addr);
    }
}

std::span<const PointerEdge> CSRPointerGraph::RangeQueryRev(std::uint64_t dst_lo, std::uint64_t dst_hi) const noexcept {
    return RangeQueryImpl<true>(rev_, rev_index_.pages, rev_index_.ptr, dst_lo, dst_hi);
}

std::span<const PointerEdge> CSRPointerGraph::RangeQueryFwd(std::uint64_t src_lo, std::uint64_t src_hi) const noexcept {
    return RangeQueryImpl<false>(fwd_, fwd_index_.pages, fwd_index_.ptr, src_lo, src_hi);
}

std::size_t CSRPointerGraph::MemoryBytes() const noexcept {
    return (fwd_.capacity() + rev_.capacity()) * sizeof(PointerEdge) +
           (fwd_index_.pages.capacity() + rev_index_.pages.capacity()) * sizeof(std::uint64_t) +
           (fwd_index_.ptr.capacity() + rev_index_.ptr.capacity()) * sizeof(std::size_t) +
           static_slots_.capacity() * sizeof(std::uint64_t);
}

bool CSRPointerGraph::SaveToFile(const std::filesystem::path& path, std::string& error) const {
    std::ofstream os(path, std::ios::binary | std::ios::trunc);
    if (!os) {
        error = "cannot open " + path.string();
        return false;
    }
    HashedWriter w(os);
    w.Bytes(kMagic, sizeof(kMagic));
    w.Pod(kFormatVersion);
    w.Pod(std::uint32_t{0});
    w.Pod(meta_.pid);
    w.Pod(static_cast<std::uint32_t>(meta_.modules.size()));
    for (const ModuleInfo& m : meta_.modules) {
        w.Str(m.name);
        w.Str(m.path);
        w.Pod(static_cast<std::uint64_t>(m.base));
        w.Pod(static_cast<std::uint64_t>(m.size));
        w.Pod(static_cast<std::uint8_t>(m.pe_parsed ? 1 : 0));
        w.Pod(static_cast<std::uint32_t>(m.sections.size()));
        for (const ModuleSection& s : m.sections) {
            w.Str(s.name);
            w.Pod(static_cast<std::uint64_t>(s.begin));
            w.Pod(static_cast<std::uint64_t>(s.end));
            w.Pod(s.characteristics);
        }
    }
    w.Pod(static_cast<std::uint32_t>(meta_.static_ranges.size()));
    for (const StaticRange& r : meta_.static_ranges) {
        w.Pod(static_cast<std::uint64_t>(r.begin));
        w.Pod(static_cast<std::uint64_t>(r.end));
        w.Pod(static_cast<std::uint64_t>(r.module_index));
        w.Str(r.section);
    }
    w.Pod(static_cast<std::uint64_t>(static_slots_.size()));
    w.Bytes(static_slots_.data(), static_slots_.size() * sizeof(std::uint64_t));
    w.Pod(static_cast<std::uint64_t>(fwd_.size()));
    w.Bytes(fwd_.data(), fwd_.size() * sizeof(PointerEdge));
    w.Bytes(rev_.data(), rev_.size() * sizeof(PointerEdge));
    const std::uint64_t checksum = w.Finish();
    os.write(reinterpret_cast<const char*>(&checksum), sizeof(checksum));
    if (!os) {
        error = "write failed: " + path.string();
        return false;
    }
    return true;
}

bool CSRPointerGraph::LoadFromFile(const std::filesystem::path& path, CSRPointerGraph& out, std::string& error) {
    std::ifstream is(path, std::ios::binary | std::ios::ate);
    if (!is) {
        error = "cannot open " + path.string();
        return false;
    }
    const auto size = static_cast<std::size_t>(is.tellg());
    if (size < sizeof(kMagic) + 8 + 8) {
        error = "file too small";
        return false;
    }
    std::vector<std::uint8_t> bytes(size);
    is.seekg(0);
    is.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(size));
    if (!is) {
        error = "read failed";
        return false;
    }

    const std::uint64_t expected = Load<std::uint64_t>(bytes.data() + size - 8);
    if (HashBytes(kFnvBasis, bytes.data(), size - 8) != expected) {
        error = "checksum mismatch (file corrupted)";
        return false;
    }

    try {
        Reader r(bytes.data(), size - 8);
        char magic[8];
        r.Bytes(magic, sizeof(magic));
        if (std::memcmp(magic, kMagic, sizeof(kMagic)) != 0) throw std::runtime_error("bad magic");
        if (r.Pod<std::uint32_t>() != kFormatVersion) throw std::runtime_error("unsupported version");
        (void)r.Pod<std::uint32_t>();

        CSRPointerGraph g;
        g.meta_.pid = r.Pod<std::uint32_t>();
        const auto module_count = r.Pod<std::uint32_t>();
        for (std::uint32_t i = 0; i < module_count; ++i) {
            ModuleInfo m;
            m.name = r.Str();
            m.path = r.Str();
            m.base = static_cast<std::uintptr_t>(r.Pod<std::uint64_t>());
            m.size = static_cast<std::size_t>(r.Pod<std::uint64_t>());
            m.pe_parsed = r.Pod<std::uint8_t>() != 0;
            const auto sec_count = r.Pod<std::uint32_t>();
            if (sec_count > 4096) throw std::runtime_error("bad section count");
            for (std::uint32_t k = 0; k < sec_count; ++k) {
                ModuleSection s;
                s.name = r.Str();
                s.begin = static_cast<std::uintptr_t>(r.Pod<std::uint64_t>());
                s.end = static_cast<std::uintptr_t>(r.Pod<std::uint64_t>());
                s.characteristics = r.Pod<std::uint32_t>();
                m.sections.push_back(std::move(s));
            }
            g.meta_.modules.push_back(std::move(m));
        }
        const auto range_count = r.Pod<std::uint32_t>();
        for (std::uint32_t i = 0; i < range_count; ++i) {
            StaticRange sr;
            sr.begin = static_cast<std::uintptr_t>(r.Pod<std::uint64_t>());
            sr.end = static_cast<std::uintptr_t>(r.Pod<std::uint64_t>());
            sr.module_index = static_cast<std::size_t>(r.Pod<std::uint64_t>());
            sr.section = r.Str();
            if (sr.module_index >= g.meta_.modules.size()) throw std::runtime_error("bad module index");
            g.meta_.static_ranges.push_back(std::move(sr));
        }
        const auto slot_count = r.Pod<std::uint64_t>();
        if (slot_count > r.remaining() / sizeof(std::uint64_t)) throw std::runtime_error("bad static slot count");
        g.static_slots_.resize(static_cast<std::size_t>(slot_count));
        r.Bytes(g.static_slots_.data(), g.static_slots_.size() * sizeof(std::uint64_t));
        const auto edge_count = r.Pod<std::uint64_t>();
        if (edge_count > r.remaining() / (2 * sizeof(PointerEdge))) throw std::runtime_error("bad edge count");
        g.fwd_.resize(static_cast<std::size_t>(edge_count));
        g.rev_.resize(static_cast<std::size_t>(edge_count));
        r.Bytes(g.fwd_.data(), g.fwd_.size() * sizeof(PointerEdge));
        r.Bytes(g.rev_.data(), g.rev_.size() * sizeof(PointerEdge));
        if (r.remaining() != 0) throw std::runtime_error("trailing bytes");
        if (!std::is_sorted(g.fwd_.begin(), g.fwd_.end(), LessBySrc) ||
            !std::is_sorted(g.rev_.begin(), g.rev_.end(), LessByDst)) {
            throw std::runtime_error("edge arrays are not sorted");
        }
        g.BuildIndexes();
        out = std::move(g);
    } catch (const std::exception& e) {
        error = std::string("malformed graph file: ") + e.what();
        return false;
    }
    return true;
}

}  // namespace mpl
