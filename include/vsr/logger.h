// =============================================================================
//  VESPERA PS2 模拟器 —— 日志系统
//  文件: include/vsr/logger.h
//
//  【目标】出问题时能一眼看出“卡在哪个模块的哪条指令/哪个寄存器”。
//  设计要点：
//    1) 分级（Trace/Debug/Info/Warn/Error/Fatal），运行时可按模块单独开关，
//       因为全开 Trace 会慢 20 倍以上。
//    2) 双通道输出：控制台（GUI 的日志面板）+ 磁盘文件，磁盘文件始终写全量，
//       便于用户把 vespera_*.log 直接发回来排查。
//    3) 线程安全：GUI 线程写日志、仿真线程也写日志，用一把自旋锁保护。
//    4) 格式化安全：使用 snprintf，不使用 std::format（GCC 13 之前不支持）。
// =============================================================================
#pragma once

#include "vsr/common.h"
#include <cstdarg>
#include <mutex>

namespace vsr {

// 模块标签 —— 日志行前缀
enum class LogModule : int {
    General = 0,
    EE, VU, GS, IOP, SPU2, CDVD, PAD, MEMCARD, BIOS, ISOFS, CHEATS, GUI, COUNT
};

const char* log_module_name(LogModule m);

class Logger {
public:
    static Logger& instance();

    // 初始化：level 是控制台级别，file 为日志文件路径（空则只在内存里）
    void init(const std::string& file_path, LogLevel console_level = LogLevel::Info);
    void shutdown();

    // 按模块设置控制台级别（-1 表示不单独设置，用全局）
    void set_module_level(LogModule m, LogLevel lv);

    // 核心输出
    void log(LogModule m, LogLevel lv, const char* fmt, ...);

    // 取最近的 N 行（GUI 日志面板用）
    std::vector<std::string> tail(size_t n) const;

    // 统计
    u64 count(LogLevel lv) const;

    void set_console_level(LogLevel lv) { console_level_ = lv; }
    LogLevel console_level() const { return console_level_; }
    bool file_ok() const { return file_ != nullptr; }

    // 热路径快速判定：这一级别在当前设置下是否会被丢弃。
    // 宏里先检查它，避免每条 Trace/Debug 都去组字符串 + 抢锁。
    bool would_drop(LogLevel lv) const {
        // 只有「明确低于阈值且没有文件输出」才能安全丢弃；
        // Error/Fatal 永远保留。
        return (lv < console_level_) && (lv < LogLevel::Error) && (file_ == nullptr);
    }

private:
    Logger() = default;
    ~Logger();

    void write_raw(const std::string& line, LogLevel lv);

    mutable std::mutex        mutex_;
    std::FILE*                file_       = nullptr;
    std::string               file_path_;
    LogLevel                  console_level_ = LogLevel::Info;
    LogLevel                  module_level_[static_cast<int>(LogModule::COUNT)];
    std::vector<std::string>  ring_;              // 环形缓冲（保留最近 4096 行）
    size_t                    ring_head_ = 0;
    u64                       counters_[6] = {0,0,0,0,0,0};
};

// -----------------------------------------------------------------------------
// 便捷宏。注意：这些宏都会在编译期展开成带 __FILE__/__LINE__ 的调用，
// Trace 级别在 release 下也会被编译进去（因为我们要用 Trace 抓非法指令）。
// -----------------------------------------------------------------------------
#define VSR_LOG(mod, lv, ...) \
    ::vsr::Logger::instance().log(::vsr::LogModule::mod, ::vsr::LogLevel::lv, __VA_ARGS__)

// -----------------------------------------------------------------------------
// 性能关键：Trace / Debug 级别在 release 构建里直接编译掉。
//   模拟器热路径（EE 取指、GS 像素、GIF 解析）里几十处 VSR_TRACE，
//   若每条都走「取单例 + 判断级别 + 组字符串 + 抢锁」，帧率会被日志吃掉。
//   定义 VSR_ENABLE_TRACE（CMake 的 -DVSR_TRACE=ON）才会真正输出。
// -----------------------------------------------------------------------------
#if defined(VSR_ENABLE_TRACE)
#  define VSR_TRACE(mod, ...) VSR_LOG(mod, Trace, __VA_ARGS__)
#  define VSR_DEBUG(mod, ...) VSR_LOG(mod, Debug, __VA_ARGS__)
#else
#  define VSR_TRACE(mod, ...) ((void)0)
#  define VSR_DEBUG(mod, ...) ((void)0)
#endif

#define VSR_INFO(mod, ...)  VSR_LOG(mod, Info,  __VA_ARGS__)
#define VSR_WARN(mod, ...)  VSR_LOG(mod, Warn,  __VA_ARGS__)
#define VSR_ERROR(mod, ...) VSR_LOG(mod, Error, __VA_ARGS__)
#define VSR_FATAL(mod, ...) VSR_LOG(mod, Fatal, __VA_ARGS__)

} // namespace vsr
