# =============================================================================
# mem-pointer-lab
#   面向现代三维游戏引擎的动态内存数据识别与多级指针链优化定位技术研究
#   Windows x64 / MSVC / C++20
# =============================================================================
cmake_minimum_required(VERSION 3.20)

project(mem_pointer_lab
    VERSION 0.1.0
    DESCRIPTION "Dynamic memory identification and multi-level pointer chain localization lab"
    LANGUAGES CXX)

# ---- 平台约束 ---------------------------------------------------------------
if(NOT WIN32)
    message(FATAL_ERROR "mem-pointer-lab only targets Windows (uses VirtualQueryEx / ReadProcessMemory).")
endif()
if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "mem-pointer-lab requires an x64 toolchain (use -A x64 or an x64 Native Tools prompt).")
endif()
if(NOT MSVC)
    message(WARNING "This project is developed and verified with MSVC; other compilers are untested.")
endif()

# ---- 语言标准 ---------------------------------------------------------------
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# 单配置生成器（Ninja / NMake）默认 Release，保证 benchmark 数据可比
if(NOT CMAKE_CONFIGURATION_TYPES AND NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

option(MPL_ENABLE_AVX2          "Compile with /arch:AVX2 (required by the SIMD scanner)" ON)
option(MPL_WARNINGS_AS_ERRORS   "Treat compiler warnings as errors (/WX)"              ON)

# 所有可执行文件统一输出到 build/bin/<Config>/，便于脚本定位
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/$<CONFIG>")
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib/$<CONFIG>")
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib/$<CONFIG>")

# ---- 公共编译选项（INTERFACE 目标，供所有子目标继承）-------------------------
add_library(mpl_options INTERFACE)
target_compile_features(mpl_options INTERFACE cxx_std_20)
target_compile_definitions(mpl_options INTERFACE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    _WIN32_WINNT=0x0A00)          # Windows 10+

if(MSVC)
    target_compile_options(mpl_options INTERFACE
        /W4                       # 高警告等级，论文工程要求零警告
        /permissive-              # 严格标准一致性
        /utf-8                    # 源码含中文注释
        /Zc:__cplusplus
        /Zc:inline
        /EHsc
        $<$<BOOL:${MPL_WARNINGS_AS_ERRORS}>:/WX>
        $<$<BOOL:${MPL_ENABLE_AVX2}>:/arch:AVX2>
        $<$<CONFIG:Release,RelWithDebInfo>:/O2>
        $<$<CONFIG:Release,RelWithDebInfo>:/Oi>
        $<$<CONFIG:Release,RelWithDebInfo>:/Gy>)
    target_link_options(mpl_options INTERFACE
        $<$<CONFIG:Release,RelWithDebInfo>:/OPT:REF>
        $<$<CONFIG:Release,RelWithDebInfo>:/OPT:ICF>)
endif()

target_link_libraries(mpl_options INTERFACE psapi)

# ---- common：纯头文件模块 ----------------------------------------------------
add_library(mpl_common INTERFACE)
target_include_directories(mpl_common INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(mpl_common INTERFACE mpl_options)

# ---- 阶段一：ECS 模拟靶场 ----------------------------------------------------
add_executable(target_sim src/target_sim/main.cpp)
target_link_libraries(target_sim PRIVATE mpl_common)
# 靶场必须启用 ASLR（MSVC 默认 /DYNAMICBASE），才能体现 "模块基址 + 偏移" 链的意义
if(MSVC)
    target_link_options(target_sim PRIVATE /DYNAMICBASE /HIGHENTROPYVA)
endif()

# ---- 核心库：按阶段逐步加入（存在的源文件自动参与编译）-----------------------
set(MPL_CORE_ALL_SOURCES
    src/core/memory_snapshot.cpp      # 阶段二
    src/core/value_scanner.cpp        # 阶段二
    src/core/csr_pointer_graph.cpp    # 阶段三
    src/core/pointer_solver.cpp)      # 阶段三

set(MPL_CORE_SOURCES "")
set(_mpl_core_complete TRUE)
foreach(_src IN LISTS MPL_CORE_ALL_SOURCES)
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/${_src}")
        list(APPEND MPL_CORE_SOURCES ${_src})
    else()
        set(_mpl_core_complete FALSE)
    endif()
endforeach()

if(MPL_CORE_SOURCES)
    add_library(mpl_core STATIC ${MPL_CORE_SOURCES})
    target_include_directories(mpl_core PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_link_libraries(mpl_core PUBLIC mpl_common)
    list(LENGTH MPL_CORE_SOURCES _n)
    message(STATUS "mem-pointer-lab: mpl_core with ${_n} source file(s)")

    # 阶段二闭环测试：拉起 target_sim 并验证快照 / 数值扫描
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_stage2.cpp")
        add_executable(test_stage2 tests/test_stage2.cpp)
        target_link_libraries(test_stage2 PRIVATE mpl_core)
        add_dependencies(test_stage2 target_sim)   # 测试运行时需要同目录的 target_sim.exe
    endif()
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_stage3.cpp")
        add_executable(test_stage3 tests/test_stage3.cpp)
        target_link_libraries(test_stage3 PRIVATE mpl_core)
        add_dependencies(test_stage3 target_sim)
    endif()

    # 阶段四：命令行工具（输出名 mem_pointer_cli.exe）；bench 子命令需要同目录的 target_sim.exe
    if(_mpl_core_complete AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/cli/main.cpp")
        add_executable(mem_pointer_cli
            src/cli/main.cpp
            src/cli/cli_common.cpp
            src/cli/bench.cpp)
        target_link_libraries(mem_pointer_cli PRIVATE mpl_core)
        add_dependencies(mem_pointer_cli target_sim)
    endif()
endif()
