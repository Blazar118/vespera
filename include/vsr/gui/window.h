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
#include "vsr/platform.h"
#include "vsr/gui/minigame.h"
#include <string>
#include <vector>
#include <mutex>
#include <thread>
#include <atomic>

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

    // 显示通路自测：生成一幅彩条测试图直接送进 framebuffer 显示，
    // 不经过任何模拟逻辑。用于验证 GS/framebuffer -> 窗口这条底座链路。
    void show_test_pattern();

    // 内置小游戏（能玩/出画面/流畅的实机演示）
    void start_minigame();
    void stop_minigame();
    bool minigame_active() const { return mg_running_.load(); }

    // First-run BIOS setup. If no BIOS is present, asks the user to pick a
    // 2 MB / 4 MB dump, validates it and copies it into <exe>\bios\bios.bin.
    // Returns true when a usable BIOS is installed (or already present).
    bool prompt_bios_on_startup();

    HWND hwnd() const { return hwnd_; }

private:
    // 消息处理
    static LRESULT CALLBACK WndProc(HWND, UINT, WPARAM, LPARAM);
    LRESULT handle(UINT msg, WPARAM wp, LPARAM lp);

    void on_paint();
    void on_drop(WPARAM wp);
    void on_key(WPARAM wp, bool down);
    void on_timer(WPARAM wp = 0);
    void on_command(WPARAM wp);
    void resize_children();

    // 画面
    void set_frame(const std::vector<u8>& rgba, u32 w, u32 h);

    // 防闪屏用的离屏缓冲：整帧先在内存 DC 里合成，再用一次 BitBlt 推到窗口，
    // 屏幕上永远不会出现「先黑一下再画上去」的中间态。
    void ensure_back_buffer(HDC ref, int w, int h);
    void release_back_buffer();
    RECT video_rect() const;

    // 音频
    bool init_audio();
    void shutdown_audio();
    void fill_audio_buffer(HWAVEOUT, WAVEHDR*);
    static void CALLBACK wave_callback(HWAVEOUT, UINT, DWORD_PTR, DWORD_PTR, DWORD_PTR);

    // 文件关联 / 关于 / 按键设置
    void register_iso_association();
    void show_about();
    void show_no_bios_help();
    bool pick_and_install_bios();               // "File -> Set BIOS file..." flow
    void open_bios_folder();                    // open <exe>\bios\ in Explorer
    // Memory card: bring in a downloaded 8 MB save image, or write the
    // current card out to a file.
    void import_memcard_dialog();
    void export_memcard_dialog();
    void open_memcard_folder();
    // Cheat codes (.pnach): import / toggle / clear, all menu driven.
    void import_cheat_dialog();
    void toggle_cheats();
    void clear_cheats();
    void show_keymap_dialog();                  // 「控制 → 按键设置」对话框
    static LRESULT CALLBACK KeyMapProc(HWND, UINT, WPARAM, LPARAM);
    void keymap_rebuild_list(HWND hList);       // 刷新列表内容
    void keymap_do_rebind(HWND hDlg);           // 进入「等待按键」状态

    // 编码转换直接使用 vsr/platform.h 里的 utf8_to_wide / wide_to_utf8

    HINSTANCE hInst_ = nullptr;
    HWND hwnd_  = nullptr;
    HWND hLog_  = nullptr;      // 日志 Edit 控件
    HWND hStat_ = nullptr;      // 状态栏
    HMENU hMenu_= nullptr;
    HMENU hCtrlMenu_ = nullptr;  // 控制菜单（给金手指勾选标记用）
    Emulator* emu_ = nullptr;

    // 最新帧（跨线程共享）
    std::mutex  frame_mutex_;
    std::vector<u8> frame_bgra_;      // 已转好 BGRA，绘制时直接贴，不再每帧转换
    u32 frame_w_ = 0, frame_h_ = 0;
    bool frame_dirty_ = false;
    bool has_frame_   = false;

    // 离屏缓冲（仅 GUI 线程访问）
    HDC     mem_dc_  = nullptr;
    HBITMAP mem_bmp_ = nullptr;
    HBITMAP mem_old_ = nullptr;
    void*   mem_pix_ = nullptr;
    int     mem_w_ = 0, mem_h_ = 0;

    // 帧就绪消息：由产帧线程 PostMessage，GUI 线程合并处理，避免两套 60Hz 时钟打架
    std::atomic<bool> frame_posted_{false};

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

    // 内置小游戏
    MiniGame minigame_;
    std::thread mg_thread_;
    std::atomic<bool> mg_running_{false};
    std::atomic<bool> mg_stop_{false};

    // 按键设置对话框的临时状态（仅 GUI 线程访问）
    HWND km_dlg_ = nullptr;
    HWND km_list_ = nullptr;
    int  km_selected_ = -1;        // 当前选中的 PS2 按键下标
    bool km_waiting_key_ = false;   // 正在等待用户按下新键

    // 常量
    static constexpr UINT TIMER_ID = 1, GAME_TIMER_ID = 2;
    static constexpr UINT IDM_OPEN = 1001, IDM_EXIT = 1002,
                          IDM_PAUSE = 1003, IDM_RESET = 1004,
                          IDM_LOG = 1005, IDM_FULLSCREEN = 1006,
                          IDM_ABOUT = 1007, IDM_ASSOC = 1008,
                          IDM_KEYMAP = 1009, IDM_UNASSOC = 1010,
                          IDM_MINIGAME = 1011, IDM_BIOS = 1012,
                          IDM_BIOS_DIR = 1013, IDM_MC_IMPORT = 1014,
                          IDM_MC_EXPORT = 1015, IDM_MC_DIR = 1016,
                          IDM_CHEAT_TOGGLE = 1017, IDM_CHEAT_IMPORT = 1018,
                          IDM_CHEAT_CLEAR = 1019;

    // 按键设置对话框的控件 ID
    static constexpr int IDC_KM_LIST    = 2001;
    static constexpr int IDC_KM_REBIND  = 2002;
    static constexpr int IDC_KM_CLEAR   = 2003;
    static constexpr int IDC_KM_DEFAULT = 2004;
    static constexpr int IDC_KM_HINT    = 2005;
    static constexpr int  AUDIO_SAMPLES = 800;   // 每缓冲的立体声样本数
    static constexpr UINT MSG_WAVE_DONE = WM_APP + 1;   // 音频回调转发到窗口线程
    static constexpr UINT MSG_FRAME_READY = WM_APP + 2; // 新帧就绪 -> 请求重绘
};

// 注册表：把 .iso 关联到 VESPERA（HKCU，不需要管理员权限）
bool register_iso_file_association(const std::string& exe_path);
// 取消 .iso 关联（删掉我们建的注册表键，恢复系统默认）
bool unregister_iso_file_association();

} // namespace vsr
