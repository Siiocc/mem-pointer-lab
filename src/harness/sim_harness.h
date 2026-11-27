// =============================================================================
// harness/sim_harness.h —— 靶场驱动与实验公共设施（测试程序与 CLI bench 共用）
//   Checker（断言计数）/ TargetProcess（管道驱动子进程）/ ground_truth.json 解析 / Median
// =============================================================================
#pragma once

#include "common/profiler.h"  // windows.h
#include "common/types.h"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

namespace mpl::harness {

// -----------------------------------------------------------------------------
// 断言计数
// -----------------------------------------------------------------------------
class Checker {
public:
    bool Check(bool ok, std::string_view what) {
        std::cout << (ok ? "  [PASS] " : "  [FAIL] ") << what << '\n';
        (ok ? passed_ : failed_) += 1;
        return ok;
    }
    [[nodiscard]] int passed() const noexcept { return passed_; }
    [[nodiscard]] int failed() const noexcept { return failed_; }

private:
    int passed_ = 0;
    int failed_ = 0;
};

// -----------------------------------------------------------------------------
// 子进程：stdin / stdout 双向匿名管道 + 后台读线程按行缓存
// -----------------------------------------------------------------------------
class TargetProcess {
public:
    TargetProcess() = default;
    ~TargetProcess() { Close(); }
    TargetProcess(const TargetProcess&) = delete;
    TargetProcess& operator=(const TargetProcess&) = delete;

    bool Launch(const std::filesystem::path& exe, const std::wstring& args, std::string& error) {
        SECURITY_ATTRIBUTES sa{};
        sa.nLength = static_cast<DWORD>(sizeof(sa));
        sa.bInheritHandle = TRUE;

        HANDLE in_r = nullptr, in_w = nullptr, out_r = nullptr, out_w = nullptr;
        if (::CreatePipe(&in_r, &in_w, &sa, 0) == FALSE) {
            error = "CreatePipe(stdin) failed";
            return false;
        }
        if (::CreatePipe(&out_r, &out_w, &sa, 0) == FALSE) {
            ::CloseHandle(in_r);
            ::CloseHandle(in_w);
            error = "CreatePipe(stdout) failed";
            return false;
        }
        // 父进程端不可被继承，否则子进程退出后管道不会关闭
        ::SetHandleInformation(in_w, HANDLE_FLAG_INHERIT, 0);
        ::SetHandleInformation(out_r, HANDLE_FLAG_INHERIT, 0);

        STARTUPINFOW si{};
        si.cb = static_cast<DWORD>(sizeof(si));
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdInput = in_r;
        si.hStdOutput = out_w;
        si.hStdError = out_w;

        PROCESS_INFORMATION pi{};
        std::wstring cmd = L"\"" + exe.wstring() + L"\" " + args;
        const BOOL ok = ::CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr,
                                         nullptr, &si, &pi);
        ::CloseHandle(in_r);
        ::CloseHandle(out_w);
        if (ok == FALSE) {
            ::CloseHandle(in_w);
            ::CloseHandle(out_r);
            error = std::format("CreateProcessW failed (error {})", ::GetLastError());
            return false;
        }
        ::CloseHandle(pi.hThread);
        process_ = pi.hProcess;
        pid_ = pi.dwProcessId;
        stdin_w_ = in_w;
        stdout_r_ = out_r;
        reader_ = std::thread([this] { ReaderLoop(); });
        return true;
    }

    bool Send(std::string_view line) {
        if (stdin_w_ == nullptr) return false;
        std::string data(line);
        data += '\n';
        DWORD written = 0;
        return ::WriteFile(stdin_w_, data.data(), static_cast<DWORD>(data.size()), &written, nullptr) != FALSE &&
               written == data.size();
    }

    // 等待（自上次匹配之后的）第一行满足 pred 的输出
    std::optional<std::string> WaitFor(const std::function<bool(const std::string&)>& pred,
                                       std::chrono::milliseconds timeout) {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        std::unique_lock lock(mutex_);
        for (;;) {
            for (; cursor_ < lines_.size(); ++cursor_) {
                if (pred(lines_[cursor_])) return lines_[cursor_++];
            }
            if (eof_) return std::nullopt;
            if (cv_.wait_until(lock, deadline) == std::cv_status::timeout && cursor_ >= lines_.size()) {
                return std::nullopt;
            }
        }
    }

    std::optional<std::string> WaitContains(std::string_view needle, std::chrono::milliseconds timeout) {
        return WaitFor([needle](const std::string& l) { return l.find(needle) != std::string::npos; }, timeout);
    }

    void Close() {
        if (process_ != nullptr) {
            Send("quit");
            if (stdin_w_ != nullptr) {
                ::CloseHandle(stdin_w_);  // EOF 也会让靶场退出
                stdin_w_ = nullptr;
            }
            if (::WaitForSingleObject(process_, 5000) != WAIT_OBJECT_0) ::TerminateProcess(process_, 1);
            ::CloseHandle(process_);
            process_ = nullptr;
        }
        if (reader_.joinable()) reader_.join();
        if (stdout_r_ != nullptr) {
            ::CloseHandle(stdout_r_);
            stdout_r_ = nullptr;
        }
    }

    [[nodiscard]] DWORD pid() const noexcept { return pid_; }

private:
    void ReaderLoop() {
        char buf[4096];
        DWORD n = 0;
        while (::ReadFile(stdout_r_, buf, static_cast<DWORD>(sizeof(buf)), &n, nullptr) != FALSE && n > 0) {
            std::lock_guard lock(mutex_);
            partial_.append(buf, n);
            std::size_t pos = 0;
            while ((pos = partial_.find('\n')) != std::string::npos) {
                std::string line = partial_.substr(0, pos);
                if (!line.empty() && line.back() == '\r') line.pop_back();
                lines_.push_back(std::move(line));
                partial_.erase(0, pos + 1);
            }
            cv_.notify_all();
        }
        std::lock_guard lock(mutex_);
        if (!partial_.empty()) lines_.push_back(partial_);
        eof_ = true;
        cv_.notify_all();
    }

    HANDLE process_ = nullptr;
    HANDLE stdin_w_ = nullptr;
    HANDLE stdout_r_ = nullptr;
    DWORD pid_ = 0;
    std::thread reader_;
    std::mutex mutex_;
    std::condition_variable cv_;
    std::vector<std::string> lines_;
    std::size_t cursor_ = 0;
    std::string partial_;
    bool eof_ = false;
};

// -----------------------------------------------------------------------------
// ground_truth.json 最小解析（只取测试需要的字段，格式由 target_sim 固定生成）
// -----------------------------------------------------------------------------
std::optional<std::string> JsonField(const std::string& j, std::string_view section, std::string_view key) {
    std::size_t pos = 0;
    if (!section.empty()) {
        pos = j.find(std::format("\"{}\"", section));
        if (pos == std::string::npos) return std::nullopt;
    }
    pos = j.find(std::format("\"{}\"", key), pos);
    if (pos == std::string::npos) return std::nullopt;
    pos = j.find(':', pos);
    if (pos == std::string::npos) return std::nullopt;
    ++pos;
    while (pos < j.size() && j[pos] == ' ') ++pos;
    if (pos < j.size() && j[pos] == '"') {
        std::string out;
        for (std::size_t i = pos + 1; i < j.size(); ++i) {
            if (j[i] == '\\' && i + 1 < j.size()) {
                out += j[++i];  // target_sim 只会输出 \" 与 \\ 两种转义
            } else if (j[i] == '"') {
                return out;
            } else {
                out += j[i];
            }
        }
        return std::nullopt;
    }
    const std::size_t end = j.find_first_of(",}\n", pos);
    return j.substr(pos, end - pos);
}

std::optional<std::uint64_t> ParseU64(std::string_view s) {
    int base = 10;
    if (s.size() > 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        s.remove_prefix(2);
        base = 16;
    }
    std::uint64_t v = 0;
    const auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), v, base);
    if (ec != std::errc{} || p != s.data() + s.size()) return std::nullopt;
    return v;
}

// "key": [1, 2, 3] 形式的整数数组
std::optional<std::vector<std::int64_t>> JsonIntArray(const std::string& j, std::string_view section,
                                                      std::string_view key) {
    std::size_t pos = j.find(std::format("\"{}\"", section));
    if (pos == std::string::npos) return std::nullopt;
    pos = j.find(std::format("\"{}\"", key), pos);
    if (pos == std::string::npos) return std::nullopt;
    pos = j.find('[', pos);
    const std::size_t end = j.find(']', pos);
    if (pos == std::string::npos || end == std::string::npos) return std::nullopt;
    std::vector<std::int64_t> out;
    std::size_t i = pos + 1;
    while (i < end) {
        while (i < end && (j[i] == ' ' || j[i] == ',')) ++i;
        if (i >= end) break;
        std::int64_t v = 0;
        const auto [ptr, ec] = std::from_chars(j.data() + i, j.data() + end, v);
        if (ec != std::errc{}) return std::nullopt;
        out.push_back(v);
        i = static_cast<std::size_t>(ptr - j.data());
    }
    return out;
}

struct GroundTruth {
    std::uintptr_t target = 0;
    std::uint32_t stored_value = 0;
    std::uintptr_t root = 0;
    std::string module;
    std::string root_section;
    std::string chain_text;
    mpl::PointerChain chain;  // module + module_offset + offsets
};

std::optional<GroundTruth> LoadGroundTruth(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return std::nullopt;
    const std::string j((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    GroundTruth gt;
    const auto target = JsonField(j, "target", "address");
    const auto stored = JsonField(j, "target", "stored_value");
    const auto root = JsonField(j, "process", "root_address");
    const auto module = JsonField(j, "process", "module");
    const auto section = JsonField(j, "process", "root_section");
    const auto chain = JsonField(j, "chain", "text");
    if (!target || !stored || !root || !module || !section || !chain) return std::nullopt;
    const auto t = ParseU64(*target);
    const auto s = ParseU64(*stored);
    const auto r = ParseU64(*root);
    if (!t || !s || !r) return std::nullopt;
    gt.target = *t;
    gt.stored_value = static_cast<std::uint32_t>(*s);
    gt.root = *r;
    gt.module = *module;
    gt.root_section = *section;
    gt.chain_text = *chain;
    const auto chain_module = JsonField(j, "chain", "module");
    const auto module_offset = JsonField(j, "chain", "module_offset");
    const auto offsets = JsonIntArray(j, "chain", "offsets");
    if (!chain_module || !module_offset || !offsets) return std::nullopt;
    const auto mo = ParseU64(*module_offset);
    if (!mo) return std::nullopt;
    gt.chain.module_name = *chain_module;
    gt.chain.module_offset = static_cast<std::uintptr_t>(*mo);
    gt.chain.offsets = *offsets;
    return gt;
}

template <class T>
T Median(std::vector<T> v) {
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
}

}  // namespace mpl::harness
