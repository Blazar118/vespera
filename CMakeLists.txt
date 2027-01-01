# =============================================================================
#  VESPERA PS2 模拟器 —— CMake 构建脚本
#  文件: CMakeLists.txt
#
#  目标平台：Windows（MinGW-w64 / MSVC 均可）
#  构建方式：
#    cmake -S . -B build -G "MinGW Makefiles"   (或 -G "Visual Studio 17 2022")
#    cmake --build build -j
#   产物：build/bin/Vespera.exe
#
#  可选开关：
#    -DVSR_CONSOLE=ON   额外编一个无窗口的自检程序 VesperaConsole.exe
#    -DVSR_TRACE=ON     全局打开 Trace 日志（很慢，仅排错）
#    -DVSR_USE_PCSX2=ON 启用 PCSX2 核心技术 (GSdx + dynarec)
# =============================================================================
cmake_minimum_required(VERSION 3.16)
project(Vespera VERSION 1.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# 默认 Release（模拟器对性能敏感）
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

# 输出目录统一
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY_DEBUG ${CMAKE_BINARY_DIR}/bin)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY_RELEASE ${CMAKE_BINARY_DIR}/bin)

include_directories(${CMAKE_SOURCE_DIR}/include)

# =============================================================================
# 选项：启用 PCSX2 核心技术 (GSdx + dynarec) - 暂时禁用，避免依赖问题
# =============================================================================
option(VSR_USE_PCSX2 "Enable PCSX2 core (GSdx + EE/VU dynarec)" OFF)
option(VSR_TRACE "Enable trace logging (slow)" OFF)
option(VSR_CONSOLE "Build console test app" OFF)
option(VSR_LTO "Enable LTO (if toolchain supports)" OFF)

message(STATUS "PCSX2 core integration disabled (VSR_USE_PCSX2=OFF). Using built-in software renderer and interpreter.")

# =============================================================================
# 核心仿真库（纯 C++17，不含任何 Windows API，可单独用于单元测试）
# =============================================================================
set(VSR_CORE_SOURCES
    src/platform.cpp
    src/logger.cpp
    src/bus.cpp
    src/ee.cpp
    src/vu.cpp
    src/gs.cpp
    src/iop.cpp
    src/spu2.cpp
    src/cdvd.cpp
    src/isofs.cpp
    src/pad.cpp
    src/memcard.cpp
    src/dmac.cpp
    src/config.cpp
    src/bios.cpp
    src/emulator.cpp
)

add_library(vsr_core STATIC ${VSR_CORE_SOURCES})
target_include_directories(vsr_core PUBLIC ${CMAKE_SOURCE_DIR}/include)
target_compile_definitions(vsr_core PRIVATE
    $<$<BOOL:${VSR_TRACE}>:VSR_ENABLE_TRACE>
    _CRT_SECURE_NO_WARNINGS
    WIN32_LEAN_AND_MEAN
    NOMINMAX
)

# =============================================================================
# GUI 可执行程序
# =============================================================================
if(WIN32)
    add_executable(Vespera WIN32
        src/gui/main.cpp
        src/gui/window.cpp
        src/gui/minigame.cpp
        src/gui/resource.rc
    )
    target_link_libraries(Vespera PRIVATE vsr_core
        user32 gdi32 shell32 winmm comdlg32 ole32)
    set_target_properties(Vespera PROPERTIES
        OUTPUT_NAME "Vespera"
        WIN32_EXECUTABLE TRUE)
else()
    # 非 Windows 只编核心库（便于 CI 做语法检查）
    message(STATUS "非 Windows 平台：仅构建核心库")
endif()

# -----------------------------------------------------------------------------
# 控制台自检程序（可选）
# -----------------------------------------------------------------------------
if(VSR_CONSOLE AND WIN32)
    add_executable(VesperaConsole src/gui/main.cpp)
    target_link_libraries(VesperaConsole PRIVATE vsr_core)
    target_compile_definitions(VesperaConsole PRIVATE VSR_CONSOLE)
    target_link_libraries(VesperaConsole PRIVATE shell32)
endif()

# -----------------------------------------------------------------------------
# 编译选项
# -----------------------------------------------------------------------------
if(MSVC)
    target_compile_options(vsr_core PRIVATE /W3 /O2 /fp:fast /DNDEBUG)
    target_link_options(Vespera PRIVATE /LTCG)
else()
    # 【性能】解释器对编译优化极敏感：-O3 比 -O2 明显更快。
    # -DNDEBUG 关闭断言；-ffast-math 让浮点光栅走更快路径。
    # 注意：部分便携 MinGW 发行版未编入 LTO 插件，故不强制 -flto；
    # 若工具链支持，可用 -DVSR_LTO=ON 打开。
    target_compile_options(vsr_core PRIVATE
        -O3 -DNDEBUG -ffast-math -fno-strict-aliasing
        -fomit-frame-pointer -funroll-loops
        -Wall -Wextra -Wno-unused-parameter -Wno-unused-variable
        -Wno-unknown-pragmas)
    target_link_options(Vespera PRIVATE -O3 -s)
    if(VSR_LTO)
        target_compile_options(vsr_core PRIVATE -flto)
        target_link_options(Vespera PRIVATE -flto)
    endif()
endif()

# VSR_TRACE=ON 时才把逐指令日志编译进来（默认关闭，热路径零开销）
if(VSR_TRACE)
    target_compile_definitions(vsr_core PUBLIC VSR_ENABLE_TRACE)
    message(STATUS "VSR_TRACE=ON: 逐指令日志已开启（速度会很慢）")
endif()

# -----------------------------------------------------------------------------
# 安装 / 打包
# -----------------------------------------------------------------------------
install(TARGETS Vespera RUNTIME DESTINATION .)
install(DIRECTORY ${CMAKE_SOURCE_DIR}/docs/ DESTINATION docs)
install(DIRECTORY DESTINATION bios)
install(DIRECTORY DESTINATION memcards)

message(STATUS "VESPERA 配置完成: ${CMAKE_BUILD_TYPE}, 输出 -> ${CMAKE_RUNTIME_OUTPUT_DIRECTORY}")