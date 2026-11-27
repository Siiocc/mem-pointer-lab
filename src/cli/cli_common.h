// =============================================================================
// cli/cli_common.h —— CLI 公共设施：参数解析、进程定位、快照封装
// =============================================================================
#pragma once

#include "common/profiler.h"  // windows.h
#include "common/types.h"
#include "core/memory_snapshot.h"

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace mpl::cli {

// "--key value" / "--flag" 形式的参数表；同名键可重复（--root-module a --root-module b）
class Args {
public:
    Args(int argc, char** argv, int first);

    [[nodiscard]] bool Has(std::string_view key) const;
    [[nodiscard]] std::optional<std::string> Get(std::string_view key) const;
    [[nodiscard]] std::vector<std::string> GetAll(std::string_view key) const;
    [[nodiscard]] std::string GetOr(std::string_view key, std::string_view fallback) const;

    // 数值参数：支持十进制与 0x 十六进制；格式错误时抛 std::invalid_argument
    [[nodiscard]] std::optional<std::int64_t> GetInt(std::string_view key) const;
    [[nodiscard]] std::optional<std::uint64_t> GetHex(std::string_view key) const;  // 无前缀时也按十六进制
    [[nodiscard]] std::optional<double> GetDouble(std::string_view key) const;

    // 返回未被 Known 列表覆盖的键（拼写错误检查）
    [[nodiscard]] std::vector<std::string> Unknown(const std::vector<std::string_view>& known) const;

private:
    std::map<std::string, std::vector<std::string>, std::less<>> values_;
};

struct ProcessTarget {
    std::uint32_t pid = 0;
    std::string image_name;  // 例如 Game-Win64-Shipping.exe
};

// --pid 或 --process；同名进程有多个时取第一个并在 stderr 列出全部 PID
[[nodiscard]] std::optional<ProcessTarget> ResolveProcess(const Args& args, std::string& error);

[[nodiscard]] std::optional<std::uint64_t> ParseInt64(std::string_view s, bool hex_default = false);

// 快照：打印一行摘要；失败抛 std::runtime_error
[[nodiscard]] MemorySnapshot CaptureSnapshot(std::uint32_t pid, unsigned threads, bool verbose = true);

[[nodiscard]] std::string HumanBytes(std::uint64_t bytes);

}  // namespace mpl::cli
