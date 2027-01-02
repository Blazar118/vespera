// =============================================================================
//  VESPERA PS2 模拟器 —— 主控编排器
//  文件: include/vsr/emulator.h
//
//  【职责】把 10 个硬件模块拼成一台能跑的机器，提供简洁的 API 给 GUI：
//    init()          建总线、模块、默认配置、记忆卡
//    load_bios()     找并装载 BIOS
//    mount_iso()     拖放/双击进来的 ISO
//    start()         开仿真线程
//    pause()/stop()  控制
//    run_frame()     跑一帧（EE:IOP = 8:1，推进所有时序）
//    on_frame()      每帧回调给 GUI 贴图 + 送音频
//
//  【时钟同步方案】
//    一帧 NTSC = EE_CLOCK/60 ≈ 4,915,200 个 EE 周期。
//    每帧内：
//      * EE 跑完一整帧的周期（内部按指令计数）
//      * IOP 跑 EE/8 个周期（36.864MHz）
//      * GS 按半频推进 CRT 行/场时序（内部 tick 已除 2）
//      * VU0/VU1 各按 1:1 给配额
//      * SPU2 生成 48000/60 = 800 个立体声样本
//      * CDVD 按 IOP 周期推进机械延迟
//    这样各模块的“时间”严格成比例，游戏计时不会漂。
//
//  【线程模型】
//    仿真跑在独立 std::thread 上；GUI 主线程只做窗口消息与贴图。
//    跨线程共享的状态（帧缓冲 / 音频 / 运行状态）都用 mutex 或 atomic。
// =============================================================================
#pragma once

#include "vsr/common.h"
#include "vsr/config.h"
#include "vsr/cheats.h"
#include <string>
#include <thread>
#include <atomic>
#include <mutex>
#include <functional>
#include <vector>
#include <chrono>

namespace vsr {

class Bus;
class EE; class IOP; class VU; class GS; class SPU2; class CDVD;
class Pad; class MemoryCard; class DMAC; class Sif; class BIOSLoader;

// GUI 的帧回调：参数 = (RGBA8 像素, 宽, 高)
using FrameCallback = std::function<void(const std::vector<u8>&, u32, u32)>;
// 日志回调（GUI 日志面板）
using LogCallback   = std::function<void(const std::string&)>;

class Emulator {
public:
    Emulator();
    ~Emulator();

    // ---- 生命周期 ----
    bool init(const std::string& exe_dir, const std::string& iso_arg = "");
    void shutdown();

    // ---- 装载 ----
    bool load_bios();
    bool mount_iso(const std::string& iso_path);

    // ---- memory card images ----
    // Replace card <slot> (0 or 1) with an external raw 8 MB image, keeping a
    // .bak of whatever was there. Used by "File -> Import memory card save".
    bool import_memcard(int slot, const std::string& src, std::string* err);
    // Copy card <slot> out to a file (export / share a save).
    bool export_memcard(int slot, const std::string& dst, std::string* err);
    std::string memcard_path(int slot) const;

    // ---- 金手指（.pnach 作弊码） ----
    // 导入一个 .pnach：文件会被拷进 <exe>\data\cheats\ 并立即生效
    bool import_cheats(const std::string& src, std::string* err);
    // 启动时自动装回上次导入的 .pnach（enabled 标记存在时）
    void auto_load_cheats();
    void set_cheats_enabled(bool on);
    bool cheats_enabled() const { return cheats_on_; }
    u32  cheat_count() const { return static_cast<u32>(cheats_.total()); }
    void clear_cheats();
    const std::string& cheat_title() const { return cheats_.title(); }
    std::string cheats_dir() const { return cfg_.data_dir + "cheats\\"; }
    // 快速启动（BIOS 与 ISO 就绪后，把游戏 ELF 载入并改写 EE 的 PC）。
    // 由 start() 自动调用；headless 之类的无线程场景也可单独调用。
    bool fast_boot();

    // ---- 运行控制 ----
    bool start();
    void pause();
    void resume();
    void stop();
    bool running() const { return running_.load(); }
    bool paused()  const { return paused_.load(); }

    // ---- 单帧推进（也可供测试直接调用，不开线程） ----
    void run_frame();

    // ---- 回调注册 ----
    void set_frame_callback(FrameCallback cb) { frame_cb_ = std::move(cb); }
    void set_log_callback(LogCallback cb)     { log_cb_   = std::move(cb); }

    // ---- 输入（GUI 转进来） ----
    void key_down(u32 vk);
    void key_up(u32 vk);

    // ---- 音频（GUI 音频线程主动拉取，返回取到的 s16 样本数，交错 L/R） ----
    u32  pull_audio(s16* dst, u32 max_samples);

    // ---- 状态查询 ----
    const Config& config() const { return cfg_; }
    Config&       config()       { return cfg_; }
    std::string   status_line() const;
    u64           frame_count() const { return frame_count_; }
    double        fps() const { return fps_; }

    // ---- 模块访问（GUI 调试面板 / 按键设置用） ----
    EE*  ee()  { return ee_; }
    IOP* iop() { return iop_; }
    Bus* bus() { return bus_; }
    GS*  gs()  { return gs_; }
    class Pad* pad() { return pad_; }

private:
    void  thread_main();
    void  dispatch_frame();
    void  dispatch_audio();

    // 模块实例（用裸指针 + 手动管理，避免头文件暴露太多 include）
    Bus*         bus_  = nullptr;
    EE*          ee_   = nullptr;
    IOP*         iop_  = nullptr;
    VU*          vu0_  = nullptr;
    VU*          vu1_  = nullptr;
    GS*          gs_   = nullptr;
    SPU2*        spu2_ = nullptr;
    CDVD*        cdvd_ = nullptr;
    Pad*         pad_  = nullptr;
    MemoryCard*  mc0_  = nullptr;
    MemoryCard*  mc1_  = nullptr;
    DMAC*        dmac_ = nullptr;
    Sif*         sif_  = nullptr;
    BIOSLoader*  bios_ = nullptr;

    Config       cfg_;
    std::string  iso_path_;

    // ---- 金手指（.pnach 作弊码） ----
    bool   cheats_on_ = false;
    bool   cheats_applied_once_ = false;
    Cheats cheats_;
    void   reapply_cheats();

    std::thread  thread_;
    std::atomic<bool> running_{false};
    std::atomic<bool> paused_{false};
    std::atomic<bool> stop_requested_{false};

    FrameCallback frame_cb_;
    LogCallback   log_cb_;
    mutable std::mutex cb_mutex_;

    u64   frame_count_ = 0;           // 累计帧数（只用于显示）
    u64   fps_frames_   = 0;           // 本次采样窗口内的帧数（真实 FPS 用）
    double fps_ = 0.0;
    std::chrono::steady_clock::time_point fps_t0_;
    std::chrono::steady_clock::time_point frame_deadline_;   // 60Hz 帧节流

    // 每帧给 SPU2 的样本数（48kHz / 60Hz）
    static constexpr u32 AUDIO_SAMPLES_PER_FRAME = 800;
    std::vector<s16> audio_scratch_;
};

} // namespace vsr
