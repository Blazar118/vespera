// =============================================================================
//  VESPERA PS2 模拟器 —— 日志系统实现
//  文件: src/logger.cpp
// =============================================================================
#include "vsr/logger.h"
#include "vsr/platform.h"
#include <mutex>
#include <cstring>
#include <chrono>
#include <ctime>

namespace vsr {

// -----------------------------------------------------------------------------
// 模块名（日志前缀）
// -----------------------------------------------------------------------------
const char* log_module_name(LogModule m) {
    switch (m) {
        case LogModule::General:  return "SYS";
        case LogModule::EE:       return "EE ";
        case LogModule::VU:       return "VU ";
        case LogModule::GS:       return "GS ";
        case LogModule::IOP:      return "IOP";
        case LogModule::SPU2:     return "SPU";
        case LogModule::CDVD:     return "CDV";
        case LogModule::PAD:      return "PAD";
        case LogModule::MEMCARD:  return "MC ";
        case LogModule::BIOS:     return "BIO";
        case LogModule::ISOFS:    return "ISO";
        case LogModule::CHEATS:   return "CHT";
        case LogModule::GUI:      return "GUI";
        default:                  return "???";
    }
}

static const char* level_name(LogLevel lv) {
    switch (lv) {
        case LogLevel::Trace: return "TRC";
        case LogLevel::Debug: return "DBG";
        case LogLevel::Info:  return "INF";
        case LogLevel::Warn:  return "WRN";
        case LogLevel::Error: return "ERR";
        case LogLevel::Fatal: return "FTL";
        default:              return "---";
    }
}

// -----------------------------------------------------------------------------
Logger& Logger::instance() {
    static Logger inst;
    return inst;
}

Logger::~Logger() { shutdown(); }

void Logger::init(const std::string& file_path, LogLevel console_level) {
    std::lock_guard<std::mutex> lk(mutex_);
    console_level_ = console_level;
    for (int i = 0; i < static_cast<int>(LogModule::COUNT); ++i)
        module_level_[i] = LogLevel::Off;   // Off 表示“跟随全局”

    if (file_) { std::fclose(file_); file_ = nullptr; }
    if (!file_path.empty()) {
        file_path_ = file_path;
        file_ = fopen_utf8(file_path, "wb");
        if (!file_)
            std::fprintf(stderr, "[VSR] 无法打开日志文件: %s\n", file_path.c_str());
    }
    ring_.clear();
    ring_head_ = 0;
}

void Logger::shutdown() {
    std::lock_guard<std::mutex> lk(mutex_);
    if (file_) {
        std::fflush(file_);
        std::fclose(file_);
        file_ = nullptr;
    }
}

void Logger::set_module_level(LogModule m, LogLevel lv) {
    std::lock_guard<std::mutex> lk(mutex_);
    module_level_[static_cast<int>(m)] = lv;
}

// -----------------------------------------------------------------------------
// 核心：一条日志的完整处理
//   1) 判断该模块该级别是否需要输出
//   2) 组行： "12:34:56.789 [INF][EE ] 内容"
//   3) 写文件（总是全量）+ 写环形缓冲
// -----------------------------------------------------------------------------
void Logger::log(LogModule m, LogLevel lv, const char* fmt, ...) {
    LogLevel effective = console_level_;
    const LogLevel mlv = module_level_[static_cast<int>(m)];
    if (mlv != LogLevel::Off) effective = mlv;

    // Fatal/Error 永远要出来
    const bool to_console = (lv >= effective) || (lv >= LogLevel::Error);
    if (!to_console && lv < LogLevel::Warn && !file_) return;

    // 时间戳
    char tbuf[32];
    {
        using namespace std::chrono;
        const auto now = system_clock::now();
        const auto ms  = duration_cast<milliseconds>(now.time_since_epoch()) % 1000;
        const std::time_t tt = system_clock::to_time_t(now);
        std::tm tmv{};
#if defined(_WIN32)
        localtime_s(&tmv, &tt);
#else
        localtime_r(&tt, &tmv);
#endif
        std::snprintf(tbuf, sizeof(tbuf), "%02d:%02d:%02d.%03d",
                      tmv.tm_hour, tmv.tm_min, tmv.tm_sec, static_cast<int>(ms.count()));
    }

    // 正文
    char body[2048];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(body, sizeof(body), fmt, ap);
    va_end(ap);

    char line[2240];
    std::snprintf(line, sizeof(line), "%s [%s][%s] %s",
                  tbuf, level_name(lv), log_module_name(m), body);

    write_raw(line, lv);
}

void Logger::write_raw(const std::string& line, LogLevel lv) {
    std::lock_guard<std::mutex> lk(mutex_);

    if (file_) {
        std::fprintf(file_, "%s\n", line.c_str());
        // 错误以上立即刷盘，防止崩溃时丢日志
        if (lv >= LogLevel::Error) std::fflush(file_);
    }

    // 环形缓冲（保留最近 4096 行给 GUI 面板）
    constexpr size_t kRing = 4096;
    if (ring_.size() < kRing) {
        ring_.push_back(line);
    } else {
        ring_[ring_head_] = line;
        ring_head_ = (ring_head_ + 1) % kRing;
    }

    counters_[static_cast<int>(lv)]++;

    // 控制台（GUI 通过 tail() 拉取，这里写 stderr 便于命令行调试）
    LogLevel effective = console_level_;
    // 注意：这里不再重复判断模块级别，log() 已经筛过一遍；
    // 但 write_raw 也可能被直接调用（例如内部错误），所以保守输出。
    if (lv >= effective || lv >= LogLevel::Error)
        std::fprintf(stderr, "%s\n", line.c_str());
}

std::vector<std::string> Logger::tail(size_t n) const {
    std::lock_guard<std::mutex> lk(mutex_);
    std::vector<std::string> out;
    const size_t total = ring_.size();
    if (total == 0) return out;
    const size_t count = (n > total) ? total : n;
    out.reserve(count);
    if (total < 4096) {
        for (size_t i = total - count; i < total; ++i) out.push_back(ring_[i]);
    } else {
        for (size_t i = 0; i < count; ++i)
            out.push_back(ring_[(ring_head_ + total - count + i) % total]);
    }
    return out;
}

u64 Logger::count(LogLevel lv) const {
    std::lock_guard<std::mutex> lk(mutex_);
    const int i = static_cast<int>(lv);
    if (i < 0 || i > 5) return 0;
    return counters_[i];
}

} // namespace vsr
