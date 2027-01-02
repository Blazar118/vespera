# =============================================================================
#  VESPERA PS2 emulator - CMake build script
#  Targets Windows (MinGW-w64 or MSVC).
#
#  Build:
#    cmake -S . -B build -G "MinGW Makefiles"
#    cmake --build build -j
#    output: build/bin/Vespera.exe
#
#  Options:
#    -DVSR_CONSOLE=ON   also build a windowless self-test app (VesperaConsole.exe)
#    -DVSR_TRACE=ON     enable global trace logging (very slow, debugging only)
#    -DVSR_LTO=ON       enable link-time optimization (toolchain must support it)
# =============================================================================
cmake_minimum_required(VERSION 3.16)
project(Vespera VERSION 1.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Release by default (an emulator is performance sensitive)
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

# Unified output directory
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY_DEBUG ${CMAKE_BINARY_DIR}/bin)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY_RELEASE ${CMAKE_BINARY_DIR}/bin)

include_directories(${CMAKE_SOURCE_DIR}/include)

option(VSR_TRACE "Enable trace logging (slow)" OFF)
option(VSR_CONSOLE "Build console test app" OFF)
option(VSR_LTO "Enable LTO (if toolchain supports)" OFF)

# =============================================================================
# Core emulation library (plain C++17, no Windows API, unit-testable on its own)
# =============================================================================
set(VSR_CORE_SOURCES
    src/platform.cpp
    src/logger.cpp
    src/bus.cpp
    src/ee.cpp
    src/vu.cpp
    src/gs.cpp
    src/iop.cpp
    src/iop_thread.cpp
    src/iop_mod.cpp
    src/sif_iop.cpp
    src/iop_rtfs.cpp
    src/iop_fileio.cpp
    src/iop_cdvd.cpp
    src/iop_misc.cpp
    src/gs_dma.cpp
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
# GUI executable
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
    # Non-Windows: build the core library only (useful for a syntax check in CI)
    message(STATUS "Non-Windows platform: core library only")
endif()

# -----------------------------------------------------------------------------
# Optional console self-test app
# -----------------------------------------------------------------------------
if(VSR_CONSOLE AND WIN32)
    add_executable(VesperaConsole src/gui/main.cpp)
    target_link_libraries(VesperaConsole PRIVATE vsr_core)
    target_compile_definitions(VesperaConsole PRIVATE VSR_CONSOLE)
    target_link_libraries(VesperaConsole PRIVATE shell32)
endif()

# -----------------------------------------------------------------------------
# Compile options
# -----------------------------------------------------------------------------
if(MSVC)
    target_compile_options(vsr_core PRIVATE /W3 /O2 /fp:fast /DNDEBUG)
    target_link_options(Vespera PRIVATE /LTCG)
else()
    # The interpreter is very sensitive to the optimization level: -O3 beats
    # -O2 by a wide margin. -DNDEBUG drops asserts; -ffast-math speeds up the
    # software rasterizer's float paths. -flto stays optional because some
    # portable MinGW builds ship without the LTO plugin.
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

# Per-instruction logging is compiled in only with VSR_TRACE=ON (zero cost by default)
if(VSR_TRACE)
    target_compile_definitions(vsr_core PUBLIC VSR_ENABLE_TRACE)
    message(STATUS "VSR_TRACE=ON: per-instruction logging enabled (slow)")
endif()

# -----------------------------------------------------------------------------
# Install / packaging
# -----------------------------------------------------------------------------
install(TARGETS Vespera RUNTIME DESTINATION .)
install(DIRECTORY ${CMAKE_SOURCE_DIR}/docs/ DESTINATION docs)
install(DIRECTORY DESTINATION bios)
install(DIRECTORY DESTINATION memcards)

message(STATUS "VESPERA configured: ${CMAKE_BUILD_TYPE}, output -> ${CMAKE_RUNTIME_OUTPUT_DIRECTORY}")
