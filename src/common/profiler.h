// =============================================================================
// common/profiler.h
//   性能 / 内存探针（header-only）
//     - Stopwatch / ScopedTimer : std::chrono::steady_clock 高精度计时
//     - QueryProcessMemory      : GetProcessMemoryInfo 读取工作集 / 私有提交
//     - PeakMemorySampler       : 后台线程周期采样，得到 "某一阶段内" 的峰值
//                                 （PeakPagefileUsage 是进程生命周期峰值，无法按阶段重置，
//                                  因此消融实验按阶段统计必须采样）
//     - MeasurePhase            : 计时 + 峰值内存一次完成
// =============================================================================
#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <stop_token>
#include <thread>
#include <utility>

namespace mpl::prof {

using Clock = std::chrono::steady_clock;

inline constexpr double kBytesPerMiB = 1024.0 * 1024.0;

[[nodiscard]] constexpr double ToMiB(std::size_t bytes) noexcept {
    return static_cast<double>(bytes) / kBytesPerMiB;
}

// ---------------------------------------------------------------------------
// 计时
// ---------------------------------------------------------------------------
class Stopwatch {
public:
    Stopwatch() noexcept : start_(Clock::now()) {}

    void Restart() noexcept { start_ = Clock::now(); }

    [[nodiscard]] double ElapsedMs() const noexcept {
        return std::chrono::duration<double, std::milli>(Clock::now() - start_).count();
    }

private:
    Clock::time_point start_;
};

// 作用域计时：析构时把耗时累加到 accumulate_ms（可重复累加同一阶段）
class ScopedTimer {
public:
    explicit ScopedTimer(double& accumulate_ms) noexcept : out_(&accumulate_ms) {}
    ~ScopedTimer() { *out_ += sw_.ElapsedMs(); }

    ScopedTimer(const ScopedTimer&) = delete;
    ScopedTimer& operator=(const ScopedTimer&) = delete;

private:
    double* out_;
    Stopwatch sw_;
};

// ---------------------------------------------------------------------------
// 进程内存计数
// ---------------------------------------------------------------------------
struct ProcessMemoryCounters {
    std::size_t working_set_bytes = 0;       // 当前工作集
    std::size_t peak_working_set_bytes = 0;  // 生命周期峰值工作集
    std::size_t private_bytes = 0;           // 当前私有提交（PrivateUsage）
    std::size_t peak_private_bytes = 0;      // 生命周期峰值私有提交（PeakPagefileUsage）
    bool valid = false;
};

[[nodiscard]] inline ProcessMemoryCounters QueryProcessMemory(HANDLE process = ::GetCurrentProcess()) noexcept {
    ProcessMemoryCounters r{};
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    pmc.cb = static_cast<DWORD>(sizeof(pmc));
    if (::GetProcessMemoryInfo(process, reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc),
                               static_cast<DWORD>(sizeof(pmc))) != FALSE) {
        r.working_set_bytes = pmc.WorkingSetSize;
        r.peak_working_set_bytes = pmc.PeakWorkingSetSize;
        r.private_bytes = pmc.PrivateUsage;
        r.peak_private_bytes = pmc.PeakPagefileUsage;
        r.valid = true;
    }
    return r;
}

// ---------------------------------------------------------------------------
// 阶段峰值采样器
//   Start() 记录基线并启动后台采样线程；Stop() 停止并做最后一次采样。
//   默认 2ms 采样一次，对长阶段误差可忽略；短于采样周期的瞬时尖峰可能漏采，
//   因此 Stop() 时同时参考生命周期峰值（若阶段内刷新了生命周期峰值则以其为准）。
// ---------------------------------------------------------------------------
class PeakMemorySampler {
public:
    explicit PeakMemorySampler(std::chrono::milliseconds interval = std::chrono::milliseconds(2)) noexcept
        : interval_(interval) {}

    ~PeakMemorySampler() { Stop(); }

    PeakMemorySampler(const PeakMemorySampler&) = delete;
    PeakMemorySampler& operator=(const PeakMemorySampler&) = delete;

    void Start() {
        Stop();
        const ProcessMemoryCounters base = QueryProcessMemory();
        baseline_private_ = base.private_bytes;
        baseline_lifetime_peak_ = base.peak_private_bytes;
        peak_private_.store(base.private_bytes, std::memory_order_relaxed);
        peak_working_set_.store(base.working_set_bytes, std::memory_order_relaxed);

        worker_ = std::jthread([this](std::stop_token st) {
            std::unique_lock lock(mutex_);
            while (!st.stop_requested()) {
                Sample();
                cv_.wait_for(lock, st, interval_, [] { return false; });
            }
        });
    }

    void Stop() {
        if (!worker_.joinable()) return;
        worker_.request_stop();
        worker_.join();
        Sample();
        // 若阶段内刷新了进程生命周期峰值，则该值一定属于本阶段，比采样值更精确
        const ProcessMemoryCounters now = QueryProcessMemory();
        if (now.peak_private_bytes > baseline_lifetime_peak_) {
            UpdateMax(peak_private_, now.peak_private_bytes);
        }
    }

    [[nodiscard]] std::size_t baseline_private_bytes() const noexcept { return baseline_private_; }
    [[nodiscard]] std::size_t peak_private_bytes() const noexcept {
        return peak_private_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::size_t peak_working_set_bytes() const noexcept {
        return peak_working_set_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] double PeakPrivateMiB() const noexcept { return ToMiB(peak_private_bytes()); }
    [[nodiscard]] double PeakDeltaMiB() const noexcept {
        const std::size_t peak = peak_private_bytes();
        return peak > baseline_private_ ? ToMiB(peak - baseline_private_) : 0.0;
    }

private:
    static void UpdateMax(std::atomic<std::size_t>& slot, std::size_t value) noexcept {
        std::size_t cur = slot.load(std::memory_order_relaxed);
        while (value > cur && !slot.compare_exchange_weak(cur, value, std::memory_order_relaxed)) {
        }
    }

    void Sample() noexcept {
        const ProcessMemoryCounters c = QueryProcessMemory();
        if (!c.valid) return;
        UpdateMax(peak_private_, c.private_bytes);
        UpdateMax(peak_working_set_, c.working_set_bytes);
    }

    std::chrono::milliseconds interval_;
    std::size_t baseline_private_ = 0;
    std::size_t baseline_lifetime_peak_ = 0;
    std::atomic<std::size_t> peak_private_{0};
    std::atomic<std::size_t> peak_working_set_{0};
    std::mutex mutex_;
    std::condition_variable_any cv_;
    std::jthread worker_;
};

// ---------------------------------------------------------------------------
// MeasurePhase：对一个可调用对象同时计时与采样峰值内存
//   auto m = mpl::prof::MeasurePhase([&] { graph.Build(regions); });
//   metrics.graph_build_ms = m.elapsed_ms;
// ---------------------------------------------------------------------------
struct PhaseMeasurement {
    double elapsed_ms = 0.0;
    double peak_private_mib = 0.0;      // 阶段内私有提交峰值（绝对值）
    double peak_delta_mib = 0.0;        // 相对阶段开始时的增量
    double peak_working_set_mib = 0.0;
};

template <class Fn>
PhaseMeasurement MeasurePhase(Fn&& fn) {
    PeakMemorySampler sampler;
    sampler.Start();
    const Stopwatch sw;
    std::forward<Fn>(fn)();
    PhaseMeasurement m;
    m.elapsed_ms = sw.ElapsedMs();
    sampler.Stop();
    m.peak_private_mib = sampler.PeakPrivateMiB();
    m.peak_delta_mib = sampler.PeakDeltaMiB();
    m.peak_working_set_mib = ToMiB(sampler.peak_working_set_bytes());
    return m;
}

}  // namespace mpl::prof
