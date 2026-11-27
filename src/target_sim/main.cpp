// =============================================================================
// target_sim/main.cpp —— 自研可量化 ECS 模拟靶场
//
// 模拟现代 3D 引擎的典型对象层次：
//
//   [module .data]  g_game_instance  (静态根指针)
//        │
//        ▼
//   GameInstance → World → Scene → EntityPool → EntityArray → Entity
//        → ComponentTree → HealthComponent{ flags, HP(混淆), MaxHP, X, Y, Z, key0, key1 }
//
//   --depth D (3~8) 取上述 8 层中的最后 D 层；链偏移个数 == D，
//   即 [[module+off0]+off1]...+off(D-1) == &HP。
//
// 可控变量（全部由 --seed 决定，结构可复现；堆地址受 ASLR/分配器影响每次不同）：
//   - 每层对象尺寸、真实指针槽位、属性记录位置
//   - --noise N：每个链上对象额外放置 N 个干扰指针（指向干扰对象或形成替代路径）
//   - 干扰对象图（Decoy）之间互相引用，并以小概率回指真实链，模拟真实引擎的引用网
//   - 子对象 → 父对象的 Owner 回指（制造环，检验求解器的访问去重）
//   - 静态区干扰指针数组 g_static_noise（扩大正向搜索的起点集合）
//   - 同值干扰记录（--value-decoys）：首次数值扫描时与真实值同值，修改后应被差分剔除
//
// 运行后：控制台打印 Ground Truth，并写出 ground_truth.json；随后进入交互循环。
// =============================================================================
#include "common/types.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace {

using mpl::FormatAddress;
using mpl::FormatOffset;
using mpl::ObfuscationMode;

constexpr std::size_t kStaticNoiseSlots = 128;
constexpr std::size_t kSlotBytes = 8;

// 属性记录布局（HealthComponent 内，起点 8 字节对齐；HP 故意位于 +4，即 4 字节对齐）
constexpr std::size_t kAttrBytes = 32;
constexpr std::size_t kAttrSlots = kAttrBytes / kSlotBytes;
constexpr std::size_t kFieldFlags = 0x00;
constexpr std::size_t kFieldHp = 0x04;     // uint32，混淆后的 HP
constexpr std::size_t kFieldMaxHp = 0x08;  // int32，明文
constexpr std::size_t kFieldPosX = 0x0C;   // float
constexpr std::size_t kFieldPosY = 0x10;   // float
constexpr std::size_t kFieldPosZ = 0x14;   // float
constexpr std::size_t kFieldKey0 = 0x18;   // xor key / affine a
constexpr std::size_t kFieldKey1 = 0x1C;   // affine b

}  // namespace

// -----------------------------------------------------------------------------
// 模块静态区（.data/.bss）。volatile 阻止编译器把它们折叠进寄存器或常量传播。
// g_game_instance 就是 Ground Truth 链的 "module + offset"。
// -----------------------------------------------------------------------------
std::uint64_t* volatile g_game_instance = nullptr;
std::uint64_t* volatile g_static_noise[kStaticNoiseSlots] = {};

namespace {

// 伪 "类型描述符/虚表"：每个堆对象槽位 0 指向这里（模拟 vptr，指向模块只读区）
struct TypeDescriptor {
    const char* name;
    std::uint32_t type_id;
    std::uint32_t flags;
};

const TypeDescriptor kTypeDescriptors[] = {
    {"UGameInstance", 0x1001, 1}, {"UWorld", 0x1002, 1},        {"ULevel", 0x1003, 1},
    {"FEntityPool", 0x1004, 2},   {"TEntityArray", 0x1005, 2},  {"AEntity", 0x1006, 1},
    {"FComponentTree", 0x1007, 2}, {"UHealthComponent", 0x1008, 1}, {"UObject", 0x1000, 0},
};
constexpr std::size_t kTypeDescriptorCount = std::size(kTypeDescriptors);

struct LayerSpec {
    std::string_view name;
    std::size_t min_bytes;
    std::size_t max_bytes;
};

// 8 个语义层；尺寸上限 0x800，因此每层偏移 < 0x800，求解器默认 max_offset=0x1000 可覆盖
constexpr std::array<LayerSpec, 8> kLayers{{
    {"GameInstance", 0x180, 0x400},
    {"World", 0x200, 0x600},
    {"Scene", 0x100, 0x400},
    {"EntityPool", 0x080, 0x200},
    {"EntityArray", 0x400, 0x800},
    {"Entity", 0x100, 0x380},
    {"ComponentTree", 0x080, 0x200},
    {"HealthComponent", 0x080, 0x180},
}};

constexpr int kMinDepth = 3;
constexpr int kMaxDepth = static_cast<int>(kLayers.size());

// -----------------------------------------------------------------------------
// 可复现随机数：xoshiro256** + SplitMix64 播种
// （不依赖 std::uniform_*_distribution 的实现定义行为，跨编译器结果一致）
// -----------------------------------------------------------------------------
class Rng {
public:
    explicit Rng(std::uint64_t seed) noexcept {
        std::uint64_t x = seed;
        for (std::uint64_t& s : state_) s = SplitMix64(x);
    }

    std::uint64_t Next() noexcept {
        const std::uint64_t result = Rotl(state_[1] * 5, 7) * 9;
        const std::uint64_t t = state_[1] << 17;
        state_[2] ^= state_[0];
        state_[3] ^= state_[1];
        state_[1] ^= state_[2];
        state_[0] ^= state_[3];
        state_[2] ^= t;
        state_[3] = Rotl(state_[3], 45);
        return result;
    }

    // [0, n)，无偏
    std::uint64_t Below(std::uint64_t n) noexcept {
        if (n <= 1) return 0;
        const std::uint64_t threshold = (std::uint64_t{0} - n) % n;
        for (;;) {
            const std::uint64_t r = Next();
            if (r >= threshold) return r % n;
        }
    }

    // [lo, hi]
    std::uint64_t Range(std::uint64_t lo, std::uint64_t hi) noexcept {
        if (hi <= lo) return lo;
        return lo + Below(hi - lo + 1);
    }

    double Unit() noexcept { return static_cast<double>(Next() >> 11) * 0x1.0p-53; }
    bool Chance(double p) noexcept { return Unit() < p; }
    float Float(float lo, float hi) noexcept {
        return lo + (hi - lo) * static_cast<float>(Unit());
    }

private:
    static std::uint64_t Rotl(std::uint64_t x, int k) noexcept { return (x << k) | (x >> (64 - k)); }
    static std::uint64_t SplitMix64(std::uint64_t& x) noexcept {
        std::uint64_t z = (x += 0x9E3779B97F4A7C15ull);
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        return z ^ (z >> 31);
    }

    std::uint64_t state_[4]{};
};

std::uint64_t SessionSeed(std::uint64_t seed, std::uint64_t session) noexcept {
    return seed ^ (session * 0x9E3779B97F4A7C15ull) ^ 0x5E55'10E5'0000'0001ull;
}

// -----------------------------------------------------------------------------
// 数值混淆编解码（32 位模运算）
// -----------------------------------------------------------------------------
std::uint32_t InverseOdd32(std::uint32_t a) noexcept {
    // Newton 迭代求 a^{-1} mod 2^32：初值 x=a 对奇数 a 已精确到低 3 位，每轮位数翻倍
    std::uint32_t x = a;
    for (int i = 0; i < 5; ++i) x *= 2u - a * x;
    return x;
}

struct Codec {
    ObfuscationMode mode = ObfuscationMode::kNone;
    std::uint32_t key0 = 0;  // xor: key；affine: a（奇数）
    std::uint32_t key1 = 0;  // affine: b

    [[nodiscard]] std::uint32_t Encode(std::int32_t v) const noexcept {
        const auto u = static_cast<std::uint32_t>(v);
        switch (mode) {
            case ObfuscationMode::kNone:   return u;
            case ObfuscationMode::kXor:    return u ^ key0;
            case ObfuscationMode::kAffine: return key0 * u + key1;
        }
        return u;
    }

    [[nodiscard]] std::int32_t Decode(std::uint32_t s) const noexcept {
        std::uint32_t u = s;
        switch (mode) {
            case ObfuscationMode::kNone:   u = s; break;
            case ObfuscationMode::kXor:    u = s ^ key0; break;
            case ObfuscationMode::kAffine: u = InverseOdd32(key0) * (s - key1); break;
        }
        return static_cast<std::int32_t>(u);
    }
};

// -----------------------------------------------------------------------------
// 进程 / 模块信息
// -----------------------------------------------------------------------------
struct ModuleInfo {
    std::string name = "target_sim.exe";
    std::uintptr_t base = 0;
    std::size_t image_size = 0;
};

ModuleInfo QueryMainModule() {
    ModuleInfo info;
    const HMODULE h = ::GetModuleHandleW(nullptr);
    info.base = reinterpret_cast<std::uintptr_t>(h);

    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(info.base);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(info.base + static_cast<std::uintptr_t>(dos->e_lfanew));
    info.image_size = nt->OptionalHeader.SizeOfImage;

    wchar_t buf[MAX_PATH]{};
    const DWORD n = ::GetModuleFileNameW(nullptr, buf, MAX_PATH);
    if (n > 0 && n < MAX_PATH) {
        try {
            info.name = std::filesystem::path(std::wstring(buf, n)).filename().string();
        } catch (const std::exception&) {
            // 非 ASCII 文件名无法转换时保留默认名
        }
    }
    return info;
}

std::string SectionNameOf(std::uintptr_t module_base, std::uintptr_t addr) {
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(module_base);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(module_base + static_cast<std::uintptr_t>(dos->e_lfanew));
    const IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
        const std::uintptr_t begin = module_base + sec[i].VirtualAddress;
        const std::uintptr_t size = std::max<std::uintptr_t>(sec[i].Misc.VirtualSize, sec[i].SizeOfRawData);
        if (addr >= begin && addr < begin + size) {
            const char* raw = reinterpret_cast<const char*>(sec[i].Name);
            return std::string(raw, ::strnlen(raw, IMAGE_SIZEOF_SHORT_NAME));
        }
    }
    return "?";
}

// -----------------------------------------------------------------------------
// JSON 辅助
// -----------------------------------------------------------------------------
std::string JsonEscape(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 2);
    for (const char ch : s) {
        switch (ch) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (static_cast<unsigned char>(ch) < 0x20) {
                    out += std::format("\\u{:04x}", static_cast<unsigned>(static_cast<unsigned char>(ch)));
                } else {
                    out += ch;
                }
        }
    }
    return out;
}

std::string Quote(std::string_view s) { return "\"" + JsonEscape(s) + "\""; }

// -----------------------------------------------------------------------------
// 命令行
// -----------------------------------------------------------------------------
struct SimOptions {
    int depth = 5;
    int noise = 16;
    std::uint64_t seed = 20251127;
    ObfuscationMode obfuscation = ObfuscationMode::kNone;
    std::int32_t initial_value = 100;
    int value_decoys = 32;
    int ballast_mb = 0;
    int soup_mb = 0;
    int stale = 0;
    std::uint64_t session = 0;
    std::filesystem::path gt_path = "ground_truth.json";
};

template <class T>
std::optional<T> ParseInteger(std::string_view s) {
    int base = 10;
    if (s.size() > 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        s.remove_prefix(2);
        base = 16;
    }
    if (s.empty()) return std::nullopt;
    T value{};
    const char* first = s.data();
    const char* last = s.data() + s.size();
    const auto [ptr, ec] = std::from_chars(first, last, value, base);
    if (ec != std::errc{} || ptr != last) return std::nullopt;
    return value;
}

std::optional<float> ParseFloat(std::string_view s) {
    if (s.empty()) return std::nullopt;
    float value = 0.0f;
    const char* last = s.data() + s.size();
    const auto [ptr, ec] = std::from_chars(s.data(), last, value);
    if (ec != std::errc{} || ptr != last) return std::nullopt;
    return value;
}

void PrintUsage(std::ostream& os) {
    os << "Usage: target_sim [options]\n"
          "  --depth <3..8>                 true pointer-chain depth (number of offsets), default 5\n"
          "  --noise <N>                    decoy pointers per heap object on the chain, default 16\n"
          "  --seed <S>                     RNG seed (decimal or 0x hex), default 20251127\n"
          "  --obfuscation <none|xor|affine> target value encoding, default none\n"
          "  --value <V>                    initial plain HP (int32), default 100\n"
          "  --value-decoys <K>             decoy records holding the same stored value, default 32\n"
          "  --ballast-mb <M>               extra non-pointer heap (asset-like) for snapshot scale tests, default 0\n"
          "  --soup-mb <M>                  pointer-dense heap (~25% pointers) not linked to statics, default 0\n"
          "  --stale <K>                    stale objects (freed/transient memory) pointing at live objects but\n"
          "                                 unreachable from statics: dead-end branches for backward search, default 0\n"
          "  --session <S>                  session seed: re-randomizes decoys/heap layout, keeps the true chain\n"
          "  --out <path>                   ground-truth JSON path, default ground_truth.json\n"
          "  --help                         show this help\n";
}

// 返回 nullopt 时 exit_code 有效
std::optional<SimOptions> ParseArgs(int argc, char** argv, int& exit_code) {
    SimOptions opt;
    exit_code = 0;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        auto need_value = [&](std::string_view& out) -> bool {
            if (i + 1 >= argc) {
                std::cerr << "error: " << arg << " requires a value\n";
                return false;
            }
            out = argv[++i];
            return true;
        };
        auto fail = [&](std::string_view what, std::string_view v) {
            std::cerr << "error: invalid value '" << v << "' for " << what << "\n";
            exit_code = 2;
            return std::nullopt;
        };

        std::string_view v;
        if (arg == "--help" || arg == "-h") {
            PrintUsage(std::cout);
            return std::nullopt;
        } else if (arg == "--depth") {
            if (!need_value(v)) { exit_code = 2; return std::nullopt; }
            const auto d = ParseInteger<int>(v);
            if (!d || *d < kMinDepth || *d > kMaxDepth) return fail(arg, v);
            opt.depth = *d;
        } else if (arg == "--noise") {
            if (!need_value(v)) { exit_code = 2; return std::nullopt; }
            const auto n = ParseInteger<int>(v);
            if (!n || *n < 0 || *n > 100000) return fail(arg, v);
            opt.noise = *n;
        } else if (arg == "--seed") {
            if (!need_value(v)) { exit_code = 2; return std::nullopt; }
            const auto s = ParseInteger<std::uint64_t>(v);
            if (!s) return fail(arg, v);
            opt.seed = *s;
        } else if (arg == "--obfuscation") {
            if (!need_value(v)) { exit_code = 2; return std::nullopt; }
            const auto m = mpl::ParseObfuscationMode(v);
            if (!m) return fail(arg, v);
            opt.obfuscation = *m;
        } else if (arg == "--value") {
            if (!need_value(v)) { exit_code = 2; return std::nullopt; }
            const auto x = ParseInteger<std::int32_t>(v);
            if (!x) return fail(arg, v);
            opt.initial_value = *x;
        } else if (arg == "--value-decoys") {
            if (!need_value(v)) { exit_code = 2; return std::nullopt; }
            const auto k = ParseInteger<int>(v);
            if (!k || *k < 0 || *k > 100000) return fail(arg, v);
            opt.value_decoys = *k;
        } else if (arg == "--stale") {
            if (!need_value(v)) { exit_code = 2; return std::nullopt; }
            const auto k = ParseInteger<int>(v);
            if (!k || *k < 0 || *k > 1000000) return fail(arg, v);
            opt.stale = *k;
        } else if (arg == "--soup-mb") {
            if (!need_value(v)) { exit_code = 2; return std::nullopt; }
            const auto m = ParseInteger<int>(v);
            if (!m || *m < 0 || *m > 16384) return fail(arg, v);
            opt.soup_mb = *m;
        } else if (arg == "--session") {
            if (!need_value(v)) { exit_code = 2; return std::nullopt; }
            const auto x = ParseInteger<std::uint64_t>(v);
            if (!x) return fail(arg, v);
            opt.session = *x;
        } else if (arg == "--ballast-mb") {
            if (!need_value(v)) { exit_code = 2; return std::nullopt; }
            const auto m = ParseInteger<int>(v);
            if (!m || *m < 0 || *m > 16384) return fail(arg, v);
            opt.ballast_mb = *m;
        } else if (arg == "--out") {
            if (!need_value(v)) { exit_code = 2; return std::nullopt; }
            opt.gt_path = std::filesystem::path(std::string(v));
        } else {
            std::cerr << "error: unknown option '" << arg << "'\n";
            PrintUsage(std::cerr);
            exit_code = 2;
            return std::nullopt;
        }
    }
    return opt;
}

// -----------------------------------------------------------------------------
// 线性 Arena 分配器（模拟游戏引擎常用的 frame/level arena）
//   - 以 16 MiB 为单位 VirtualAlloc（基址受 ASLR 随机化）
//   - 块内顺序分配，每个对象前留 16 字节 "头部"，对象 16 字节对齐
//   - 不经过 CRT 堆：避开 Windows LFH 的分配顺序随机化，
//     使对象间相对布局只由 --seed / --session 决定，候选链规模跨运行可复现
// -----------------------------------------------------------------------------
class Arena {
public:
    Arena() = default;
    Arena(const Arena&) = delete;
    Arena& operator=(const Arena&) = delete;
    ~Arena() {
        for (std::size_t i = 0; i < chunk_count_; ++i) ::VirtualFree(chunks_[i], 0, MEM_RELEASE);
    }

    std::uint64_t* Allocate(std::size_t words) {
        const std::size_t bytes = (kHeaderBytes + words * sizeof(std::uint64_t) + 15) & ~std::size_t{15};
        if (chunk_count_ == 0 || used_ + bytes > chunk_size_) {
            if (chunk_count_ == chunks_.size()) throw std::bad_alloc();
            chunk_size_ = std::max(kChunkBytes, bytes);
            void* c = ::VirtualAlloc(nullptr, chunk_size_, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
            if (c == nullptr) throw std::bad_alloc();
            chunks_[chunk_count_++] = c;
            used_ = 0;
        }
        auto* p = static_cast<std::byte*>(chunks_[chunk_count_ - 1]) + used_ + kHeaderBytes;
        used_ += bytes;
        return reinterpret_cast<std::uint64_t*>(p);  // VirtualAlloc 内存已清零
    }

    [[nodiscard]] std::size_t chunk_count() const noexcept { return chunk_count_; }

private:
    static constexpr std::size_t kChunkBytes = std::size_t{16} << 20;
    static constexpr std::size_t kHeaderBytes = 16;
    // 固定数组而非 std::vector：若块基址表位于 CRT 堆，它会成为 Arena 首个对象的 "前驱"，
    // 经由 LFH 随机化的堆邻接关系把不可复现的路径引入候选链集合
    std::array<void*, 1024> chunks_{};
    std::size_t chunk_count_ = 0;
    std::size_t chunk_size_ = 0;
    std::size_t used_ = 0;
};

template <class T>
class ArenaAllocator {
public:
    using value_type = T;
    explicit ArenaAllocator(Arena* arena) noexcept : arena_(arena) {}
    template <class U>
    ArenaAllocator(const ArenaAllocator<U>& other) noexcept : arena_(other.arena()) {}

    T* allocate(std::size_t n) {
        return reinterpret_cast<T*>(arena_->Allocate((n * sizeof(T) + sizeof(std::uint64_t) - 1) / sizeof(std::uint64_t)));
    }
    void deallocate(T*, std::size_t) noexcept {}  // Arena 整体释放
    [[nodiscard]] Arena* arena() const noexcept { return arena_; }

    template <class U>
    friend bool operator==(const ArenaAllocator& a, const ArenaAllocator<U>& b) noexcept {
        return a.arena_ == b.arena();
    }

private:
    Arena* arena_;
};

// -----------------------------------------------------------------------------
// 堆对象与逻辑指针图
//   结构先以 "逻辑链接（holder 槽位 → target 对象 + 内部偏移）" 描述，
//   再由 Materialize() 写成真实地址。这样 relocate（重分配真实链对象）后
//   只需重新物化即可保持全部引用一致。
// -----------------------------------------------------------------------------
struct Block {
    std::uint64_t* mem = nullptr;    // 指向 Arena 内存（不拥有）
    std::size_t slots = 0;
    int layer = -1;                  // >= 0：真实链层号；-1：干扰对象
    std::string_view kind;
    std::vector<std::uint8_t> used;  // 每个 8 字节槽位是否已占用

    [[nodiscard]] std::uintptr_t base() const noexcept { return reinterpret_cast<std::uintptr_t>(mem); }
    [[nodiscard]] std::size_t bytes() const noexcept { return slots * kSlotBytes; }
    [[nodiscard]] std::byte* raw() noexcept { return reinterpret_cast<std::byte*>(mem); }
    [[nodiscard]] const std::byte* raw() const noexcept { return reinterpret_cast<const std::byte*>(mem); }
};

enum class HolderKind : std::uint8_t { kRoot, kStaticNoise, kBlock };

struct Link {
    HolderKind holder_kind = HolderKind::kBlock;
    std::size_t holder = 0;     // kStaticNoise: 数组下标；kBlock: 对象编号
    std::size_t slot = 0;       // kBlock: 槽位下标
    std::size_t target = 0;     // 目标对象编号
    std::uint32_t interior = 0; // 指向目标对象内部的字节偏移
};

template <class T>
void StoreField(Block& b, std::size_t byte_off, T value) noexcept {
    std::memcpy(b.raw() + byte_off, &value, sizeof(T));
}

template <class T>
T LoadField(const Block& b, std::size_t byte_off) noexcept {
    T value{};
    std::memcpy(&value, b.raw() + byte_off, sizeof(T));
    return value;
}

// -----------------------------------------------------------------------------
// 靶场
// -----------------------------------------------------------------------------
class TargetSim {
public:
    explicit TargetSim(SimOptions opt)
        : opt_(std::move(opt)), rng_(opt_.seed), srng_(SessionSeed(opt_.seed, opt_.session)) {}

    void Build();
    void Relocate();
    [[nodiscard]] bool SelfCheck() const;

    void SetValue(std::int32_t v);
    [[nodiscard]] std::int32_t GetValue() const { return codec_.Decode(GetStored()); }
    [[nodiscard]] std::uint32_t GetStored() const { return LoadField<std::uint32_t>(FinalBlock(), attr_off_ + kFieldHp); }
    void SetPosition(float x, float y, float z);
    [[nodiscard]] std::array<float, 3> GetPosition() const;

    [[nodiscard]] mpl::PointerChain GroundTruthChain() const;
    [[nodiscard]] std::uintptr_t TargetAddress() const { return FinalBlock().base() + attr_off_ + kFieldHp; }
    [[nodiscard]] std::uintptr_t RootAddress() const { return reinterpret_cast<std::uintptr_t>(&g_game_instance); }

    bool ExportGroundTruth(std::string& error) const;
    void PrintSummary(std::ostream& os) const;
    void PrintState(std::ostream& os) const;

    [[nodiscard]] const SimOptions& options() const noexcept { return opt_; }
    [[nodiscard]] std::uint64_t generation() const noexcept { return generation_; }

private:
    std::size_t AddBlock(std::size_t slots, int layer, std::string_view kind, Arena* arena = nullptr);
    std::optional<std::size_t> TakeFreeSlot(std::size_t block_id, Rng& rng);
    void Reserve(std::size_t block_id, std::size_t first_slot, std::size_t count);
    void AddLink(HolderKind kind, std::size_t holder, std::size_t slot, std::size_t target, std::uint32_t interior);
    std::uint32_t RandomInterior(std::size_t target_block);
    void FillJunk(Block& b);
    void WriteAttributeRecord(Block& b, std::size_t off, std::int32_t hp, bool randomize_pos);
    void Materialize();
    void AllocateBallast();
    void AllocateFillers();
    void AllocateSoup();

    [[nodiscard]] const Block& FinalBlock() const { return blocks_[chain_.back()]; }
    [[nodiscard]] Block& FinalBlock() { return blocks_[chain_.back()]; }

    SimOptions opt_;
    Rng rng_;   // 结构流：链对象尺寸 / 真实指针槽位 / 属性位置（只由 --seed 决定 → Ground Truth 偏移）
    Rng srng_;  // 会话流：干扰对象 / 噪声指针 / 堆扰动 / 填充数据（--seed 与 --session 共同决定）
    Codec codec_;
    ModuleInfo module_;

    Arena arena_;        // 所有图对象（链 / 干扰 / 堆扰动 / 对象登记表）的分配来源
    Arena stale_arena_;  // 陈旧对象区：与存活对象分处不同地址段
    std::size_t stale_links_ = 0;
    // 对象登记表本身也放进 Arena（预先 reserve，不会扩容），其中的对象指针因此具有确定的相对位置
    std::vector<Block, ArenaAllocator<Block>> blocks_{ArenaAllocator<Block>(&arena_)};
    std::vector<Link> links_;
    std::vector<std::size_t> chain_;            // 真实链对象编号（按层）
    std::vector<std::size_t> decoys_;           // 所有干扰对象编号
    std::vector<std::pair<std::size_t, std::size_t>> value_decoys_;  // (对象, 属性记录偏移)
    std::vector<std::int64_t> offsets_;         // Ground Truth 偏移
    std::vector<std::size_t> placed_noise_;     // 每层实际放置的干扰指针数
    std::size_t attr_off_ = 0;
    std::size_t backpointers_ = 0;
    std::size_t alternate_links_ = 0;
    std::uint64_t generation_ = 0;
    std::vector<std::unique_ptr<std::uint64_t[]>> ballast_;  // 资源型大堆（纯数据，无指针）
    std::vector<std::unique_ptr<std::uint64_t[]>> soup_;     // 指针汤：模拟大规模对象引用网（不连接静态区）
    std::size_t soup_pointers_ = 0;
};

std::size_t TargetSim::AddBlock(std::size_t slots, int layer, std::string_view kind, Arena* arena) {
    Block b;
    b.slots = slots;
    b.layer = layer;
    b.kind = kind;
    b.mem = (arena != nullptr ? *arena : arena_).Allocate(slots);  // 已清零
    b.used.assign(slots, 0);

    // 槽位 0：伪 vptr，指向模块只读区的类型描述符
    const std::size_t desc = layer >= 0 ? static_cast<std::size_t>(layer + (kMaxDepth - opt_.depth))
                                        : static_cast<std::size_t>(srng_.Below(kTypeDescriptorCount));
    b.mem[0] = reinterpret_cast<std::uint64_t>(&kTypeDescriptors[std::min(desc, kTypeDescriptorCount - 1)]);
    b.used[0] = 1;

    blocks_.push_back(std::move(b));
    return blocks_.size() - 1;
}

std::optional<std::size_t> TargetSim::TakeFreeSlot(std::size_t block_id, Rng& rng) {
    Block& b = blocks_[block_id];
    // 先随机探测若干次，失败再线性扫描（结果仍由 RNG 唯一决定，保持可复现）
    for (int probe = 0; probe < 8; ++probe) {
        const auto s = static_cast<std::size_t>(rng.Below(b.slots));
        if (b.used[s] == 0) {
            b.used[s] = 1;
            return s;
        }
    }
    const auto start = static_cast<std::size_t>(rng.Below(b.slots));
    for (std::size_t k = 0; k < b.slots; ++k) {
        const std::size_t s = (start + k) % b.slots;
        if (b.used[s] == 0) {
            b.used[s] = 1;
            return s;
        }
    }
    return std::nullopt;
}

void TargetSim::Reserve(std::size_t block_id, std::size_t first_slot, std::size_t count) {
    Block& b = blocks_[block_id];
    for (std::size_t s = first_slot; s < first_slot + count && s < b.slots; ++s) b.used[s] = 1;
}

void TargetSim::AddLink(HolderKind kind, std::size_t holder, std::size_t slot, std::size_t target,
                        std::uint32_t interior) {
    links_.push_back(Link{kind, holder, slot, target, interior});
}

std::uint32_t TargetSim::RandomInterior(std::size_t target_block) {
    // 干扰指针指向对象内部（≤ 0x200），制造区间查询中的大量 "近邻" 候选
    const std::size_t span = std::min<std::size_t>(blocks_[target_block].slots, 64);
    if (srng_.Chance(0.25)) {
        // 非对齐内部指针：模拟 char* / 字节流游标，是对齐剪枝要剔除的对象
        return static_cast<std::uint32_t>(srng_.Below(span * kSlotBytes));
    }
    return static_cast<std::uint32_t>(srng_.Below(span) * kSlotBytes);
}

void TargetSim::FillJunk(Block& b) {
    // 非指针数据：0 / 小整数 / 打包 float / 高位标志字。均不落在用户态规范地址区间，
    // 因此不会意外成为 "伪指针"，干扰全部来自显式构造的指针，实验可控。
    for (std::size_t s = 0; s < b.slots; ++s) {
        if (b.used[s] != 0) continue;
        std::uint64_t v = 0;
        switch (srng_.Below(4)) {
            case 0: v = 0; break;
            case 1: v = srng_.Below(4096); break;
            case 2: {
                const float pair[2] = {srng_.Float(1.0f, 1000.0f), srng_.Float(1.0f, 1000.0f)};
                std::memcpy(&v, pair, sizeof(v));
                break;
            }
            default: v = 0xFFFF'FFFF'0000'0000ull | srng_.Below(0x10000); break;
        }
        b.mem[s] = v;
    }
}

void TargetSim::WriteAttributeRecord(Block& b, std::size_t off, std::int32_t hp, bool randomize_pos) {
    StoreField<std::uint32_t>(b, off + kFieldFlags, 0x1u);
    StoreField<std::uint32_t>(b, off + kFieldHp, codec_.Encode(hp));
    StoreField<std::int32_t>(b, off + kFieldMaxHp, std::max(hp, 1) * 2);
    const float x = randomize_pos ? srng_.Float(-5000.0f, 5000.0f) : 0.0f;
    const float y = randomize_pos ? srng_.Float(-5000.0f, 5000.0f) : 0.0f;
    const float z = randomize_pos ? srng_.Float(0.0f, 500.0f) : 0.0f;
    StoreField<float>(b, off + kFieldPosX, x);
    StoreField<float>(b, off + kFieldPosY, y);
    StoreField<float>(b, off + kFieldPosZ, z);
    StoreField<std::uint32_t>(b, off + kFieldKey0, codec_.key0);
    StoreField<std::uint32_t>(b, off + kFieldKey1, codec_.key1);
}

void TargetSim::Build() {
    module_ = QueryMainModule();
    blocks_.reserve(static_cast<std::size_t>(opt_.depth) * static_cast<std::size_t>(std::max(opt_.noise, 1) + 1) +
                    static_cast<std::size_t>(opt_.value_decoys) + static_cast<std::size_t>(opt_.stale));

    const auto depth = static_cast<std::size_t>(opt_.depth);
    const auto noise = static_cast<std::size_t>(opt_.noise);
    const std::size_t first_layer = kLayers.size() - depth;

    // ---- 1) 混淆参数 ---------------------------------------------------------
    // 使用独立随机流：保证同一 --seed 下，仅切换 --obfuscation 时内存结构完全不变（控制变量）
    Rng codec_rng(opt_.seed ^ 0xC0DEC0DE'5EED5EEDull);
    codec_.mode = opt_.obfuscation;
    if (codec_.mode == ObfuscationMode::kXor) {
        codec_.key0 = static_cast<std::uint32_t>(codec_rng.Range(1, 0xFFFF'FFFFull));
    } else if (codec_.mode == ObfuscationMode::kAffine) {
        codec_.key0 = static_cast<std::uint32_t>(codec_rng.Next()) | 1u;  // a 必须为奇数（模 2^32 可逆）
        if (codec_.key0 == 1u) codec_.key0 = 0x9E37'79B1u;
        codec_.key1 = static_cast<std::uint32_t>(codec_rng.Next());
    }

    // ---- 2) 真实链对象 -------------------------------------------------------
    for (std::size_t l = 0; l < depth; ++l) {
        const LayerSpec& spec = kLayers[first_layer + l];
        const auto slots = static_cast<std::size_t>(
            rng_.Range(spec.min_bytes / kSlotBytes, spec.max_bytes / kSlotBytes));
        AllocateFillers();  // 会话相关的堆扰动：改变真实链对象之间的相对布局
        chain_.push_back(AddBlock(slots, static_cast<int>(l), spec.name));
    }

    // 末层属性记录（32 字节，8 对齐起点；HP 位于 +4）
    {
        const std::size_t fin = chain_.back();
        const std::size_t attr_slot = static_cast<std::size_t>(
            rng_.Range(1, blocks_[fin].slots - kAttrSlots - 1));
        Reserve(fin, attr_slot, kAttrSlots);
        attr_off_ = attr_slot * kSlotBytes;
    }

    // Ground Truth 链：静态根 → chain_[0] → ... → chain_[D-1] + HP
    offsets_.assign(depth, 0);
    AddLink(HolderKind::kRoot, 0, 0, chain_[0], 0);
    for (std::size_t l = 0; l + 1 < depth; ++l) {
        const std::size_t slot = *TakeFreeSlot(chain_[l], rng_);  // 结构流；新对象槽位充足，必然成功
        AddLink(HolderKind::kBlock, chain_[l], slot, chain_[l + 1], 0);
        offsets_[l] = static_cast<std::int64_t>(slot * kSlotBytes);
    }
    offsets_[depth - 1] = static_cast<std::int64_t>(attr_off_ + kFieldHp);

    // Owner 回指（子 → 父），在图中制造环
    for (std::size_t l = 1; l < depth; ++l) {
        if (!srng_.Chance(0.5)) continue;
        if (const auto slot = TakeFreeSlot(chain_[l], srng_)) {
            AddLink(HolderKind::kBlock, chain_[l], *slot, chain_[l - 1], 0);
            ++backpointers_;
        }
    }

    // ---- 3) 干扰对象 ---------------------------------------------------------
    const std::size_t decoy_count = std::max<std::size_t>(noise, 1) * depth;
    for (std::size_t i = 0; i < decoy_count; ++i) {
        const auto slots = static_cast<std::size_t>(srng_.Range(0x40 / kSlotBytes, 0x400 / kSlotBytes));
        decoys_.push_back(AddBlock(slots, -1, "Decoy"));
    }
    // 同值干扰记录：与真实目标存储值相同，但交互修改时不跟随变化
    for (int i = 0; i < opt_.value_decoys; ++i) {
        const auto slots = static_cast<std::size_t>(srng_.Range(0x40 / kSlotBytes, 0x100 / kSlotBytes));
        const std::size_t id = AddBlock(slots, -1, "ValueDecoy");
        const auto attr_slot = static_cast<std::size_t>(srng_.Range(1, slots - kAttrSlots - 1));
        Reserve(id, attr_slot, kAttrSlots);
        value_decoys_.emplace_back(id, attr_slot * kSlotBytes);
        decoys_.push_back(id);
    }

    // ---- 4) 链上对象的干扰指针 -----------------------------------------------
    placed_noise_.assign(depth, 0);
    for (std::size_t l = 0; l < depth; ++l) {
        for (std::size_t n = 0; n < noise; ++n) {
            const auto slot = TakeFreeSlot(chain_[l], srng_);
            if (!slot) break;  // 对象已满（小对象 + 大 noise）
            if (l + 1 < depth && srng_.Chance(0.08)) {
                // 替代路径：另一个字段也引用下一层对象（缓存引用 / 弱引用）
                AddLink(HolderKind::kBlock, chain_[l], *slot, chain_[l + 1], 0);
                ++alternate_links_;
            } else {
                const std::size_t d = decoys_[srng_.Below(decoys_.size())];
                AddLink(HolderKind::kBlock, chain_[l], *slot, d, RandomInterior(d));
            }
            ++placed_noise_[l];
        }
    }

    // ---- 5) 干扰对象之间的引用网 ---------------------------------------------
    for (const std::size_t d : decoys_) {
        const std::size_t want = srng_.Range(1, std::max<std::size_t>(1, noise / 2));
        for (std::size_t k = 0; k < want; ++k) {
            const auto slot = TakeFreeSlot(d, srng_);
            if (!slot) break;
            if (srng_.Chance(0.03)) {
                // 小概率回指真实链中的某层：产生额外的合法候选路径
                const std::size_t target = chain_[srng_.Below(depth)];
                AddLink(HolderKind::kBlock, d, *slot, target, 0);
            } else {
                const std::size_t t = decoys_[srng_.Below(decoys_.size())];
                AddLink(HolderKind::kBlock, d, *slot, t, RandomInterior(t));
            }
        }
    }

    // ---- 6) 静态区干扰指针 ---------------------------------------------------
    for (std::size_t i = 0; i < kStaticNoiseSlots; ++i) {
        const double r = srng_.Unit();
        if (r < 0.02) {
            AddLink(HolderKind::kStaticNoise, i, 0, chain_[0], 0);  // 另一个静态别名
        } else if (r < 0.65) {
            const std::size_t d = decoys_[srng_.Below(decoys_.size())];
            AddLink(HolderKind::kStaticNoise, i, 0, d, RandomInterior(d));
        }
    }

    // ---- 6b) 陈旧对象区 -----------------------------------------------------
    // 模拟已释放但未清零的内存 / 短生命周期对象：其中 30% 的槽位仍是指针，
    // 一半互相引用，一半指向存活对象（链对象与干扰对象）。没有任何静态根可达的对象指向它们，
    // 因此反向回溯一旦进入该区域就只能耗尽深度后失败 —— 这正是死端记忆化与 MitM 的目标场景。
    if (opt_.stale > 0) {
        std::vector<std::size_t> stale_ids;
        stale_ids.reserve(static_cast<std::size_t>(opt_.stale));
        for (int i = 0; i < opt_.stale; ++i) {
            const auto slots = static_cast<std::size_t>(srng_.Range(0x40 / kSlotBytes, 0x400 / kSlotBytes));
            stale_ids.push_back(AddBlock(slots, -1, "Stale", &stale_arena_));
        }
        std::vector<std::size_t> live = chain_;
        live.insert(live.end(), decoys_.begin(), decoys_.end());
        for (const std::size_t id : stale_ids) {
            for (std::size_t s = 1; s < blocks_[id].slots; ++s) {
                if (!srng_.Chance(0.30)) continue;
                blocks_[id].used[s] = 1;
                std::size_t target = 0;
                if (srng_.Chance(0.5)) {
                    target = stale_ids[srng_.Below(stale_ids.size())];
                } else {
                    target = live[srng_.Below(live.size())];
                }
                AddLink(HolderKind::kBlock, id, s, target, RandomInterior(target));
                ++stale_links_;
            }
        }
    }

    // ---- 7) 填充非指针数据与属性记录，最后物化指针 ---------------------------
    for (Block& b : blocks_) FillJunk(b);
    WriteAttributeRecord(FinalBlock(), attr_off_, opt_.initial_value, true);
    for (const auto& [id, off] : value_decoys_) WriteAttributeRecord(blocks_[id], off, opt_.initial_value, true);

    Materialize();
    AllocateBallast();
    AllocateSoup();
}

void TargetSim::AllocateFillers() {
    // 每个真实链对象之前插入 0~6 个随机大小的分配：不同 --session 下对象间相对位置不同，
    // 依赖 "堆相邻" 的伪链在重启后失效，而真实链（字段偏移）不受影响
    const auto n = static_cast<std::size_t>(srng_.Range(0, 6));
    for (std::size_t i = 0; i < n; ++i) {
        const auto words = static_cast<std::size_t>(srng_.Range(0x40 / kSlotBytes, 0x800 / kSlotBytes));
        (void)arena_.Allocate(words);  // 全 0，不含指针，仅改变后续对象的相对位置
    }
}

void TargetSim::AllocateSoup() {
    constexpr std::size_t kBlockWords = (std::size_t{1} << 20) / sizeof(std::uint64_t);
    const auto blocks = static_cast<std::size_t>(opt_.soup_mb);
    soup_.reserve(blocks);
    for (std::size_t i = 0; i < blocks; ++i) soup_.push_back(std::make_unique_for_overwrite<std::uint64_t[]>(kBlockWords));
    std::uint64_t x = srng_.Next() | 1u;
    for (std::size_t i = 0; i < blocks; ++i) {
        std::uint64_t* block = soup_[i].get();
        for (std::size_t w = 0; w < kBlockWords; ++w) {
            x ^= x << 13;
            x ^= x >> 7;
            x ^= x << 17;
            if ((x & 3u) == 0) {  // 25%：指向另一块汤内某个 8 字节对齐位置
                const std::size_t target = static_cast<std::size_t>((x >> 8) % blocks);
                const std::size_t word = static_cast<std::size_t>((x >> 32) % kBlockWords);
                block[w] = reinterpret_cast<std::uint64_t>(soup_[target].get() + word);
                ++soup_pointers_;
            } else {
                block[w] = x | 0xFFFF'0000'0000'0000ull;
            }
        }
    }
}

void TargetSim::AllocateBallast() {
    // 模拟引擎中的纹理 / 网格 / 音频等大块资源堆：只含非指针数据，
    // 用于放大快照规模，测量 "并发度-吞吐量"。使用独立随机流，不影响链结构。
    constexpr std::size_t kBlockWords = (std::size_t{1} << 20) / sizeof(std::uint64_t);  // 1 MiB / 块
    Rng ballast_rng(opt_.seed ^ 0xBA11A570'00000001ull);
    ballast_.reserve(static_cast<std::size_t>(opt_.ballast_mb));
    for (int i = 0; i < opt_.ballast_mb; ++i) {
        auto block = std::make_unique_for_overwrite<std::uint64_t[]>(kBlockWords);
        std::uint64_t x = ballast_rng.Next() | 1u;
        for (std::size_t w = 0; w < kBlockWords; ++w) {
            x ^= x << 13;  // xorshift64
            x ^= x >> 7;
            x ^= x << 17;
            block[w] = x | 0xFFFF'0000'0000'0000ull;  // 高 16 位置 1：永不构成用户态指针
        }
        ballast_.push_back(std::move(block));
    }
}

void TargetSim::Materialize() {
    for (const Link& l : links_) {
        const std::uintptr_t addr = blocks_[l.target].base() + l.interior;
        switch (l.holder_kind) {
            case HolderKind::kRoot:
                g_game_instance = reinterpret_cast<std::uint64_t*>(addr);
                break;
            case HolderKind::kStaticNoise:
                g_static_noise[l.holder] = reinterpret_cast<std::uint64_t*>(addr);
                break;
            case HolderKind::kBlock:
                blocks_[l.holder].mem[l.slot] = addr;
                break;
        }
    }
}

void TargetSim::Relocate() {
    // 模拟 "重生 / 关卡重载"：真实链对象全部迁移到新地址，结构与偏移不变。
    // 新对象从 Arena 尾部分配（与旧地址不重叠）；旧对象清零，模拟释放后的内存。
    for (const std::size_t id : chain_) {
        Block& b = blocks_[id];
        std::uint64_t* fresh = arena_.Allocate(b.slots);
        std::memcpy(fresh, b.mem, b.bytes());
        std::memset(b.mem, 0, b.bytes());
        b.mem = fresh;
    }
    Materialize();
    ++generation_;
}

bool TargetSim::SelfCheck() const {
    // 按 Ground Truth 偏移在本进程内真实解引用，验证链与目标地址一致
    std::uintptr_t cur = reinterpret_cast<std::uintptr_t>(g_game_instance);
    for (std::size_t i = 0; i + 1 < offsets_.size(); ++i) {
        if (cur == 0) return false;
        std::uint64_t next = 0;
        std::memcpy(&next, reinterpret_cast<const void*>(cur + static_cast<std::uintptr_t>(offsets_[i])), sizeof(next));
        cur = static_cast<std::uintptr_t>(next);
    }
    return cur + static_cast<std::uintptr_t>(offsets_.back()) == TargetAddress();
}

void TargetSim::SetValue(std::int32_t v) {
    StoreField<std::uint32_t>(FinalBlock(), attr_off_ + kFieldHp, codec_.Encode(v));
}

void TargetSim::SetPosition(float x, float y, float z) {
    Block& b = FinalBlock();
    StoreField<float>(b, attr_off_ + kFieldPosX, x);
    StoreField<float>(b, attr_off_ + kFieldPosY, y);
    StoreField<float>(b, attr_off_ + kFieldPosZ, z);
}

std::array<float, 3> TargetSim::GetPosition() const {
    const Block& b = FinalBlock();
    return {LoadField<float>(b, attr_off_ + kFieldPosX), LoadField<float>(b, attr_off_ + kFieldPosY),
            LoadField<float>(b, attr_off_ + kFieldPosZ)};
}

mpl::PointerChain TargetSim::GroundTruthChain() const {
    mpl::PointerChain c;
    c.module_name = module_.name;
    c.module_offset = RootAddress() - module_.base;
    c.offsets = offsets_;
    return c;
}

bool TargetSim::ExportGroundTruth(std::string& error) const {
    const mpl::PointerChain chain = GroundTruthChain();
    const std::uintptr_t rec = FinalBlock().base() + attr_off_;
    const auto pos = GetPosition();

    std::string j;
    j.reserve(8192);
    j += "{\n";
    j += "  \"schema\": \"mem-pointer-lab.ground_truth.v1\",\n";
    j += std::format("  \"generation\": {},\n", generation_);
    j += std::format("  \"pid\": {},\n", ::GetCurrentProcessId());
    j += "  \"process\": {\n";
    j += std::format("    \"module\": {},\n", Quote(module_.name));
    j += std::format("    \"module_base\": \"{}\",\n", FormatAddress(module_.base));
    j += std::format("    \"image_size\": {},\n", module_.image_size);
    j += std::format("    \"root_address\": \"{}\",\n", FormatAddress(RootAddress()));
    j += std::format("    \"root_section\": {}\n", Quote(SectionNameOf(module_.base, RootAddress())));
    j += "  },\n";
    j += "  \"config\": {\n";
    j += std::format("    \"depth\": {},\n", opt_.depth);
    j += std::format("    \"noise\": {},\n", opt_.noise);
    j += std::format("    \"seed\": \"{}\",\n", opt_.seed);
    j += std::format("    \"obfuscation\": \"{}\",\n", mpl::ToString(opt_.obfuscation));
    j += std::format("    \"value_decoys\": {},\n", opt_.value_decoys);
    j += std::format("    \"session\": \"{}\",\n", opt_.session);
    j += std::format("    \"soup_mb\": {},\n", opt_.soup_mb);
    j += std::format("    \"stale\": {}\n", opt_.stale);
    j += "  },\n";
    j += "  \"target\": {\n";
    j += "    \"value_type\": \"int32\",\n";
    j += std::format("    \"address\": \"{}\",\n", FormatAddress(TargetAddress()));
    j += std::format("    \"plain_value\": {},\n", GetValue());
    j += std::format("    \"stored_value\": {},\n", GetStored());
    j += std::format("    \"stored_value_hex\": \"0x{:08X}\",\n", GetStored());
    j += "    \"obfuscation_params\": {";
    j += std::format("\"mode\": \"{}\", \"key0\": \"0x{:08X}\", \"key1\": \"0x{:08X}\"",
                     mpl::ToString(codec_.mode), codec_.key0, codec_.key1);
    j += "}\n";
    j += "  },\n";
    j += "  \"chain\": {\n";
    j += std::format("    \"module\": {},\n", Quote(chain.module_name));
    j += std::format("    \"module_offset\": {},\n", chain.module_offset);
    j += std::format("    \"module_offset_hex\": \"0x{:X}\",\n", chain.module_offset);
    j += "    \"offsets\": [";
    for (std::size_t i = 0; i < chain.offsets.size(); ++i) j += std::format("{}{}", i ? ", " : "", chain.offsets[i]);
    j += "],\n    \"offsets_hex\": [";
    for (std::size_t i = 0; i < chain.offsets.size(); ++i) {
        j += std::format("{}\"{}\"", i ? ", " : "", FormatOffset(chain.offsets[i]));
    }
    j += "],\n";
    j += std::format("    \"text\": {}\n", Quote(chain.ToString()));
    j += "  },\n";
    j += "  \"attributes\": {\n";
    j += std::format("    \"record_address\": \"{}\",\n", FormatAddress(rec));
    j += std::format("    \"hp\": {{\"address\": \"{}\", \"offset\": {}, \"type\": \"uint32-encoded\"}},\n",
                     FormatAddress(rec + kFieldHp), attr_off_ + kFieldHp);
    j += std::format("    \"max_hp\": {{\"address\": \"{}\", \"offset\": {}, \"type\": \"int32\"}},\n",
                     FormatAddress(rec + kFieldMaxHp), attr_off_ + kFieldMaxHp);
    j += std::format("    \"pos_x\": {{\"address\": \"{}\", \"offset\": {}, \"type\": \"float\", \"value\": {}}},\n",
                     FormatAddress(rec + kFieldPosX), attr_off_ + kFieldPosX, pos[0]);
    j += std::format("    \"pos_y\": {{\"address\": \"{}\", \"offset\": {}, \"type\": \"float\", \"value\": {}}},\n",
                     FormatAddress(rec + kFieldPosY), attr_off_ + kFieldPosY, pos[1]);
    j += std::format("    \"pos_z\": {{\"address\": \"{}\", \"offset\": {}, \"type\": \"float\", \"value\": {}}}\n",
                     FormatAddress(rec + kFieldPosZ), attr_off_ + kFieldPosZ, pos[2]);
    j += "  },\n";
    j += "  \"nodes\": [\n";
    for (std::size_t l = 0; l < chain_.size(); ++l) {
        const Block& b = blocks_[chain_[l]];
        j += std::format("    {{\"layer\": {}, \"name\": {}, \"address\": \"{}\", \"size\": {}, \"next_offset\": {}, "
                         "\"noise_pointers\": {}}}{}\n",
                         l, Quote(b.kind), FormatAddress(b.base()), b.bytes(), offsets_[l], placed_noise_[l],
                         l + 1 < chain_.size() ? "," : "");
    }
    j += "  ],\n";
    std::size_t heap_bytes = 0;
    for (const Block& b : blocks_) heap_bytes += b.bytes();
    std::size_t static_used = 0;
    for (const Link& l : links_) static_used += l.holder_kind == HolderKind::kStaticNoise ? 1 : 0;
    j += "  \"statistics\": {\n";
    j += std::format("    \"chain_blocks\": {},\n", chain_.size());
    j += std::format("    \"decoy_blocks\": {},\n", decoys_.size() - value_decoys_.size());
    j += std::format("    \"value_decoy_blocks\": {},\n", value_decoys_.size());
    j += std::format("    \"pointer_links\": {},\n", links_.size());
    j += std::format("    \"owner_backpointers\": {},\n", backpointers_);
    j += std::format("    \"alternate_links\": {},\n", alternate_links_);
    j += std::format("    \"static_noise_used\": {},\n", static_used);
    j += std::format("    \"heap_bytes\": {}\n", heap_bytes);
    j += "  }\n";
    j += "}\n";

    // 先写临时文件再原子替换，避免扫描器读到半截 JSON
    std::filesystem::path tmp = opt_.gt_path;
    tmp += ".tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) {
            error = "cannot open " + tmp.string();
            return false;
        }
        out.write(j.data(), static_cast<std::streamsize>(j.size()));
        if (!out) {
            error = "write failed: " + tmp.string();
            return false;
        }
    }
    std::error_code ec;
    std::filesystem::rename(tmp, opt_.gt_path, ec);
    if (ec) {
        error = "rename failed: " + ec.message();
        return false;
    }
    return true;
}

void TargetSim::PrintSummary(std::ostream& os) const {
    const mpl::PointerChain chain = GroundTruthChain();
    os << "================ mem-pointer-lab :: target_sim ================\n";
    os << std::format("PID            : {}\n", ::GetCurrentProcessId());
    os << std::format("Module         : {} @ {} (image 0x{:X} bytes)\n", module_.name, FormatAddress(module_.base),
                      module_.image_size);
    os << std::format("Static root    : {} [{}] = module+0x{:X}\n", FormatAddress(RootAddress()),
                      SectionNameOf(module_.base, RootAddress()), chain.module_offset);
    os << std::format("Config         : depth={} noise={} seed={} session={} obfuscation={} value_decoys={}\n",
                      opt_.depth, opt_.noise, opt_.seed, opt_.session, mpl::ToString(opt_.obfuscation),
                      opt_.value_decoys);
    if (codec_.mode == ObfuscationMode::kXor) {
        os << std::format("Codec          : stored = v ^ 0x{:08X}\n", codec_.key0);
    } else if (codec_.mode == ObfuscationMode::kAffine) {
        os << std::format("Codec          : stored = 0x{:08X} * v + 0x{:08X}  (mod 2^32)\n", codec_.key0, codec_.key1);
    }
    os << "Chain nodes    :\n";
    for (std::size_t l = 0; l < chain_.size(); ++l) {
        const Block& b = blocks_[chain_[l]];
        os << std::format("  [{}] {:<16} @ {}  size 0x{:03X}  noise {:>4}  -> {} {}\n", l, b.kind,
                          FormatAddress(b.base()), b.bytes(), placed_noise_[l],
                          l + 1 < chain_.size() ? "ptr @" : "HP  @", FormatOffset(offsets_[l]));
    }
    std::size_t heap_bytes = 0;
    for (const Block& b : blocks_) heap_bytes += b.bytes();
    os << std::format("Heap graph     : {} chain + {} decoy + {} value-decoy objects, {} links, {:.1f} KiB\n",
                      chain_.size(), decoys_.size() - value_decoys_.size(), value_decoys_.size(), links_.size(),
                      static_cast<double>(heap_bytes) / 1024.0);
    if (opt_.ballast_mb > 0) os << std::format("Ballast heap   : {} MiB (non-pointer asset data)\n", opt_.ballast_mb);
    if (opt_.stale > 0) {
        os << std::format("Stale region   : {} objects, {} stale pointers (unreachable from statics)\n", opt_.stale,
                          stale_links_);
    }
    if (opt_.soup_mb > 0) {
        os << std::format("Pointer soup   : {} MiB, {} pointers (unreachable from statics)\n", opt_.soup_mb, soup_pointers_);
    }
    PrintState(os);
    os << std::format("Ground truth   : {}\n", chain.ToString());
    os << std::format("Self-check     : {}\n", SelfCheck() ? "OK (chain resolves to target)" : "FAILED");
}

void TargetSim::PrintState(std::ostream& os) const {
    const auto pos = GetPosition();
    os << std::format("Target         : {}  plain={}  stored=0x{:08X}  pos=({:.3f}, {:.3f}, {:.3f})  gen={}\n",
                      FormatAddress(TargetAddress()), GetValue(), GetStored(), pos[0], pos[1], pos[2],
                      generation_);
}

void PrintHelp(std::ostream& os) {
    os << "Commands:\n"
          "  show                 print current target state\n"
          "  set <v>              set plain HP (int32)\n"
          "  add <d> | sub <d>    change HP by delta\n"
          "  pos <x> <y> <z>      set position floats\n"
          "  relocate             move every chain object to new heap addresses (same offsets)\n"
          "  dump                 rewrite ground_truth.json\n"
          "  help                 this text\n"
          "  quit | exit          leave (restart with the same --seed to reproduce the structure)\n";
}

bool Export(const TargetSim& sim, std::ostream& os) {
    std::string err;
    if (!sim.ExportGroundTruth(err)) {
        os << "error: ground truth export failed: " << err << "\n";
        return false;
    }
    return true;
}

std::string AbsolutePathString(const std::filesystem::path& p) {
    std::error_code ec;
    const auto abs = std::filesystem::absolute(p, ec);
    try {
        return (ec ? p : abs).string();
    } catch (const std::exception&) {
        return "<non-ascii path>";
    }
}

}  // namespace

int main(int argc, char** argv) {
    ::SetConsoleOutputCP(CP_UTF8);

    int exit_code = 0;
    const auto opt = ParseArgs(argc, argv, exit_code);
    if (!opt) return exit_code;

    TargetSim sim(*opt);
    try {
        sim.Build();
    } catch (const std::exception& e) {
        std::cerr << "fatal: build failed: " << e.what() << "\n";
        return 1;
    }

    sim.PrintSummary(std::cout);
    if (!sim.SelfCheck()) {
        std::cerr << "fatal: ground-truth self-check failed\n";
        return 1;
    }
    if (!Export(sim, std::cout)) return 1;
    std::cout << "Ground truth   : written to " << AbsolutePathString(opt->gt_path) << "\n";
    std::cout << "===============================================================\n";
    std::cout << std::format("READY pid={}\n", ::GetCurrentProcessId());
    PrintHelp(std::cout);

    std::string line;
    for (;;) {
        std::cout << "> " << std::flush;
        if (!std::getline(std::cin, line)) break;  // EOF（管道关闭）即退出

        std::istringstream iss(line);
        std::string cmd;
        if (!(iss >> cmd)) continue;
        std::vector<std::string> args;
        for (std::string a; iss >> a;) args.push_back(a);

        if (cmd == "quit" || cmd == "exit") {
            break;
        } else if (cmd == "help") {
            PrintHelp(std::cout);
        } else if (cmd == "show") {
            sim.PrintState(std::cout);
        } else if (cmd == "set" || cmd == "add" || cmd == "sub") {
            const auto v = args.size() == 1 ? ParseInteger<std::int32_t>(args[0]) : std::nullopt;
            if (!v) {
                std::cout << "usage: " << cmd << " <int32>\n";
                continue;
            }
            std::int64_t next = *v;
            if (cmd == "add") next = static_cast<std::int64_t>(sim.GetValue()) + *v;
            if (cmd == "sub") next = static_cast<std::int64_t>(sim.GetValue()) - *v;
            if (next < std::numeric_limits<std::int32_t>::min() || next > std::numeric_limits<std::int32_t>::max()) {
                std::cout << "error: result out of int32 range\n";
                continue;
            }
            sim.SetValue(static_cast<std::int32_t>(next));
            Export(sim, std::cout);
            sim.PrintState(std::cout);
        } else if (cmd == "pos") {
            std::optional<float> x, y, z;
            if (args.size() == 3) {
                x = ParseFloat(args[0]);
                y = ParseFloat(args[1]);
                z = ParseFloat(args[2]);
            }
            if (!x || !y || !z) {
                std::cout << "usage: pos <x> <y> <z>\n";
                continue;
            }
            sim.SetPosition(*x, *y, *z);
            Export(sim, std::cout);
            sim.PrintState(std::cout);
        } else if (cmd == "relocate") {
            sim.Relocate();
            if (!sim.SelfCheck()) {
                std::cerr << "fatal: self-check failed after relocate\n";
                return 1;
            }
            Export(sim, std::cout);
            sim.PrintState(std::cout);
            std::cout << "Ground truth   : " << sim.GroundTruthChain().ToString() << " (offsets unchanged)\n";
        } else if (cmd == "dump") {
            if (Export(sim, std::cout)) std::cout << "written " << AbsolutePathString(sim.options().gt_path) << "\n";
        } else {
            std::cout << "unknown command '" << cmd << "' (type help)\n";
        }
    }

    std::cout << "bye\n";
    return 0;
}
