// =============================================================================
// cli/bench.h —— 一键论文实验
// =============================================================================
#pragma once

#include "cli/cli_common.h"

namespace mpl::cli {

// 拉起同目录的 target_sim.exe，依次运行全部实验并在 --out-dir 中写出 CSV。
// 返回 0 = 全部完成且每个完成态求解都命中 Ground Truth；1 = 存在未命中；异常向上抛出。
int RunBench(const Args& args);

}  // namespace mpl::cli
