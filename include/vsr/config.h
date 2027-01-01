// =============================================================================
//  VESPERA PS2 模拟器 —— 默认配置 / 路径解析
//  文件: include/vsr/config.h
//
//  设计目标：开箱即用，零配置。
//    * BIOS 搜索顺序：程序目录\bios\ -> %APPDATA%\Vespera\bios\ -> 命令行参数
//    * 记忆卡：%APPDATA%\Vespera\memcards\VesperaCard0.mc2（不存在自动创建）
//    * 日志：%APPDATA%\Vespera\logs\vespera_YYYYMMDD_HHMMSS.log
//    * ISO 通过命令行第一个参数、双击关联、或拖放窗口传入
//  所有路径都用 UTF-8 字符串（Windows API 在 GUI 层做转换）。
// =============================================================================
#pragma once

#include "vsr/common.h"
#include <string>
#include <vector>

namespace vsr {

struct Config {
    // ---- 路径 ----
    std::string app_dir;        // 程序所在目录（含末尾斜杠）
    std::string data_dir;       // %APPDATA%/Vespera/ 数据目录
    std::string bios_dir;       // 优先搜索的 BIOS 目录
    std::string bios_path;      // 实际找到的 BIOS 文件
    std::string memcard0_path;
    std::string memcard1_path;
    std::string log_path;

    // ---- 运行时选项（都有合理默认值，不需要用户调） ----
    bool  enable_render    = true;      // 软件渲染
    bool  enable_audio     = true;      // SPU2 音频输出
    bool  enable_vu        = true;      // VU 微程序
    bool  fast_boot        = true;       // 快速启动（跳过 BIOS 的 logo 等待）
    bool  fullscreen       = false;
    u32   scale            = 2;         // 窗口内部分辨率倍数
    u32   frame_skip       = 0;         // 0 = 不跳帧
    LogLevel log_level     = LogLevel::Info;
    bool  trace_ee         = false;     // 指令追踪（很慢，排错才开）
    bool  pal_mode         = false;     // 默认 NTSC 60Hz

    // ---- 加载 / 保存 ----
    bool  load_defaults(const std::string& exe_dir);
    bool  find_bios();                  // 在候选目录里找 scph*.bin / *.rom
    void  ensure_dirs();                // 建好 data/bios/memcards/logs 目录
    std::vector<std::string> bios_candidates() const;

    // 生成一个带时间戳的日志文件名
    static std::string timestamp();
};

} // namespace vsr
