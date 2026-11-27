// =============================================================================
// core/pointer_solver.cpp
// =============================================================================
#include "core/pointer_solver.h"

#include "common/profiler.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cstring>
#include <fstream>
#include <iterator>
#include <chrono>
#include <limits>
#include <memory>
#include <stdexcept>
#include <thread>

namespace mpl {
namespace {

using Clock = std::chrono::steady_clock;
constexpr std::uint32_t kNone = std::numeric_limits<std::uint32_t>::max();
constexpr int kMaxSupportedDepth = 16;

[[nodiscard]] inline std::uint64_t Mix64(std::uint64_t k) noexcept {
    k ^= k >> 33;
    k *= 0xFF51AFD7ED558CCDull;
    k ^= k >> 33;
    k *= 0xC4CEB9FE1A85EC53ull;
    k ^= k >> 33;
    return k;
}

// ---------------------------------------------------------------------------
// 扁平开放寻址哈希集合（键 0 保留为空槽；用户态地址恒非 0）
// ---------------------------------------------------------------------------
class FlatSet64 {
public:
    FlatSet64() { Reset(1024); }

    [[nodiscard]] bool Contains(std::uint64_t key) const noexcept {
        for (std::size_t i = Mix64(key) & mask_;; i = (i + 1) & mask_) {
            const std::uint64_t s = slots_[i];
            if (s == key) return true;
            if (s == 0) return false;
        }
    }

    void Insert(std::uint64_t key) {
        if ((size_ + 1) * 2 > slots_.size()) Grow();
        InsertNoGrow(key);
    }

    [[nodiscard]] std::size_t size() const noexcept { return size_; }

private:
    void Reset(std::size_t capacity) {
        slots_.assign(capacity, 0);
        mask_ = capacity - 1;
        size_ = 0;
    }
    void InsertNoGrow(std::uint64_t key) noexcept {
        for (std::size_t i = Mix64(key) & mask_;; i = (i + 1) & mask_) {
            if (slots_[i] == key) return;
            if (slots_[i] == 0) {
                slots_[i] = key;
                ++size_;
                return;
            }
        }
    }
    void Grow() {
        std::vector<std::uint64_t> old = std::move(slots_);
        Reset(old.size() * 2);
        for (const std::uint64_t k : old) {
            if (k != 0) InsertNoGrow(k);
        }
    }

    std::vector<std::uint64_t> slots_;
    std::size_t mask_ = 0;
    std::size_t size_ = 0;
};

// 扁平哈希表：槽位地址 → 正向前沿链表头
class FlatHeadMap {
public:
    explicit FlatHeadMap(std::size_t expected = 16) {
        std::size_t cap = 16;
        while (cap < expected * 2) cap <<= 1;
        keys_.assign(cap, 0);
        values_.assign(cap, kNone);
        mask_ = cap - 1;
    }

    [[nodiscard]] std::uint32_t Find(std::uint64_t key) const noexcept {
        for (std::size_t i = Mix64(key) & mask_;; i = (i + 1) & mask_) {
            if (keys_[i] == key) return values_[i];
            if (keys_[i] == 0) return kNone;
        }
    }

    // 容量在构造时按条目数一次性确定（装载因子 ≤ 0.5），不再扩容
    std::uint32_t& Slot(std::uint64_t key) noexcept {
        for (std::size_t i = Mix64(key) & mask_;; i = (i + 1) & mask_) {
            if (keys_[i] == key) return values_[i];
            if (keys_[i] == 0) {
                keys_[i] = key;
                return values_[i];
            }
        }
    }

    [[nodiscard]] std::size_t bytes() const noexcept {
        return keys_.size() * sizeof(std::uint64_t) + values_.size() * sizeof(std::uint32_t);
    }

private:
    std::vector<std::uint64_t> keys_;
    std::vector<std::uint32_t> values_;
    std::size_t mask_ = 0;
};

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
// 求解上下文
// ---------------------------------------------------------------------------
struct FwdEntry {
    std::uint64_t slot;       // 第 level 层到达的槽位 s(level)
    std::uint32_t parent;     // 上一层条目；第 0 层为 kNone
    std::int32_t offset;      // off(level-1)：*s(level-1) + offset == slot
    std::uint32_t next_same;  // 同一槽位的下一条目（不同前缀）
    std::uint8_t level;
};

struct Frontier {
    std::vector<FwdEntry> entries;
    FlatHeadMap index{16};
};

struct Context {
    bool prune = false;
    bool mitm = false;
    int max_bwd = 0;                 // 反向最大层数
    std::uint64_t max_offset = 0;
    std::uint64_t leaf_align = 1;
    std::uint64_t ptr_align = 1;
    std::vector<StaticRange> roots;  // 经 root_modules 过滤的静态区间（升序）
    const Frontier* frontier = nullptr;

    [[nodiscard]] bool IsRoot(std::uint64_t addr) const noexcept {
        auto it = std::upper_bound(roots.begin(), roots.end(), addr,
                                   [](std::uint64_t a, const StaticRange& r) { return a < r.begin; });
        if (it == roots.begin()) return false;
        --it;
        return it->Contains(addr);
    }
};

struct SharedState {
    std::atomic<bool> stop{false};
    std::atomic<int> reason{0};  // 1 = timeout, 2 = result cap
    std::atomic<std::uint64_t> results{0};
    bool has_deadline = false;
    Clock::time_point deadline{};
    std::uint64_t max_results = 0;

    void Halt(int why) noexcept {
        int expected = 0;
        reason.compare_exchange_strong(expected, why);
        stop.store(true, std::memory_order_relaxed);
    }
};

struct TaskOutput {
    std::vector<CompactChain> chains;
    std::vector<std::int32_t> offsets;
};

Context MakeContext(const SolverConfig& cfg, const GraphMetadata& meta, bool prune) {
    if (cfg.max_depth < 1 || cfg.max_depth > kMaxSupportedDepth) {
        throw std::invalid_argument("SolverConfig.max_depth must be in [1, 16]");
    }
    if (cfg.max_offset < 0) throw std::invalid_argument("SolverConfig.max_offset must be >= 0");
    Context ctx;
    ctx.prune = prune;
    ctx.max_bwd = cfg.max_depth;
    ctx.max_offset = static_cast<std::uint64_t>(cfg.max_offset);
    ctx.leaf_align = prune ? std::max<std::uint64_t>(1, cfg.leaf_align) : 1;
    ctx.ptr_align = prune ? std::max<std::uint64_t>(1, cfg.ptr_align) : 1;
    for (const StaticRange& r : meta.static_ranges) {
        bool allowed = cfg.root_modules.empty();
        for (const std::string& name : cfg.root_modules) {
            allowed = allowed || EqualsIgnoreCase(meta.modules[r.module_index].name, name);
        }
        if (allowed) ctx.roots.push_back(r);
    }
    return ctx;
}

// ---------------------------------------------------------------------------
// 反向搜索器（每线程一个实例：私有记忆表与计数器）
// ---------------------------------------------------------------------------
template <class Graph>
class BackwardSearcher {
public:
    BackwardSearcher(const Graph& graph, const Context& ctx, SharedState& shared)
        : graph_(graph), ctx_(ctx), shared_(shared) {}

    // 头任务：第 1 层节点自身的产出（静态根 / b==B 时与前沿求交），不向下展开
    void RunHead(std::uint64_t target, const PointerEdge& e1, TaskOutput& out) {
        out_ = &out;
        path_off_[0] = static_cast<std::int32_t>(target - e1.dst_addr);
        path_node_[0] = e1.src_addr;
        ++stats_.expansions;
        Flags f;
        if (ctx_.mitm && ctx_.max_bwd == 1) {
            Meet(e1.src_addr, 1, f);
        } else if (ctx_.IsRoot(e1.src_addr)) {
            Emit(e1.src_addr, 1, {});
        }
    }

    // 子任务：固定前两层 (e1, e2)，从第 2 层继续回溯
    void RunChild(std::uint64_t target, const PointerEdge& e1, const PointerEdge& e2, TaskOutput& out) {
        out_ = &out;
        path_off_[0] = static_cast<std::int32_t>(target - e1.dst_addr);
        path_node_[0] = e1.src_addr;
        path_off_[1] = static_cast<std::int32_t>(e1.src_addr - e2.dst_addr);
        path_node_[1] = e2.src_addr;
        (void)Expand(e2.src_addr, 2);
    }

    [[nodiscard]] SolveStats& stats() noexcept { return stats_; }
    [[nodiscard]] std::size_t memo_size() const noexcept { return memo_.size(); }

private:
    struct Flags {
        bool emitted = false;  // 子树内产出过链
        bool cut = false;      // 子树内发生过路径相关剪枝（环 / 中止），结果不可记忆
    };

    bool ShouldStop() noexcept {
        if (shared_.stop.load(std::memory_order_relaxed)) return true;
        if ((++tick_ & 1023u) == 0 && shared_.has_deadline && Clock::now() >= shared_.deadline) {
            shared_.Halt(1);
            return true;
        }
        return false;
    }

    [[nodiscard]] bool OnPath(std::uint64_t slot, int b) const noexcept {
        for (int i = 0; i < b; ++i) {
            if (path_node_[i] == slot) return true;
        }
        return false;
    }

    // path_off_[0..b) 为反向路径偏移（[0] 为叶偏移），输出时翻转为正向顺序
    void Emit(std::uint64_t root, int b, std::span<const std::int32_t> prefix) {
        CompactChain c;
        c.root_slot = root;
        c.offset_begin = static_cast<std::uint32_t>(out_->offsets.size());
        c.depth = static_cast<std::uint8_t>(prefix.size() + static_cast<std::size_t>(b));
        out_->offsets.insert(out_->offsets.end(), prefix.begin(), prefix.end());
        for (int i = b - 1; i >= 0; --i) out_->offsets.push_back(path_off_[i]);
        out_->chains.push_back(c);
        if (shared_.results.fetch_add(1, std::memory_order_relaxed) + 1 >= shared_.max_results) shared_.Halt(2);
    }

    // b == B：与正向前沿求交
    void Meet(std::uint64_t slot, int b, Flags& f) {
        const Frontier& fr = *ctx_.frontier;
        for (std::uint32_t e = fr.index.Find(slot); e != kNone; e = fr.entries[e].next_same) {
            std::array<std::int32_t, kMaxSupportedDepth> offs{};
            std::array<std::uint64_t, kMaxSupportedDepth> nodes{};
            const int j = fr.entries[e].level;
            std::uint32_t cur = e;
            for (int k = j - 1; k >= 0; --k) {
                offs[static_cast<std::size_t>(k)] = fr.entries[cur].offset;
                cur = fr.entries[cur].parent;
                nodes[static_cast<std::size_t>(k)] = fr.entries[cur].slot;
            }
            bool overlap = false;
            for (int k = 0; k < j && !overlap; ++k) overlap = OnPath(nodes[static_cast<std::size_t>(k)], b);
            if (overlap) {
                ++stats_.pruned_cycle;
                f.cut = true;
                continue;
            }
            const std::uint64_t root = j > 0 ? nodes[0] : slot;
            Emit(root, b, std::span<const std::int32_t>(offs.data(), static_cast<std::size_t>(j)));
            f.emitted = true;
            if (shared_.stop.load(std::memory_order_relaxed)) return;
        }
    }

    Flags Expand(std::uint64_t slot, int b) {
        Flags f;
        if (ShouldStop()) {
            f.cut = true;
            return f;
        }
        ++stats_.expansions;
        if (ctx_.mitm && b == ctx_.max_bwd) {
            Meet(slot, b, f);
            return f;
        }
        if (ctx_.IsRoot(slot)) {
            Emit(slot, b, {});
            f.emitted = true;
        }
        if (b >= ctx_.max_bwd) return f;

        const std::uint64_t key = slot | (static_cast<std::uint64_t>(ctx_.max_bwd - b) << 56);
        if (ctx_.prune && memo_.Contains(key)) {
            ++stats_.memo_hits;
            return f;
        }

        ++stats_.range_queries;
        const std::uint64_t lo = slot > ctx_.max_offset ? slot - ctx_.max_offset : 0;
        graph_.ForEachInRange(lo, slot, [&](const PointerEdge& e) {
            if (shared_.stop.load(std::memory_order_relaxed)) {
                f.cut = true;
                return;
            }
            ++stats_.edges_examined;
            const std::uint64_t off = slot - e.dst_addr;
            if (ctx_.prune) {
                if (off % ctx_.ptr_align != 0) {
                    ++stats_.pruned_alignment;
                    return;
                }
                if (OnPath(e.src_addr, b)) {
                    ++stats_.pruned_cycle;
                    f.cut = true;
                    return;
                }
            }
            path_off_[static_cast<std::size_t>(b)] = static_cast<std::int32_t>(off);
            path_node_[static_cast<std::size_t>(b)] = e.src_addr;
            const Flags child = Expand(e.src_addr, b + 1);
            f.emitted = f.emitted || child.emitted;
            f.cut = f.cut || child.cut;
        });

        if (ctx_.prune && !f.emitted && !f.cut) memo_.Insert(key);
        return f;
    }

    const Graph& graph_;
    const Context& ctx_;
    SharedState& shared_;
    TaskOutput* out_ = nullptr;
    FlatSet64 memo_;
    SolveStats stats_{};
    std::uint32_t tick_ = 0;
    std::array<std::int32_t, kMaxSupportedDepth + 1> path_off_{};
    std::array<std::uint64_t, kMaxSupportedDepth + 1> path_node_{};
};

[[nodiscard]] bool InPrefix(const std::vector<FwdEntry>& entries, std::uint32_t idx, std::uint64_t slot) noexcept {
    for (std::uint32_t cur = idx; cur != kNone; cur = entries[cur].parent) {
        if (entries[cur].slot == slot) return true;
    }
    return false;
}

// 正向受限展开：从 R 出发展开 k_fwd 层；超过 max_nodes 时整层回退
Frontier BuildFrontier(const CSRPointerGraph& g, const Context& ctx, int k_fwd, std::size_t max_nodes, int& k_eff) {
    Frontier fr;
    for (const std::uint64_t s : g.static_slots()) {
        if (ctx.IsRoot(s)) fr.entries.push_back(FwdEntry{s, kNone, 0, kNone, 0});
    }
    k_eff = 0;
    std::size_t level_begin = 0;
    for (int level = 1; level <= k_fwd; ++level) {
        const std::size_t level_end = fr.entries.size();
        bool overflow = false;
        for (std::size_t i = level_begin; i < level_end && !overflow; ++i) {
            const std::uint64_t slot = fr.entries[i].slot;
            const auto value = g.RangeQueryFwd(slot, slot);
            if (value.empty()) continue;
            const std::uint64_t p = value.front().dst_addr;
            for (const PointerEdge& c : g.RangeQueryFwd(p, p + ctx.max_offset)) {
                const std::uint64_t off = c.src_addr - p;
                if (off % ctx.ptr_align != 0) continue;
                if (InPrefix(fr.entries, static_cast<std::uint32_t>(i), c.src_addr)) continue;
                fr.entries.push_back(FwdEntry{c.src_addr, static_cast<std::uint32_t>(i),
                                              static_cast<std::int32_t>(off), kNone, static_cast<std::uint8_t>(level)});
                if (fr.entries.size() > max_nodes) {
                    overflow = true;
                    break;
                }
            }
        }
        if (overflow) {
            fr.entries.resize(level_end);  // 熔断：丢弃整层，保证剩余层完整
            break;
        }
        k_eff = level;
        level_begin = level_end;
    }
    fr.index = FlatHeadMap(fr.entries.size());
    for (std::size_t i = fr.entries.size(); i-- > 0;) {
        std::uint32_t& head = fr.index.Slot(fr.entries[i].slot);
        fr.entries[i].next_same = head;
        head = static_cast<std::uint32_t>(i);
    }
    return fr;
}

void Accumulate(SolveStats& total, const SolveStats& s) noexcept {
    total.expansions += s.expansions;
    total.range_queries += s.range_queries;
    total.edges_examined += s.edges_examined;
    total.pruned_alignment += s.pruned_alignment;
    total.pruned_cycle += s.pruned_cycle;
    total.memo_hits += s.memo_hits;
    total.memo_entries += s.memo_entries;
}

template <class Graph>
SolveResult RunSearch(const Graph& graph, std::uint64_t target, const SolverConfig& cfg, const Context& ctx,
                      unsigned threads, SolveStats stats, const prof::Stopwatch& sw) {
    SharedState shared;
    shared.max_results = std::max<std::uint64_t>(1, cfg.max_results);
    if (cfg.timeout_ms > 0.0) {
        shared.has_deadline = true;
        shared.deadline = Clock::now() + std::chrono::microseconds(static_cast<std::int64_t>(cfg.timeout_ms * 1000.0));
    }

    // 两级任务切分：第 1 层边 e1（头任务）+ 其前驱边 e2（子任务）。
    // 指向目标窗口的第 1 层边往往只有个位数，按第 2 层切分才能喂饱多线程。
    // 剪枝判定（叶对齐 / 指针对齐 / 环）在生成任务时完成，与递归内的判定完全一致。
    struct Task {
        PointerEdge e1;
        PointerEdge e2;
        bool head;
    };
    std::vector<Task> tasks;
    SolveStats gen{};
    const std::uint64_t lo = target > ctx.max_offset ? target - ctx.max_offset : 0;
    std::vector<PointerEdge> level1;
    graph.ForEachInRange(lo, target, [&](const PointerEdge& e) { level1.push_back(e); });
    ++gen.range_queries;
    for (const PointerEdge& e1 : level1) {
        ++gen.edges_examined;
        if (ctx.prune && (target - e1.dst_addr) % ctx.leaf_align != 0) {
            ++gen.pruned_alignment;
            continue;
        }
        tasks.push_back(Task{e1, e1, true});
        if (ctx.max_bwd < 2) continue;
        const std::uint64_t s1 = e1.src_addr;
        const std::uint64_t lo2 = s1 > ctx.max_offset ? s1 - ctx.max_offset : 0;
        ++gen.range_queries;
        graph.ForEachInRange(lo2, s1, [&](const PointerEdge& e2) {
            ++gen.edges_examined;
            if (ctx.prune) {
                if ((s1 - e2.dst_addr) % ctx.ptr_align != 0) {
                    ++gen.pruned_alignment;
                    return;
                }
                if (e2.src_addr == s1) {
                    ++gen.pruned_cycle;
                    return;
                }
            }
            tasks.push_back(Task{e1, e2, false});
        });
    }
    Accumulate(stats, gen);

    std::vector<TaskOutput> outputs(tasks.size());
    const unsigned n = static_cast<unsigned>(std::clamp<std::size_t>(threads, 1, std::max<std::size_t>(1, tasks.size())));
    std::vector<SolveStats> thread_stats(n);
    std::atomic<std::size_t> next{0};

    auto worker = [&](unsigned t) {
        BackwardSearcher<Graph> searcher(graph, ctx, shared);
        for (;;) {
            const std::size_t i = next.fetch_add(1, std::memory_order_relaxed);
            if (i >= tasks.size() || shared.stop.load(std::memory_order_relaxed)) break;
            if (tasks[i].head) {
                searcher.RunHead(target, tasks[i].e1, outputs[i]);
            } else {
                searcher.RunChild(target, tasks[i].e1, tasks[i].e2, outputs[i]);
            }
        }
        thread_stats[t] = searcher.stats();
        thread_stats[t].memo_entries = searcher.memo_size();
    };
    if (n == 1) {
        worker(0);
    } else {
        std::vector<std::jthread> pool;
        pool.reserve(n - 1);
        for (unsigned t = 1; t < n; ++t) pool.emplace_back(worker, t);
        worker(0);
    }

    // 按任务顺序合并 → 与线程调度无关的确定性输出
    SolveResult res;
    std::size_t total_chains = 0;
    std::size_t total_offsets = 0;
    for (const TaskOutput& o : outputs) {
        total_chains += o.chains.size();
        total_offsets += o.offsets.size();
    }
    res.chains.reserve(total_chains);
    res.offsets.reserve(total_offsets);
    for (const TaskOutput& o : outputs) {
        const auto base = static_cast<std::uint32_t>(res.offsets.size());
        for (CompactChain c : o.chains) {
            c.offset_begin += base;
            res.chains.push_back(c);
        }
        res.offsets.insert(res.offsets.end(), o.offsets.begin(), o.offsets.end());
    }

    for (const SolveStats& s : thread_stats) Accumulate(stats, s);
    stats.threads = n;
    const int reason = shared.reason.load();
    stats.status = reason == 1 ? SolveStatus::kTimeout : reason == 2 ? SolveStatus::kResultCap : SolveStatus::kComplete;
    stats.elapsed_ms = sw.ElapsedMs();
    res.stats = stats;
    return res;
}

unsigned ResolveThreads(unsigned requested) noexcept {
    if (requested == 0) requested = std::thread::hardware_concurrency();
    return std::max(1u, requested);
}

std::size_t CountRoots(const std::vector<std::uint64_t>& slots, const Context& ctx) {
    return static_cast<std::size_t>(
        std::count_if(slots.begin(), slots.end(), [&ctx](std::uint64_t s) { return ctx.IsRoot(s); }));
}

}  // namespace

// ===========================================================================
// SolveResult
// ===========================================================================
PointerChain SolveResult::ToPointerChain(std::size_t index, const GraphMetadata& meta) const {
    const CompactChain& c = chains[index];
    PointerChain pc;
    if (const ModuleInfo* m = meta.FindModule(c.root_slot)) {
        pc.module_name = m->name;
        pc.module_offset = c.root_slot - m->base;
    } else {
        pc.module_name = "?";
        pc.module_offset = c.root_slot;
    }
    for (const std::int32_t o : OffsetsOf(c)) pc.offsets.push_back(o);
    return pc;
}

std::vector<PointerChain> SolveResult::ToPointerChains(const GraphMetadata& meta) const {
    std::vector<PointerChain> out;
    out.reserve(chains.size());
    for (std::size_t i = 0; i < chains.size(); ++i) out.push_back(ToPointerChain(i, meta));
    return out;
}

bool SolveResult::Contains(const PointerChain& chain, const GraphMetadata& meta) const {
    const ModuleInfo* m = meta.FindModuleByName(chain.module_name);
    if (m == nullptr) return false;
    const std::uint64_t root = m->base + chain.module_offset;
    for (const CompactChain& c : chains) {
        if (c.root_slot != root || c.depth != chain.offsets.size()) continue;
        const auto offs = OffsetsOf(c);
        if (std::equal(offs.begin(), offs.end(), chain.offsets.begin(),
                       [](std::int32_t a, std::int64_t b) { return a == b; })) {
            return true;
        }
    }
    return false;
}

std::vector<std::vector<std::int64_t>> SolveResult::CanonicalSorted() const {
    std::vector<std::vector<std::int64_t>> keys;
    keys.reserve(chains.size());
    for (const CompactChain& c : chains) {
        std::vector<std::int64_t> k;
        k.reserve(static_cast<std::size_t>(c.depth) + 1);
        k.push_back(static_cast<std::int64_t>(c.root_slot));
        for (const std::int32_t o : OffsetsOf(c)) k.push_back(o);
        keys.push_back(std::move(k));
    }
    std::sort(keys.begin(), keys.end());
    return keys;
}

namespace {

int CompareChains(const SolveResult& a, std::size_t i, const SolveResult& b, std::size_t j) noexcept {
    const CompactChain& x = a.chains[i];
    const CompactChain& y = b.chains[j];
    if (x.root_slot != y.root_slot) return x.root_slot < y.root_slot ? -1 : 1;
    const auto ox = a.OffsetsOf(x);
    const auto oy = b.OffsetsOf(y);
    const std::size_t n = std::min(ox.size(), oy.size());
    for (std::size_t k = 0; k < n; ++k) {
        if (ox[k] != oy[k]) return ox[k] < oy[k] ? -1 : 1;
    }
    if (ox.size() != oy.size()) return ox.size() < oy.size() ? -1 : 1;
    return 0;
}

std::vector<std::uint32_t> SortedOrder(const SolveResult& r) {
    std::vector<std::uint32_t> order(r.chains.size());
    for (std::size_t i = 0; i < order.size(); ++i) order[i] = static_cast<std::uint32_t>(i);
    std::sort(order.begin(), order.end(),
              [&r](std::uint32_t a, std::uint32_t b) { return CompareChains(r, a, r, b) < 0; });
    return order;
}

}  // namespace

bool SolveResult::SameChainSet(const SolveResult& other) const {
    if (chains.size() != other.chains.size()) return false;
    const auto oa = SortedOrder(*this);
    const auto ob = SortedOrder(other);
    for (std::size_t k = 0; k < oa.size(); ++k) {
        if (CompareChains(*this, oa[k], other, ob[k]) != 0) return false;
    }
    return true;
}

bool SolveResult::IsSubsetOf(const SolveResult& other) const {
    if (chains.size() > other.chains.size()) return false;
    const auto oa = SortedOrder(*this);
    const auto ob = SortedOrder(other);
    std::size_t j = 0;
    for (const std::uint32_t i : oa) {
        while (j < ob.size() && CompareChains(*this, i, other, ob[j]) > 0) ++j;
        if (j == ob.size() || CompareChains(*this, i, other, ob[j]) != 0) return false;
        ++j;
    }
    return true;
}

// ===========================================================================
// PointerSolver
// ===========================================================================
SolveResult PointerSolver::Solve(const MapPointerGraph& graph, std::uint64_t target) const {
    if (config_.algorithm != SolverAlgorithm::kBaselineMapDFS) {
        throw std::invalid_argument("MapPointerGraph only supports SolverAlgorithm::kBaselineMapDFS");
    }
    const prof::Stopwatch sw;
    const Context ctx = MakeContext(config_, graph.meta(), false);
    SolveStats stats;
    stats.algorithm = config_.algorithm;
    stats.bwd_depth = ctx.max_bwd;
    stats.root_count = CountRoots(graph.static_slots(), ctx);
    return RunSearch(graph, target, config_, ctx, 1, stats, sw);
}

SolveResult PointerSolver::Solve(const CSRPointerGraph& graph, std::uint64_t target) const {
    if (config_.algorithm == SolverAlgorithm::kBaselineMapDFS) {
        throw std::invalid_argument("kBaselineMapDFS requires a MapPointerGraph");
    }
    const prof::Stopwatch sw;
    const bool prune = config_.prunes();
    Context ctx = MakeContext(config_, graph.meta(), prune);
    SolveStats stats;
    stats.algorithm = config_.algorithm;
    stats.root_count = CountRoots(graph.static_slots(), ctx);

    Frontier frontier;
    unsigned threads = 1;
    if (config_.algorithm == SolverAlgorithm::kAsymmetricMitM) {
        const int k_req = std::clamp(config_.k_fwd, 0, config_.max_depth - 1);
        const prof::Stopwatch fsw;
        int k_eff = 0;
        frontier = BuildFrontier(graph, ctx, k_req, std::max<std::size_t>(1, config_.max_fwd_nodes), k_eff);
        stats.fwd_build_ms = fsw.ElapsedMs();
        stats.fwd_nodes = frontier.entries.size();
        stats.k_fwd_effective = k_eff;
        ctx.mitm = true;
        ctx.frontier = &frontier;
        ctx.max_bwd = config_.max_depth - k_eff;
        threads = ResolveThreads(config_.threads);
    }
    stats.bwd_depth = ctx.max_bwd;
    return RunSearch(graph, target, config_, ctx, threads, stats, sw);
}

// ===========================================================================
// Rescan
// ===========================================================================
namespace {

enum class ResolveOutcome : std::uint8_t { kResolved, kModuleMissing, kBrokenDeref };

ResolveOutcome ResolveImpl(const PointerChain& chain, const MemorySnapshot& snap, std::uint64_t& final_addr) {
    const ModuleInfo* m = snap.FindModuleByName(chain.module_name);
    if (m == nullptr || chain.offsets.empty()) return ResolveOutcome::kModuleMissing;
    std::uint64_t addr = m->base + chain.module_offset;
    for (const std::int64_t off : chain.offsets) {
        const auto v = snap.ReadValue<std::uint64_t>(addr);
        if (!v) return ResolveOutcome::kBrokenDeref;
        addr = *v + static_cast<std::uint64_t>(off);
    }
    final_addr = addr;
    return ResolveOutcome::kResolved;
}

}  // namespace

std::optional<std::uint64_t> ResolveChain(const PointerChain& chain, const MemorySnapshot& snap) {
    std::uint64_t addr = 0;
    if (ResolveImpl(chain, snap, addr) != ResolveOutcome::kResolved) return std::nullopt;
    return addr;
}

RescanResult RescanChains(std::span<const PointerChain> chains, const MemorySnapshot& snap, std::uint64_t target,
                          unsigned threads) {
    const prof::Stopwatch sw;
    // 0 = alive, 1 = module missing, 2 = broken deref, 3 = wrong target
    std::vector<std::uint8_t> verdict(chains.size(), 0);
    std::atomic<std::size_t> next{0};
    constexpr std::size_t kBatch = 4096;
    auto worker = [&]() {
        for (;;) {
            const std::size_t begin = next.fetch_add(kBatch, std::memory_order_relaxed);
            if (begin >= chains.size()) break;
            const std::size_t end = std::min(chains.size(), begin + kBatch);
            for (std::size_t i = begin; i < end; ++i) {
                std::uint64_t addr = 0;
                switch (ResolveImpl(chains[i], snap, addr)) {
                    case ResolveOutcome::kModuleMissing: verdict[i] = 1; break;
                    case ResolveOutcome::kBrokenDeref:   verdict[i] = 2; break;
                    case ResolveOutcome::kResolved:      verdict[i] = addr == target ? 0 : 3; break;
                }
            }
        }
    };
    const unsigned n = ResolveThreads(threads);
    if (n <= 1 || chains.size() < 2 * kBatch) {
        worker();
    } else {
        std::vector<std::jthread> pool;
        for (unsigned t = 1; t < n; ++t) pool.emplace_back(worker);
        worker();
    }

    RescanResult res;
    res.stats.input = chains.size();
    for (std::size_t i = 0; i < chains.size(); ++i) {
        switch (verdict[i]) {
            case 0: res.alive.push_back(chains[i]); break;
            case 1: ++res.stats.module_missing; break;
            case 2: ++res.stats.broken_deref; break;
            default: ++res.stats.wrong_target; break;
        }
    }
    res.stats.alive = res.alive.size();
    res.stats.elapsed_ms = sw.ElapsedMs();
    return res;
}

}  // namespace mpl

// ===========================================================================
// 候选链文件
// ===========================================================================
namespace mpl {
namespace {

constexpr char kChainMagic[8] = {'M', 'P', 'L', 'C', 'H', 'N', '0', '1'};
constexpr std::uint32_t kChainVersion = 1;

std::uint64_t Fnv64(const std::vector<std::uint8_t>& bytes, std::size_t n) noexcept {
    std::uint64_t h = 0xCBF29CE484222325ull;
    for (std::size_t i = 0; i < n; ++i) h = (h ^ bytes[i]) * 0x100000001B3ull;
    return h;
}

class ByteWriter {
public:
    template <class T>
    void Pod(const T& v) {
        const auto* p = reinterpret_cast<const std::uint8_t*>(&v);
        bytes.insert(bytes.end(), p, p + sizeof(T));
    }
    void Str(const std::string& s) {
        Pod(static_cast<std::uint32_t>(s.size()));
        bytes.insert(bytes.end(), s.begin(), s.end());
    }
    std::vector<std::uint8_t> bytes;
};

class ByteReader {
public:
    ByteReader(const std::vector<std::uint8_t>& b, std::size_t n) : b_(b), n_(n) {}
    template <class T>
    T Pod() {
        if (sizeof(T) > n_ - pos_) throw std::runtime_error("truncated chain file");
        T v{};
        std::memcpy(&v, b_.data() + pos_, sizeof(T));
        pos_ += sizeof(T);
        return v;
    }
    std::string Str() {
        const auto len = Pod<std::uint32_t>();
        if (len > 4096 || len > n_ - pos_) throw std::runtime_error("bad string");
        std::string s(reinterpret_cast<const char*>(b_.data() + pos_), len);
        pos_ += len;
        return s;
    }
    [[nodiscard]] std::size_t remaining() const noexcept { return n_ - pos_; }

private:
    const std::vector<std::uint8_t>& b_;
    std::size_t n_;
    std::size_t pos_ = 0;
};

}  // namespace

bool SaveChains(const std::filesystem::path& path, std::span<const PointerChain> chains, const ChainFileInfo& info,
                std::string& error) {
    ByteWriter w;
    w.bytes.insert(w.bytes.end(), std::begin(kChainMagic), std::end(kChainMagic));
    w.Pod(kChainVersion);
    w.Str(info.process);
    w.Pod(info.pid);
    w.Pod(info.target);
    w.Pod(info.created_unix);
    w.Pod(info.max_depth);
    w.Pod(info.max_offset);
    w.Pod(static_cast<std::uint64_t>(chains.size()));
    for (const PointerChain& c : chains) {
        if (c.offsets.size() > 255) {
            error = "chain too deep to serialize";
            return false;
        }
        w.Str(c.module_name);
        w.Pod(static_cast<std::uint64_t>(c.module_offset));
        w.Pod(static_cast<std::uint8_t>(c.offsets.size()));
        for (const std::int64_t o : c.offsets) w.Pod(o);
    }
    const std::uint64_t sum = Fnv64(w.bytes, w.bytes.size());
    w.Pod(sum);
    std::ofstream os(path, std::ios::binary | std::ios::trunc);
    os.write(reinterpret_cast<const char*>(w.bytes.data()), static_cast<std::streamsize>(w.bytes.size()));
    if (!os) {
        error = "cannot write " + path.string();
        return false;
    }
    return true;
}

bool LoadChains(const std::filesystem::path& path, std::vector<PointerChain>& chains, ChainFileInfo* info,
                std::string& error) {
    std::ifstream is(path, std::ios::binary);
    if (!is) {
        error = "cannot open " + path.string();
        return false;
    }
    const std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(is)), std::istreambuf_iterator<char>());
    if (bytes.size() < sizeof(kChainMagic) + 8 || std::memcmp(bytes.data(), kChainMagic, sizeof(kChainMagic)) != 0) {
        error = "not a mem-pointer-lab chain file";
        return false;
    }
    std::uint64_t stored = 0;
    std::memcpy(&stored, bytes.data() + bytes.size() - 8, 8);
    if (Fnv64(bytes, bytes.size() - 8) != stored) {
        error = "checksum mismatch (file corrupted)";
        return false;
    }
    try {
        ByteReader r(bytes, bytes.size() - 8);
        for (std::size_t i = 0; i < sizeof(kChainMagic); ++i) (void)r.Pod<char>();
        if (r.Pod<std::uint32_t>() != kChainVersion) throw std::runtime_error("unsupported version");
        ChainFileInfo meta;
        meta.process = r.Str();
        meta.pid = r.Pod<std::uint32_t>();
        meta.target = r.Pod<std::uint64_t>();
        meta.created_unix = r.Pod<std::uint64_t>();
        meta.max_depth = r.Pod<std::int32_t>();
        meta.max_offset = r.Pod<std::int64_t>();
        const auto count = r.Pod<std::uint64_t>();
        if (count > r.remaining()) throw std::runtime_error("bad chain count");
        std::vector<PointerChain> out;
        out.reserve(static_cast<std::size_t>(count));
        for (std::uint64_t i = 0; i < count; ++i) {
            PointerChain c;
            c.module_name = r.Str();
            c.module_offset = static_cast<std::uintptr_t>(r.Pod<std::uint64_t>());
            const auto depth = r.Pod<std::uint8_t>();
            c.offsets.resize(depth);
            for (auto& o : c.offsets) o = r.Pod<std::int64_t>();
            out.push_back(std::move(c));
        }
        if (r.remaining() != 0) throw std::runtime_error("trailing bytes");
        chains = std::move(out);
        if (info != nullptr) *info = std::move(meta);
    } catch (const std::exception& e) {
        error = std::string("malformed chain file: ") + e.what();
        return false;
    }
    return true;
}

}  // namespace mpl
