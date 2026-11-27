// =============================================================================
// cli/cli_common.cpp
// =============================================================================
#include "cli/cli_common.h"

#include <tlhelp32.h>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <iostream>
#include <stdexcept>

namespace mpl::cli {
namespace {

std::string WideToUtf8(const wchar_t* w) {
    const int n = ::WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return {};
    std::string s(static_cast<std::size_t>(n - 1), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr);
    return s;
}

bool EqualsIgnoreCase(std::string_view a, std::string_view b) {
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) {
               return std::tolower(static_cast<unsigned char>(x)) == std::tolower(static_cast<unsigned char>(y));
           });
}

std::string ImageNameOf(std::uint32_t pid) {
    HANDLE h = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (h == nullptr) return {};
    wchar_t buf[MAX_PATH]{};
    DWORD n = MAX_PATH;
    std::string name;
    if (::QueryFullProcessImageNameW(h, 0, buf, &n) != FALSE) {
        name = WideToUtf8(std::filesystem::path(buf).filename().c_str());
    }
    ::CloseHandle(h);
    return name;
}

}  // namespace

Args::Args(int argc, char** argv, int first) {
    for (int i = first; i < argc; ++i) {
        std::string key = argv[i];
        if (key.rfind("--", 0) != 0) throw std::invalid_argument("unexpected argument '" + key + "'");
        key.erase(0, 2);
        std::string value;
        if (i + 1 < argc && std::string_view(argv[i + 1]).rfind("--", 0) != 0) value = argv[++i];
        values_[key].push_back(std::move(value));
    }
}

bool Args::Has(std::string_view key) const { return values_.find(key) != values_.end(); }

std::optional<std::string> Args::Get(std::string_view key) const {
    const auto it = values_.find(key);
    if (it == values_.end() || it->second.empty()) return std::nullopt;
    return it->second.back();
}

std::vector<std::string> Args::GetAll(std::string_view key) const {
    const auto it = values_.find(key);
    return it == values_.end() ? std::vector<std::string>{} : it->second;
}

std::string Args::GetOr(std::string_view key, std::string_view fallback) const {
    const auto v = Get(key);
    return v && !v->empty() ? *v : std::string(fallback);
}

std::optional<std::int64_t> Args::GetInt(std::string_view key) const {
    const auto v = Get(key);
    if (!v) return std::nullopt;
    const auto x = ParseInt64(*v);
    if (!x) throw std::invalid_argument(std::format("--{}: '{}' is not an integer", key, *v));
    return static_cast<std::int64_t>(*x);
}

std::optional<std::uint64_t> Args::GetHex(std::string_view key) const {
    const auto v = Get(key);
    if (!v) return std::nullopt;
    const auto x = ParseInt64(*v, true);
    if (!x) throw std::invalid_argument(std::format("--{}: '{}' is not a hexadecimal address", key, *v));
    return *x;
}

std::optional<double> Args::GetDouble(std::string_view key) const {
    const auto v = Get(key);
    if (!v) return std::nullopt;
    double d = 0.0;
    const auto [p, ec] = std::from_chars(v->data(), v->data() + v->size(), d);
    if (ec != std::errc{} || p != v->data() + v->size()) {
        throw std::invalid_argument(std::format("--{}: '{}' is not a number", key, *v));
    }
    return d;
}

std::vector<std::string> Args::Unknown(const std::vector<std::string_view>& known) const {
    std::vector<std::string> out;
    for (const auto& [k, v] : values_) {
        if (std::find(known.begin(), known.end(), k) == known.end()) out.push_back(k);
    }
    return out;
}

std::optional<std::uint64_t> ParseInt64(std::string_view s, bool hex_default) {
    int base = hex_default ? 16 : 10;
    if (s.size() > 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        s.remove_prefix(2);
        base = 16;
    }
    if (s.empty()) return std::nullopt;
    std::uint64_t v = 0;
    const auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), v, base);
    if (ec != std::errc{} || p != s.data() + s.size()) return std::nullopt;
    return v;
}

std::optional<ProcessTarget> ResolveProcess(const Args& args, std::string& error) {
    if (const auto pid = args.GetInt("pid")) {
        ProcessTarget t;
        t.pid = static_cast<std::uint32_t>(*pid);
        t.image_name = ImageNameOf(t.pid);
        if (t.image_name.empty()) {
            error = std::format("cannot open process {} (not running, or access denied — try an elevated prompt)", t.pid);
            return std::nullopt;
        }
        return t;
    }
    const auto name = args.Get("process");
    if (!name) {
        error = "specify the target with --process <name.exe> or --pid <pid>";
        return std::nullopt;
    }
    HANDLE snap = ::CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) {
        error = "CreateToolhelp32Snapshot failed";
        return std::nullopt;
    }
    std::vector<std::uint32_t> matches;
    PROCESSENTRY32W pe{};
    pe.dwSize = static_cast<DWORD>(sizeof(pe));
    for (BOOL ok = ::Process32FirstW(snap, &pe); ok != FALSE; ok = ::Process32NextW(snap, &pe)) {
        if (EqualsIgnoreCase(WideToUtf8(pe.szExeFile), *name)) matches.push_back(pe.th32ProcessID);
    }
    ::CloseHandle(snap);
    if (matches.empty()) {
        error = std::format("no running process named '{}'", *name);
        return std::nullopt;
    }
    if (matches.size() > 1) {
        std::cerr << std::format("warning: {} processes named '{}' (pids:", matches.size(), *name);
        for (const auto p : matches) std::cerr << ' ' << p;
        std::cerr << std::format("); using {} — pass --pid to choose\n", matches.front());
    }
    return ProcessTarget{matches.front(), *name};
}

MemorySnapshot CaptureSnapshot(std::uint32_t pid, unsigned threads, bool verbose) {
    SnapshotConfig cfg;
    cfg.thread_count = threads;
    MemorySnapshot snap;
    std::string err;
    if (!MemorySnapshot::Capture(pid, cfg, snap, err)) throw std::runtime_error(err);
    if (verbose) {
        const SnapshotStats& s = snap.stats();
        std::cout << std::format("  snapshot: {} regions, {} in {:.1f} ms ({} threads, {:.0f} MiB/s)\n", s.region_count,
                                 HumanBytes(s.bytes_total), s.total_ms, s.threads, s.read_throughput_mib_s());
    }
    return snap;
}

std::string HumanBytes(std::uint64_t bytes) {
    const double b = static_cast<double>(bytes);
    if (b >= 1024.0 * 1024.0 * 1024.0) return std::format("{:.2f} GiB", b / (1024.0 * 1024.0 * 1024.0));
    if (b >= 1024.0 * 1024.0) return std::format("{:.1f} MiB", b / (1024.0 * 1024.0));
    return std::format("{:.1f} KiB", b / 1024.0);
}

}  // namespace mpl::cli
