// =============================================================================
//  VESPERA PS2 模拟器 —— Win32 GUI 窗口
//  文件: src/gui/window.h
//
//  功能清单：
//    * 主窗口：视频显示区 + 状态栏 + 日志面板（可折叠）
//    * 双击 ISO 打开：命令行第一个参数就是 ISO 路径（文件关联见 main.cpp）
//    * 拖拽 ISO 到窗口：WM_DROPFILES + DragAcceptFiles
//    * 菜单：文件(打开ISO/退出)、控制(暂停/继续/重置)、视图(日志/全屏)、帮助(关于/关联ISO)
//    * 键盘：转发给 Pad（方向键/动作键）
//    * 画面：GDI StretchDIBits 把 GS 的 RGBA8 缩放贴到客户区，保持 4:3
//    * 音频：waveOut 双缓冲，MM_WOM_DONE 时从 Emulator::pull_audio() 取样本
//    * 定时器：WM_TIMER 每秒刷新状态栏、并驱动重绘
//
//  【线程安全】帧回调来自仿真线程，不能直接碰 HDC。做法：
//    帧回调只把像素拷进 latest_frame_（带 mutex），置 frame_dirty_；
//    GUI 主线程在 WM_TIMER / WM_PAINT 里取出来画。
// =============================================================================
#pragma once

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <mmsystem.h>
#include <shellapi.h>
#endif

#include "vsr/common.h"
#include <string>
#include <vector>
#include <mutex>

namespace vsr {

class Emulator;

class MainWindow {
public:
    MainWindow();
    ~MainWindow();

    // 创建窗口；iso_arg 是命令行传入的 ISO（双击关联时非空）
    bool create(HINSTANCE hInst, const std::string& iso_arg, Emulator* emu);
    int  message_loop();
    void destroy();

    // ISO 装载（拖放 / 双击 / 菜单都走这里）
    void open_iso(const std::string& path);

    HWND hwnd() const { return hwnd_; }

private:
    // 消息处理
    static LRESULT CALLBACK WndProc(HWND, UINT, WPARAM, LPARAM);
    LRESULT handle(UINT msg, WPARAM wp, LPARAM lp);

    void on_paint();
    void on_drop(WPARAM wp);
    void on_key(WPARAM wp, bool down);
    void on_timer();
    void on_command(WPARAM wp);
    void resize_children();

    // 画面
    void set_frame(const std::vector<u8>& rgba, u32 w, u32 h);
    void convert_to_bgra(const std::vector<u8>& rgba);   // RGBA -> BGRA for GDI

    // 音频
    bool init_audio();
    void shutdown_audio();
    void fill_audio_buffer(HWAVEOUT, WAVEHDR*);
    static void CALLBACK wave_callback(HWAVEOUT, UINT, DWORD_PTR, DWORD_PTR, DWORD_PTR);

    // 文件关联 / 关于
    void register_iso_association();
    void show_about();
    void show_no_bios_help();

    // 编码转换
    static std::string wide_to_utf8(const std::wstring& w);
    static std::wstring utf8_to_wide(const std::string& s);

    HINSTANCE hInst_ = nullptr;
    HWND hwnd_  = nullptr;
    HWND hLog_  = nullptr;      // 日志 Edit 控件
    HWND hStat_ = nullptr;      // 状态栏
    HMENU hMenu_= nullptr;
    Emulator* emu_ = nullptr;

    // 最新帧（跨线程共享）
    std::mutex  frame_mutex_;
    std::vector<u8> latest_rgba_;
    std::vector<u8> bgra_buf_;
    u32 frame_w_ = 0, frame_h_ = 0;
    bool frame_dirty_ = false;
    bool has_frame_   = false;

    // 音频
    HWAVEOUT hWave_ = nullptr;
    WAVEHDR  waveHdr_[2] = {};
    std::vector<s16> audioBuf_[2];
    bool audio_ready_ = false;
    int  audio_cur_ = 0;

    // 状态
    bool log_visible_ = true;
    bool fullscreen_  = false;
    std::string iso_arg_;
    WINDOWPLACEMENT saved_place_ = {};

    // 常量
    static constexpr UINT TIMER_ID = 1;
    static constexpr UINT IDM_OPEN = 1001, IDM_EXIT = 1002,
                          IDM_PAUSE = 1003, IDM_RESET = 1004,
                          IDM_LOG = 1005, IDM_FULLSCREEN = 1006,
                          IDM_ABOUT = 1007, IDM_ASSOC = 1008;
    static constexpr int  AUDIO_SAMPLES = 800;   // 每缓冲的立体声样本数
    static constexpr UINT MSG_WAVE_DONE = WM_APP + 1;   // 音频回调转发到窗口线程
};

// 注册表：把 .iso 关联到 VESPERA（HKCU，不需要管理员权限）
bool register_iso_file_association(const std::string& exe_path);
// UTF-8 -> 宽字符（供 main / 窗口共用）
std::wstring utf8_to_wide(const std::string& s);
std::string  wide_to_utf8(const std::wstring& w);

} // namespace vsr
