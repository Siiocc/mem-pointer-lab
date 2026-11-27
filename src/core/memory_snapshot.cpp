// =============================================================================
// core/memory_snapshot.cpp
// =============================================================================
#include "core/memory_snapshot.h"

#include "common/profiler.h"  // windows.h + psapi.h + 计时

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstddef>
#include <format>
#include <thread>
#include <utility>

namespace mpl {
namespace {

constexpr std::size_t kPageSize = 0x1000;

class ScopedHandle {
public:
    explicit ScopedHandle(HANDLE h) noexcept : h_(h) {}
    ~ScopedHandle() {
        if (valid()) ::CloseHandle(h_);
    }
    ScopedHandle(const ScopedHandle&) = delete;
    ScopedHandle& operator=(const ScopedHandle&) = delete;

    [[nodiscard]] HANDLE get() const noexcept { return h_; }
    [[nodiscard]] bool valid() const noexcept { return h_ != nullptr && h_ != INVALID_HANDLE_VALUE; }

private:
    HANDLE h_;
};

std::string WideToUtf8(const wchar_t* w, std::size_t len) {
    if (len == 0) return {};
    const int n = ::WideCharToMultiByte(CP_UTF8, 0, w, static_cast<int>(len), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string s(static_cast<std::size_t>(n), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, w, static_cast<int>(len), s.data(), n, nullptr, nullptr);
    return s;
}

std::string Win32ErrorText(DWORD code) {
    char* buf = nullptr;
    const DWORD n = ::FormatMessageA(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
                                         FORMAT_MESSAGE_IGNORE_INSERTS,
                                     nullptr, code, 0, reinterpret_cast<LPSTR>(&buf), 0, nullptr);
    std::string msg = n != 0 && buf != nullptr ? std::string(buf, n) : std::string("unknown error");
    if (buf != nullptr) ::LocalFree(buf);
    while (!msg.empty() && (msg.back() == '\n' || msg.back() == '\r' || msg.back() == ' ')) msg.pop_back();
    return std::format("Win32 error {} ({})", code, msg);
}

constexpr DWORD kWritableProtect = PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
constexpr DWORD kReadableProtect = kWritableProtect | PAGE_READONLY | PAGE_EXECUTE_READ;

bool AcceptRegion(const MEMORY_BASIC_INFORMATION& m, const SnapshotConfig& cfg) noexcept {
    if (m.State != MEM_COMMIT) return false;
    if (m.Protect == 0 || (m.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0) return false;

    const DWORD base_protect = m.Protect & 0xFFu;  // 去掉 NOCACHE / WRITECOMBINE 等修饰位
    const DWORD mask = cfg.filter == RegionFilter::kWritableOnly ? kWritableProtect : kReadableProtect;
    if ((base_protect & mask) == 0) return false;

    switch (m.Type) {
        case MEM_PRIVATE: if (!cfg.include_private) return false; break;
        case MEM_IMAGE:   if (!cfg.include_image) return false; break;
        case MEM_MAPPED:  if (!cfg.include_mapped) return false; break;
        default:          return false;
    }
    if (cfg.max_region_size != 0 && m.RegionSize > cfg.max_region_size) return false;
    return true;
}

unsigned ResolveThreads(unsigned requested) noexcept {
    if (requested == 0) requested = std::thread::hardware_concurrency();
    return std::max(1u, requested);
}

// 简单工作窃取：线程从原子计数器领取下一个任务下标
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
    // jthread 析构自动 join
}

struct Chunk {
    std::size_t region = 0;
    std::size_t offset = 0;
    std::size_t length = 0;
};

// 读取一个块；整块失败时逐页回退，返回读取失败的字节数（这些字节保持为 0）
std::uint64_t ReadChunk(HANDLE process, std::uintptr_t addr, std::uint8_t* dst, std::size_t len, bool& fell_back) {
    SIZE_T got = 0;
    if (::ReadProcessMemory(process, reinterpret_cast<LPCVOID>(addr), dst, len, &got) != FALSE && got == len) {
        fell_back = false;
        return 0;
    }
    fell_back = true;
    std::uint64_t lost = 0;
    for (std::size_t off = 0; off < len; off += kPageSize) {
        const std::size_t n = std::min(kPageSize, len - off);
        SIZE_T page_got = 0;
        if (::ReadProcessMemory(process, reinterpret_cast<LPCVOID>(addr + off), dst + off, n, &page_got) == FALSE ||
            page_got != n) {
            std::memset(dst + off, 0, n);
            lost += n;
        }
    }
    return lost;
}

void ParseSections(HANDLE process, ModuleInfo& mod) {
    std::vector<std::uint8_t> hdr(kPageSize);
    SIZE_T got = 0;
    if (::ReadProcessMemory(process, reinterpret_cast<LPCVOID>(mod.base), hdr.data(), hdr.size(), &got) == FALSE ||
        got < sizeof(IMAGE_DOS_HEADER)) {
        return;
    }
    IMAGE_DOS_HEADER dos{};
    std::memcpy(&dos, hdr.data(), sizeof(dos));
    if (dos.e_magic != IMAGE_DOS_SIGNATURE || dos.e_lfanew <= 0) return;

    const auto nt_off = static_cast<std::size_t>(dos.e_lfanew);
    if (nt_off + sizeof(IMAGE_NT_HEADERS64) > got) return;
    IMAGE_NT_HEADERS64 nt{};
    std::memcpy(&nt, hdr.data() + nt_off, sizeof(nt));
    if (nt.Signature != IMAGE_NT_SIGNATURE || nt.OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) return;

    const std::size_t sec_off =
        nt_off + offsetof(IMAGE_NT_HEADERS64, OptionalHeader) + nt.FileHeader.SizeOfOptionalHeader;
    const std::size_t sec_count = nt.FileHeader.NumberOfSections;
    const std::size_t need = sec_off + sec_count * sizeof(IMAGE_SECTION_HEADER);
    if (need > got) {
        if (need > 0x10000) return;  // 异常头部，拒绝解析
        hdr.resize(need);
        if (::ReadProcessMemory(process, reinterpret_cast<LPCVOID>(mod.base), hdr.data(), need, &got) == FALSE ||
            got < need) {
            return;
        }
    }

    mod.sections.reserve(sec_count);
    for (std::size_t i = 0; i < sec_count; ++i) {
        IMAGE_SECTION_HEADER s{};
        std::memcpy(&s, hdr.data() + sec_off + i * sizeof(IMAGE_SECTION_HEADER), sizeof(s));
        const char* raw = reinterpret_cast<const char*>(s.Name);
        ModuleSection sec;
        sec.name.assign(raw, ::strnlen(raw, IMAGE_SIZEOF_SHORT_NAME));
        const std::size_t vsize = s.Misc.VirtualSize != 0 ? s.Misc.VirtualSize : s.SizeOfRawData;
        sec.begin = mod.base + s.VirtualAddress;
        sec.end = sec.begin + vsize;
        sec.characteristics = s.Characteristics;
        mod.sections.push_back(std::move(sec));
    }
    mod.pe_parsed = true;
}

bool CollectModules(HANDLE process, std::vector<ModuleInfo>& modules, std::string& error) {
    std::vector<HMODULE> handles(512);
    for (;;) {
        DWORD needed = 0;
        const auto bytes = static_cast<DWORD>(handles.size() * sizeof(HMODULE));
        if (::EnumProcessModulesEx(process, handles.data(), bytes, &needed, LIST_MODULES_ALL) == FALSE) {
            error = "EnumProcessModulesEx failed: " + Win32ErrorText(::GetLastError());
            return false;
        }
        const std::size_t count = needed / sizeof(HMODULE);
        if (count <= handles.size()) {
            handles.resize(count);
            break;
        }
        handles.resize(count + 32);  // 模块在两次调用之间增加
    }

    modules.reserve(handles.size());
    for (const HMODULE hm : handles) {
        MODULEINFO mi{};
        if (::GetModuleInformation(process, hm, &mi, static_cast<DWORD>(sizeof(mi))) == FALSE) continue;

        ModuleInfo info;
        info.base = reinterpret_cast<std::uintptr_t>(mi.lpBaseOfDll);
        info.size = mi.SizeOfImage;

        wchar_t buf[MAX_PATH]{};
        DWORD n = ::GetModuleBaseNameW(process, hm, buf, MAX_PATH);
        info.name = WideToUtf8(buf, n);
        n = ::GetModuleFileNameExW(process, hm, buf, MAX_PATH);
        info.path = WideToUtf8(buf, n);

        ParseSections(process, info);
        modules.push_back(std::move(info));
    }
    std::sort(modules.begin(), modules.end(),
              [](const ModuleInfo& a, const ModuleInfo& b) { return a.base < b.base; });
    return true;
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

}  // namespace

// ---------------------------------------------------------------------------
// ModuleSection
// ---------------------------------------------------------------------------
bool ModuleSection::readable() const noexcept { return (characteristics & IMAGE_SCN_MEM_READ) != 0; }
bool ModuleSection::writable() const noexcept { return (characteristics & IMAGE_SCN_MEM_WRITE) != 0; }
bool ModuleSection::executable() const noexcept { return (characteristics & IMAGE_SCN_MEM_EXECUTE) != 0; }

// ---------------------------------------------------------------------------
// MemorySnapshot::Capture
// ---------------------------------------------------------------------------
bool MemorySnapshot::Capture(std::uint32_t pid, const SnapshotConfig& config, MemorySnapshot& out,
                             std::string& error) {
    const prof::Stopwatch total;
    MemorySnapshot snap;
    snap.pid_ = pid;
    snap.config_ = config;
    snap.stats_.threads = ResolveThreads(config.thread_count);

    ScopedHandle process(::OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, pid));
    if (!process.valid()) {
        error = std::format("OpenProcess(pid={}) failed: {}", pid, Win32ErrorText(::GetLastError()));
        return false;
    }

    // ---- 1) VirtualQueryEx 枚举 ---------------------------------------------
    {
        const prof::Stopwatch sw;
        SYSTEM_INFO si{};
        ::GetSystemInfo(&si);
        auto addr = reinterpret_cast<std::uintptr_t>(si.lpMinimumApplicationAddress);
        const auto max_addr = reinterpret_cast<std::uintptr_t>(si.lpMaximumApplicationAddress);

        while (addr < max_addr) {
            MEMORY_BASIC_INFORMATION mbi{};
            if (::VirtualQueryEx(process.get(), reinterpret_cast<LPCVOID>(addr), &mbi, sizeof(mbi)) == 0) break;
            ++snap.stats_.regions_seen;
            const auto base = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress);
            if (AcceptRegion(mbi, config)) {
                MemoryRegion r;
                r.base_addr = base;
                r.size = mbi.RegionSize;
                r.protect = mbi.Protect;
                r.type = mbi.Type;
                snap.regions_.push_back(std::move(r));
            }
            const std::uintptr_t next = base + mbi.RegionSize;
            if (next <= addr) break;  // 防御：避免回绕死循环
            addr = next;
        }
        std::sort(snap.regions_.begin(), snap.regions_.end(),
                  [](const MemoryRegion& a, const MemoryRegion& b) { return a.base_addr < b.base_addr; });
        snap.stats_.enumerate_ms = sw.ElapsedMs();
    }
    snap.stats_.region_count = snap.regions_.size();

    // ---- 2) 模块与 PE 节表 ---------------------------------------------------
    if (config.collect_modules) {
        const prof::Stopwatch sw;
        std::string mod_error;
        if (!CollectModules(process.get(), snap.modules_, mod_error)) {
            error = mod_error;
            return false;
        }
        for (std::size_t mi = 0; mi < snap.modules_.size(); ++mi) {
            for (const ModuleSection& s : snap.modules_[mi].sections) {
                if (s.readable() && s.writable() && !s.executable() && s.end > s.begin) {
                    snap.static_ranges_.push_back(StaticRange{s.begin, s.end, mi, s.name});
                }
            }
        }
        std::sort(snap.static_ranges_.begin(), snap.static_ranges_.end(),
                  [](const StaticRange& a, const StaticRange& b) { return a.begin < b.begin; });
        snap.stats_.modules_ms = sw.ElapsedMs();
    }

    // ---- 3) 切块 + 并行分配 + 并发读取 -------------------------------------
    const std::size_t chunk_size = std::max<std::size_t>(kPageSize, config.chunk_size / kPageSize * kPageSize);
    std::vector<Chunk> chunks;
    for (std::size_t ri = 0; ri < snap.regions_.size(); ++ri) {
        const std::size_t size = snap.regions_[ri].size;
        snap.stats_.bytes_total += size;
        for (std::size_t off = 0; off < size; off += chunk_size) {
            chunks.push_back(Chunk{ri, off, std::min(chunk_size, size - off)});
        }
    }
    snap.stats_.chunk_count = chunks.size();

    const unsigned threads = snap.stats_.threads;
    {
        const prof::Stopwatch sw;
        ParallelFor(threads, snap.regions_.size(), [&](std::size_t i) {
            MemoryRegion& r = snap.regions_[i];
            r.data.resize(r.size);  // 页面首次触碰由各线程分摊
        });
        snap.stats_.alloc_ms = sw.ElapsedMs();
    }

    std::vector<std::uint64_t> lost(chunks.size(), 0);
    std::atomic<std::size_t> fallback_chunks{0};
    {
        const prof::Stopwatch sw;
        ParallelFor(threads, chunks.size(), [&](std::size_t ci) {
            const Chunk& c = chunks[ci];
            MemoryRegion& r = snap.regions_[c.region];
            bool fell_back = false;
            lost[ci] = ReadChunk(process.get(), r.base_addr + c.offset, r.data.data() + c.offset, c.length, fell_back);
            if (fell_back) fallback_chunks.fetch_add(1, std::memory_order_relaxed);
        });
        snap.stats_.read_ms = sw.ElapsedMs();
    }

    for (std::size_t ci = 0; ci < chunks.size(); ++ci) {
        snap.regions_[chunks[ci].region].unreadable_bytes += lost[ci];
        snap.stats_.bytes_unreadable += lost[ci];
    }
    snap.stats_.failed_chunks = fallback_chunks.load();
    snap.stats_.total_ms = total.ElapsedMs();

    out = std::move(snap);
    return true;
}

// ---------------------------------------------------------------------------
// 查询
// ---------------------------------------------------------------------------
const MemoryRegion* MemorySnapshot::FindRegion(std::uintptr_t addr) const noexcept {
    auto it = std::upper_bound(regions_.begin(), regions_.end(), addr,
                               [](std::uintptr_t a, const MemoryRegion& r) { return a < r.base_addr; });
    if (it == regions_.begin()) return nullptr;
    --it;
    return it->Contains(addr) ? &*it : nullptr;
}

std::size_t MemorySnapshot::RegionIndexAtOrAfter(std::uintptr_t addr) const noexcept {
    const auto it = std::upper_bound(regions_.begin(), regions_.end(), addr,
                                     [](std::uintptr_t a, const MemoryRegion& r) { return a < r.end_addr(); });
    return static_cast<std::size_t>(it - regions_.begin());
}

const ModuleInfo* MemorySnapshot::FindModule(std::uintptr_t addr) const noexcept {
    auto it = std::upper_bound(modules_.begin(), modules_.end(), addr,
                               [](std::uintptr_t a, const ModuleInfo& m) { return a < m.base; });
    if (it == modules_.begin()) return nullptr;
    --it;
    return it->Contains(addr) ? &*it : nullptr;
}

const ModuleInfo* MemorySnapshot::FindModuleByName(std::string_view name) const noexcept {
    for (const ModuleInfo& m : modules_) {
        if (EqualsIgnoreCase(m.name, name)) return &m;
    }
    return nullptr;
}

const StaticRange* MemorySnapshot::FindStaticRange(std::uintptr_t addr) const noexcept {
    auto it = std::upper_bound(static_ranges_.begin(), static_ranges_.end(), addr,
                               [](std::uintptr_t a, const StaticRange& r) { return a < r.begin; });
    if (it == static_ranges_.begin()) return nullptr;
    --it;
    return it->Contains(addr) ? &*it : nullptr;
}

// ---------------------------------------------------------------------------
// 文本辅助
// ---------------------------------------------------------------------------
std::string ProtectToString(std::uint32_t protect) {
    const std::uint32_t p = protect & 0xFFu;
    std::string s = "---";
    if ((p & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE |
              PAGE_EXECUTE_WRITECOPY)) != 0) {
        s[0] = 'r';
    }
    if ((p & (PAGE_READWRITE | PAGE_EXECUTE_READWRITE)) != 0) s[1] = 'w';
    if ((p & (PAGE_WRITECOPY | PAGE_EXECUTE_WRITECOPY)) != 0) s[1] = 'c';
    if ((p & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) != 0) s[2] = 'x';
    if ((protect & PAGE_GUARD) != 0) s += "+guard";
    return s;
}

std::string_view MemTypeToString(std::uint32_t type) noexcept {
    switch (type) {
        case MEM_PRIVATE: return "private";
        case MEM_IMAGE:   return "image";
        case MEM_MAPPED:  return "mapped";
        default:          return "?";
    }
}

}  // namespace mpl
