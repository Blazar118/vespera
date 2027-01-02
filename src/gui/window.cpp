// =============================================================================
//  VESPERA PS2 模拟器 —— Win32 GUI 实现（Unicode / W 版 API）
//  文件: src/gui/window.cpp
//
//  【为什么全用 W 版】
//    中文 Windows 的 A 版 API 按 GBK/936 解释 char*，而工程内部统一 UTF-8，
//    直接传窄字符串会显示成「锟斤拷」，且中文路径打不开文件。
//    这里所有跨 Win32 边界的字符串都转成 UTF-16，走 W 版 API：
//      * 静态中文文本  -> L"..." 宽字面量
//      * 动态文本(路径/日志/状态) -> utf8_to_wide()（platform.h 提供）
//    文件对话框、拖放、注册表也都换成 W 版，中文路径全程可用。
// =============================================================================
#include "vsr/gui/window.h"
#include "vsr/emulator.h"
#include "vsr/logger.h"
#include "vsr/config.h"
#include "vsr/platform.h"
#include "vsr/pad.h"
#include <cstdio>
#include <cwchar>
#include <cwctype>
#include <algorithm>
#include <chrono>
#include <commdlg.h>
#include <shlobj.h>

namespace vsr {

// 全局指针：WndProc 是静态的，需要找到实例
static MainWindow* g_self = nullptr;

// 便捷函数：UTF-8 -> UTF-16
static inline std::wstring W(const std::string& s) { return utf8_to_wide(s); }

MainWindow::MainWindow() = default;
MainWindow::~MainWindow() { destroy(); }

// =============================================================================
//  create()
// =============================================================================
bool MainWindow::create(HINSTANCE hInst, const std::string& iso_arg, Emulator* emu) {
    hInst_ = hInst;
    emu_   = emu;
    iso_arg_ = iso_arg;
    g_self = this;

    WNDCLASSEXW wc{};
    wc.cbSize        = sizeof(wc);
    wc.style         = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc   = WndProc;
    wc.hInstance     = hInst;
    wc.hCursor       = LoadCursor(nullptr, IDC_ARROW);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
    wc.lpszClassName = L"VesperaWindowClassW";
    wc.hIcon         = LoadIcon(nullptr, IDI_APPLICATION);
    RegisterClassExW(&wc);

    // 菜单（全部宽字符）
    hMenu_ = CreateMenu();
    HMENU fileMenu = CreatePopupMenu();
    AppendMenuW(fileMenu, MF_STRING, IDM_OPEN, L"&打开 ISO...\tCtrl+O");
    AppendMenuW(fileMenu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(fileMenu, MF_STRING, IDM_BIOS, L"设置 PS2 BIOS 文件(&B)...");
    AppendMenuW(fileMenu, MF_STRING, IDM_BIOS_DIR, L"打开 BIOS 文件夹(&D)");
    AppendMenuW(fileMenu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(fileMenu, MF_STRING, IDM_MC_IMPORT, L"导入记忆卡存档(&M)...");
    AppendMenuW(fileMenu, MF_STRING, IDM_MC_EXPORT, L"导出当前记忆卡(&E)...");
    AppendMenuW(fileMenu, MF_STRING, IDM_MC_DIR, L"打开记忆卡文件夹(&C)");
    AppendMenuW(fileMenu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(fileMenu, MF_STRING, IDM_ASSOC, L"关联 .iso 文件(&A)");
    AppendMenuW(fileMenu, MF_STRING, IDM_UNASSOC, L"取消 .iso 关联(&U)");
    AppendMenuW(fileMenu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(fileMenu, MF_STRING, IDM_EXIT, L"退出(&X)");
    AppendMenuW(hMenu_, MF_POPUP, reinterpret_cast<UINT_PTR>(fileMenu), L"文件(&F)");

    HMENU ctrlMenu = CreatePopupMenu();
    hCtrlMenu_ = ctrlMenu;
    AppendMenuW(ctrlMenu, MF_STRING, IDM_MINIGAME, L"玩内置小游戏(&G)\tF9");
    AppendMenuW(ctrlMenu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(ctrlMenu, MF_STRING, IDM_PAUSE, L"暂停 / 继续(&P)\tSpace");
    AppendMenuW(ctrlMenu, MF_STRING, IDM_RESET, L"重置(&R)\tF5");
    AppendMenuW(ctrlMenu, MF_STRING, IDM_KEYMAP, L"按键设置(&K)...");
    AppendMenuW(ctrlMenu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(ctrlMenu, MF_STRING, IDM_CHEAT_IMPORT, L"导入金手指 .pnach(&I)...");
    AppendMenuW(ctrlMenu, MF_STRING, IDM_CHEAT_TOGGLE, L"使用金手指(&H)");
    AppendMenuW(ctrlMenu, MF_STRING, IDM_CHEAT_CLEAR, L"清空金手指(&X)");
    AppendMenuW(hMenu_, MF_POPUP, reinterpret_cast<UINT_PTR>(ctrlMenu), L"控制(&C)");

    HMENU viewMenu = CreatePopupMenu();
    AppendMenuW(viewMenu, MF_STRING, IDM_LOG, L"显示 / 隐藏日志(&L)\tF2");
    AppendMenuW(viewMenu, MF_STRING, IDM_FULLSCREEN, L"全屏(&U)\tAlt+Enter");
    AppendMenuW(hMenu_, MF_POPUP, reinterpret_cast<UINT_PTR>(viewMenu), L"视图(&V)");

    HMENU helpMenu = CreatePopupMenu();
    AppendMenuW(helpMenu, MF_STRING, IDM_ABOUT, L"关于 VESPERA(&A)");
    AppendMenuW(hMenu_, MF_POPUP, reinterpret_cast<UINT_PTR>(helpMenu), L"帮助(&H)");

    const int sw = GetSystemMetrics(SM_CXSCREEN), sh = GetSystemMetrics(SM_CYSCREEN);
    const int w = 960, h = 720;
    hwnd_ = CreateWindowExW(
        WS_EX_ACCEPTFILES,           // 关键：接受拖放
        L"VesperaWindowClassW",
        L"VESPERA — PS2 模拟器  |  把 ISO 拖到这里，或双击 ISO 直接运行",
        WS_OVERLAPPEDWINDOW | WS_VISIBLE | WS_CLIPCHILDREN,
        (sw - w) / 2, (sh - h) / 2, w, h,
        nullptr, hMenu_, hInst, nullptr);
    if (!hwnd_) return false;

    // 日志 Edit 控件（多行、只读、自动滚动）
    hLog_ = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
        WS_CHILD | WS_VISIBLE | WS_VSCROLL | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL,
        0, 0, 0, 0, hwnd_, nullptr, hInst, nullptr);
    SendMessageW(hLog_, WM_SETFONT, reinterpret_cast<WPARAM>(GetStockObject(DEFAULT_GUI_FONT)), TRUE);
    SendMessageW(hLog_, EM_SETLIMITTEXT, 256 * 1024, 0);

    // 状态栏
    hStat_ = CreateWindowExW(0, L"STATIC", L"VESPERA 就绪",
        WS_CHILD | WS_VISIBLE | SS_LEFT,
        0, 0, 0, 0, hwnd_, nullptr, hInst, nullptr);

    DragAcceptFiles(hwnd_, TRUE);
    resize_children();
    SetTimer(hwnd_, TIMER_ID, 1000, nullptr);

    // 注册帧回调
    emu_->set_frame_callback([this](const std::vector<u8>& rgba, u32 w, u32 h) {
        this->set_frame(rgba, w, h);
    });

    init_audio();

    // 金手指菜单状态：启动时自动装回的竞态已由 Emulator::init 处理，这里只回显
    if (hCtrlMenu_) {
        const bool on = emu_->cheats_enabled() && emu_->cheat_count() > 0;
        CheckMenuItem(hCtrlMenu_, IDM_CHEAT_TOGGLE, MF_BYCOMMAND | (on ? MF_CHECKED : MF_UNCHECKED));
        EnableMenuItem(hCtrlMenu_, IDM_CHEAT_CLEAR,
                       MF_BYCOMMAND | (emu_->cheat_count() > 0 ? MF_ENABLED : MF_GRAYED));
    }

    // 命令行 ISO（双击关联进来的）
    if (!iso_arg_.empty()) open_iso(iso_arg_);

    VSR_INFO(GUI, "主窗口创建完成 (Unicode / 拖放 + 命令行 ISO 均已启用)");
    return true;
}

// =============================================================================
//  show_test_pattern() —— 显示通路自测
//  画一幅 640x480 的 SMPTE 风格彩条 + 网格，直接送 framebuffer。
//  不走 EE/GS 模拟；若窗口出现彩条，说明 framebuffer -> 窗口整条底座链路是通的。
// =============================================================================
void MainWindow::show_test_pattern() {
    const u32 W = 640, H = 480;
    std::vector<u8> img(static_cast<size_t>(W) * H * 4, 0);
    // 顶部 7 色彩条
    static const u8 bars[7][3] = {
        {255,255,255}, {255,255,0}, {0,255,255}, {0,255,0},
        {255,0,255}, {255,0,0}, {0,0,255},
    };
    const u32 barH = H / 2;
    for (u32 y = 0; y < H; ++y) {
        for (u32 x = 0; x < W; ++x) {
            u8 r, g, b;
            if (y < barH) {
                const u32 i = (x * 7) / W;
                r = bars[i][0]; g = bars[i][1]; b = bars[i][2];
            } else if (y < barH + H / 6) {
                // 中段灰阶
                const u32 v = static_cast<u32>((x * 256) / W);
                r = g = b = static_cast<u8>(v);
            } else {
                // 底部棋盘格（验证像素级寻址正确）
                const bool chk = ((x / 40) ^ (y / 40)) & 1;
                r = g = b = chk ? 32 : 220;
            }
            // 每 80px 画一条暗网格线
            if ((x % 80) == 0 || (y % 80) == 0) { r /= 2; g /= 2; b /= 2; }
            const size_t o = (static_cast<size_t>(y) * W + x) * 4;
            img[o + 0] = r; img[o + 1] = g; img[o + 2] = b; img[o + 3] = 255;
        }
    }
    set_frame(img, W, H);
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

// =============================================================================
//  内置小游戏：独立线程 60fps 驱动，走已验证通的 framebuffer 链路
// =============================================================================
void MainWindow::start_minigame() {
    if (mg_running_.load()) return;
    // 停掉模拟器（避免两条线程抢 framebuffer）
    if (emu_ && emu_->running()) emu_->stop();
    minigame_.reset();
    mg_stop_.store(false);
    mg_running_.store(true);
    // 游戏期间收起日志 / 状态栏：它们是被父窗口整片刷新的子控件，
    // 留着就会在 60fps 重绘里一块亮一块黑（这才是「闪屏」最刺眼的那部分）。
    log_visible_ = false;
    if (hLog_)  ShowWindow(hLog_, SW_HIDE);
    if (hStat_) ShowWindow(hStat_, SW_HIDE);
    resize_children();
    SetWindowTextW(hwnd_, L"VESPERA INVADERS  ·  按 Enter 开始  ·  ←→/AD 移动  ·  空格/J 射击  ·  Esc 返回");

    mg_thread_ = std::thread([this]() {
        // 用steady_clock精确控制 60fps
        using clock = std::chrono::steady_clock;
        auto next = clock::now();
        const auto step = std::chrono::microseconds(16667); // ~60fps
        std::vector<u8> frame;
        u32 w = MiniGame::WIDTH, h = MiniGame::HEIGHT;
        while (!mg_stop_.load()) {
            minigame_.tick(frame, w, h);
            // set_frame 内部会 PostMessage(MSG_FRAME_READY) 触发重绘：
            // 一帧只画一次，GUI 线程不再有自己那套 16ms 定时器来抢节奏。
            set_frame(frame, w, h);
            next += step;
            auto now = clock::now();
            if (now < next) std::this_thread::sleep_until(next);
            else next = now;   // 落后太多则重置节奏
        }
    });
    VSR_INFO(GUI, "内置小游戏已启动 (60fps)");
}

void MainWindow::stop_minigame() {
    if (!mg_running_.load()) return;
    mg_stop_.store(true);
    mg_running_.store(false);
    if (mg_thread_.joinable()) mg_thread_.join();
    if (hwnd_) {
        // 还原日志 / 状态栏
        log_visible_ = true;
        if (hLog_)  { ShowWindow(hLog_, SW_SHOW); }
        if (hStat_) { ShowWindow(hStat_, SW_SHOW); }
        resize_children();
        release_back_buffer();
        InvalidateRect(hwnd_, nullptr, FALSE);
        SetWindowTextW(hwnd_, L"VESPERA — PS2 模拟器  |  把 ISO 拖到这里，或双击 ISO 直接运行");
    }
    VSR_INFO(GUI, "内置小游戏已停止");
}

// =============================================================================
//  消息循环
// =============================================================================
int MainWindow::message_loop() {
    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (msg.message == WM_KEYDOWN && (GetKeyState(VK_CONTROL) & 0x8000) && msg.wParam == 'O') {
            on_command(IDM_OPEN);
            continue;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return static_cast<int>(msg.wParam);
}

LRESULT CALLBACK MainWindow::WndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (g_self && g_self->hwnd() == h) return g_self->handle(m, w, l);
    return DefWindowProcW(h, m, w, l);
}

LRESULT MainWindow::handle(UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_DROPFILES:  on_drop(wp); return 0;
    case WM_KEYDOWN:    on_key(wp, true);  return 0;
    case WM_KEYUP:      on_key(wp, false); return 0;
    case WM_COMMAND:    on_command(LOWORD(wp)); return 0;
    case WM_TIMER:      on_timer(wp); return 0;
    case WM_SIZE:       resize_children(); return 0;
    case WM_PAINT:      on_paint(); return 0;
    case WM_ERASEBKGND: return 1;   // 自己画，避免闪烁
    case MSG_FRAME_READY: {         // 新帧就绪：只失效视频区，不动子控件
        frame_posted_.store(false);
        const RECT vr = video_rect();
        InvalidateRect(hwnd_, &vr, FALSE);
        return 0;
    }
    case MSG_WAVE_DONE: {
        auto* hdr = reinterpret_cast<WAVEHDR*>(lp);
        fill_audio_buffer(hWave_, hdr);
        return 0;
    }
    case WM_DESTROY:
        destroy();
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd_, msg, wp, lp);
}

// =============================================================================
//  布局
// =============================================================================
void MainWindow::resize_children() {
    if (!hwnd_) return;
    RECT rc{};
    GetClientRect(hwnd_, &rc);
    const int Wd = rc.right - rc.left, H = rc.bottom - rc.top;
    const int statH = 22;
    const int logH  = log_visible_ ? 180 : 0;
    if (hStat_) MoveWindow(hStat_, 0, H - statH, Wd, statH, TRUE);
    if (hLog_ && log_visible_)
        MoveWindow(hLog_, 0, H - statH - logH, Wd, logH, TRUE);
    else if (hLog_)
        ShowWindow(hLog_, SW_HIDE);
    if (log_visible_ && hLog_) ShowWindow(hLog_, SW_SHOW);
}

// =============================================================================
//  on_drop() —— 拖拽 ISO（DragQueryFileW，中文路径 OK）
// =============================================================================
void MainWindow::on_drop(WPARAM wp) {
    HDROP hDrop = reinterpret_cast<HDROP>(wp);
    UINT n = DragQueryFileW(hDrop, 0xFFFFFFFF, nullptr, 0);
    std::wstring first;
    for (UINT i = 0; i < n; ++i) {
        const UINT len = DragQueryFileW(hDrop, i, nullptr, 0);
        std::wstring p(len + 1, L'\0');
        DragQueryFileW(hDrop, i, p.data(), len + 1);
        p.resize(len);
        std::wstring ext = (p.size() >= 4) ? p.substr(p.size() - 4) : L"";
        for (auto& c : ext) c = static_cast<wchar_t>(towlower(c));
        if (ext == L".iso") { first = p; break; }
    }
    DragFinish(hDrop);
    if (!first.empty()) {
        const std::string path = wide_to_utf8(first);
        VSR_INFO(GUI, "拖放 ISO: %s", path.c_str());
        open_iso(path);
    } else {
        MessageBoxW(hwnd_, L"请拖入 .iso 文件", L"VESPERA", MB_OK | MB_ICONINFORMATION);
    }
}

// =============================================================================
//  open_iso() —— 双击 / 拖放 / 菜单最终都到这里
// =============================================================================
void MainWindow::open_iso(const std::string& path) {
    if (!emu_) return;
    emu_->load_bios();   // 内部有去重/重复检查（重复调用无害）

    if (!emu_->mount_iso(path)) {
        const std::string msg = "无法打开 ISO：\n" + path +
            "\n\n请确认是有效的 PS2 镜像（ISO9660）。";
        MessageBoxW(hwnd_, W(msg).c_str(), L"VESPERA — ISO 错误", MB_OK | MB_ICONERROR);
        return;
    }
    iso_arg_ = path;
    SetWindowTextW(hwnd_, W(std::string("VESPERA — ") + path).c_str());
    VSR_INFO(GUI, "ISO 已装载，开始仿真: %s", path.c_str());
    emu_->start();
}

// =============================================================================
//  键盘
// =============================================================================
void MainWindow::on_key(WPARAM wp, bool down) {
    // 按键设置对话框打开时，按键不转发给游戏（避免改绑时角色乱动）
    if (km_dlg_) return;
    // 内置小游戏模式：键位直接喂给小游戏，不转发给模拟器
    if (mg_running_.load()) {
        switch (wp) {
        case VK_LEFT: case 'A': case 'a': minigame_.set_key_left(down);  return;
        case VK_RIGHT: case 'D': case 'd': minigame_.set_key_right(down); return;
        case VK_SPACE: case 'J': case 'j': case 'X': case 'x': minigame_.set_key_fire(down); return;
        case VK_RETURN: minigame_.set_key_start(down); return;
        case 'P': case 'p': if (down) minigame_.toggle_pause(); return;
        case VK_ESCAPE: if (down) stop_minigame(); return;
        }
        return;
    }
    if (down && wp == VK_F9) { on_command(IDM_MINIGAME); return; }
    if (down && wp == VK_SPACE) { on_command(IDM_PAUSE); return; }
    if (down && wp == VK_F5)    { on_command(IDM_RESET); return; }
    if (down && wp == VK_F2)    { on_command(IDM_LOG);   return; }
    if (down && wp == VK_F1)    { show_about(); return; }
    if (down && wp == VK_RETURN && (GetKeyState(VK_MENU) & 0x8000)) {
        on_command(IDM_FULLSCREEN); return;
    }
    if (emu_) {
        if (down) emu_->key_down(static_cast<u32>(wp));
        else      emu_->key_up(static_cast<u32>(wp));
    }
}

// =============================================================================
//  菜单命令
// =============================================================================
void MainWindow::on_command(WPARAM wp) {
    switch (wp) {
    case IDM_OPEN: {
        OPENFILENAMEW ofn{};
        wchar_t buf[MAX_PATH] = {0};
        ofn.lStructSize = sizeof(ofn);
        ofn.hwndOwner = hwnd_;
        ofn.lpstrFilter = L"PS2 镜像 (*.iso)\0*.iso\0所有文件 (*.*)\0*.*\0\0";
        ofn.lpstrFile = buf;
        ofn.nMaxFile = MAX_PATH;
        ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
        ofn.lpstrTitle = L"选择 PS2 ISO 镜像";
        if (GetOpenFileNameW(&ofn)) open_iso(wide_to_utf8(buf));
        break;
    }
    case IDM_BIOS:
        pick_and_install_bios();
        break;
    case IDM_BIOS_DIR:
        open_bios_folder();
        break;
    case IDM_MC_IMPORT:
        import_memcard_dialog();
        break;
    case IDM_MC_EXPORT:
        export_memcard_dialog();
        break;
    case IDM_MC_DIR:
        open_memcard_folder();
        break;
    case IDM_CHEAT_IMPORT:
        import_cheat_dialog();
        break;
    case IDM_CHEAT_TOGGLE:
        toggle_cheats();
        break;
    case IDM_CHEAT_CLEAR:
        clear_cheats();
        break;
    case IDM_MINIGAME:
        if (mg_running_.load()) stop_minigame();
        else start_minigame();
        break;
    case IDM_EXIT:
        DestroyWindow(hwnd_);
        break;
    case IDM_PAUSE:
        if (emu_) {
            if (emu_->paused()) emu_->resume(); else emu_->pause();
        }
        break;
    case IDM_RESET:
        if (emu_ && !iso_arg_.empty()) {
            emu_->stop();
            emu_->start();
        }
        break;
    case IDM_LOG:
        log_visible_ = !log_visible_;
        resize_children();
        break;
    case IDM_FULLSCREEN: {
        fullscreen_ = !fullscreen_;
        if (fullscreen_) {
            GetWindowPlacement(hwnd_, &saved_place_);
            SetWindowLongW(hwnd_, GWL_STYLE, WS_POPUP | WS_VISIBLE);
            ShowWindow(hwnd_, SW_MAXIMIZE);
        } else {
            SetWindowLongW(hwnd_, GWL_STYLE, WS_OVERLAPPEDWINDOW | WS_VISIBLE);
            SetWindowPlacement(hwnd_, &saved_place_);
        }
        resize_children();
        break;
    }
    case IDM_ABOUT:
        show_about();
        break;
    case IDM_KEYMAP:
        show_keymap_dialog();
        break;
    case IDM_ASSOC: {
        wchar_t exe[MAX_PATH] = {0};
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        if (register_iso_file_association(wide_to_utf8(exe)))
            MessageBoxW(hwnd_, L"已关联 .iso 文件。\n现在双击任意 ISO 即可直接用 VESPERA 运行。",
                        L"VESPERA", MB_OK | MB_ICONINFORMATION);
        else
            MessageBoxW(hwnd_, L"关联失败，请用管理员权限重试。", L"VESPERA", MB_OK | MB_ICONWARNING);
        break;
    }
    case IDM_UNASSOC: {
        if (unregister_iso_file_association())
            MessageBoxW(hwnd_, L"已取消 .iso 关联。\n双击 ISO 将恢复为系统原来的打开方式。",
                        L"VESPERA", MB_OK | MB_ICONINFORMATION);
        else
            MessageBoxW(hwnd_, L"取消关联失败。", L"VESPERA", MB_OK | MB_ICONWARNING);
        break;
    }
    }
}

// =============================================================================
//  帧回调：只存数据，不碰 GDI
// =============================================================================
void MainWindow::set_frame(const std::vector<u8>& rgba, u32 w, u32 h) {
    if (w == 0 || h == 0) return;
    const size_t n = static_cast<size_t>(w) * h;
    if (rgba.size() < n * 4) return;
    {
        std::lock_guard<std::mutex> lk(frame_mutex_);
        frame_bgra_.resize(n * 4);
        for (size_t i = 0; i < n; ++i) {
            frame_bgra_[i * 4 + 0] = rgba[i * 4 + 2];   // B
            frame_bgra_[i * 4 + 1] = rgba[i * 4 + 1];   // G
            frame_bgra_[i * 4 + 2] = rgba[i * 4 + 0];   // R
            frame_bgra_[i * 4 + 3] = 255;
        }
        frame_w_ = w; frame_h_ = h;
        has_frame_ = true;
        frame_dirty_ = true;
    }
    // Coalesce repaint requests: at most one pending message in flight.
    if (hwnd_ && !frame_posted_.exchange(true))
        PostMessageW(hwnd_, MSG_FRAME_READY, 0, 0);
}



// =============================================================================
//  离屏缓冲（双缓冲）：窗口大小变了就重建，其余时间复用
// =============================================================================
void MainWindow::release_back_buffer() {
    if (mem_dc_) {
        if (mem_old_) SelectObject(mem_dc_, mem_old_);
        if (mem_bmp_) DeleteObject(mem_bmp_);
        DeleteDC(mem_dc_);
    }
    mem_dc_ = nullptr; mem_bmp_ = nullptr; mem_old_ = nullptr; mem_pix_ = nullptr;
    mem_w_ = mem_h_ = 0;
}

void MainWindow::ensure_back_buffer(HDC ref, int w, int h) {
    if (mem_dc_ && w == mem_w_ && h == mem_h_) return;
    release_back_buffer();
    if (w <= 0 || h <= 0) return;
    mem_dc_ = CreateCompatibleDC(ref);
    if (!mem_dc_) return;

    BITMAPINFO bi{};
    bi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth       = w;
    bi.bmiHeader.biHeight      = -h;      // top-down
    bi.bmiHeader.biPlanes      = 1;
    bi.bmiHeader.biBitCount    = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    mem_bmp_ = CreateDIBSection(mem_dc_, &bi, DIB_RGB_COLORS, &mem_pix_, nullptr, 0);
    if (!mem_bmp_) { DeleteDC(mem_dc_); mem_dc_ = nullptr; return; }
    mem_old_ = static_cast<HBITMAP>(SelectObject(mem_dc_, mem_bmp_));
    mem_w_ = w; mem_h_ = h;
    // Nearest-neighbour scaling: integer-crisp pixels and far cheaper than
    // HALFTONE, which is what made the paint fall behind the 60fps producer.
    SetStretchBltMode(mem_dc_, COLORONCOLOR);
}

RECT MainWindow::video_rect() const {
    RECT rc{};
    if (hwnd_) GetClientRect(hwnd_, &rc);
    const int statH = 22;
    const int logH  = log_visible_ ? 180 : 0;
    RECT vr{ 0, 0, rc.right, rc.bottom - statH - logH };
    if (vr.bottom < 0) vr.bottom = 0;
    return vr;
}

// =============================================================================
//  on_paint() —— 先在离屏缓冲合成整帧，再一次 BitBlt 上屏
// =============================================================================
void MainWindow::on_paint() {
    PAINTSTRUCT ps;
    HDC hdc = BeginPaint(hwnd_, &ps);
    const RECT vr_rc = video_rect();
    const int Wd = vr_rc.right, viewH = vr_rc.bottom;
    if (Wd <= 0 || viewH <= 0) { EndPaint(hwnd_, &ps); return; }

    ensure_back_buffer(hdc, Wd, viewH);
    if (!mem_dc_) { EndPaint(hwnd_, &ps); return; }

    // 1) 离屏铺黑底（这一步在内存里，屏幕上看不到）
    FillRect(mem_dc_, &vr_rc, reinterpret_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));

    {
        std::lock_guard<std::mutex> lk(frame_mutex_);
        if (has_frame_ && !frame_bgra_.empty() && frame_w_ && frame_h_) {
            int dw = Wd, dh = viewH;
            const double ar = static_cast<double>(frame_w_) / frame_h_;
            if (static_cast<double>(Wd) / viewH > ar) {
                dh = viewH; dw = static_cast<int>(viewH * ar);
            } else {
                dw = Wd; dh = static_cast<int>(Wd / ar);
            }
            const int dx = (Wd - dw) / 2, dy = (viewH - dh) / 2;

            BITMAPINFOHEADER bih{};
            bih.biSize = sizeof(bih);
            bih.biWidth  = static_cast<LONG>(frame_w_);
            bih.biHeight = -static_cast<LONG>(frame_h_);
            bih.biPlanes = 1;
            bih.biBitCount = 32;
            bih.biCompression = BI_RGB;
            BITMAPINFO bi{};
            bi.bmiHeader = bih;

            StretchDIBits(mem_dc_, dx, dy, dw, dh,
                          0, 0, frame_w_, frame_h_,
                          frame_bgra_.data(), &bi, DIB_RGB_COLORS, SRCCOPY);
            frame_dirty_ = false;
        } else {
            SetTextColor(mem_dc_, RGB(120, 200, 255));
            SetBkMode(mem_dc_, TRANSPARENT);
            const wchar_t* tip =
                L"VESPERA  ·  PS2 模拟器\n\n"
                L"把 .iso 拖进这个窗口，或菜单 文件→打开 ISO\n"
                L"也可以点 文件→关联 .iso，之后双击 ISO 直接运行\n\n"
                L"BIOS 放到程序目录的 bios\\ 文件夹（2MB / 4MB 均可）\n\n"
                L"★ 想立刻玩一把：按 F9 或 控制→玩内置小游戏 ★\n"
                L"   （太空射击 · Enter 开始 · 方向键/AD 移动 · 空格/J 射击）\n\n"
                L"按键：方向键/WASD  ·  J K L I = □×○△  ·  Enter=Start  ·  Space=暂停";
            RECT tr = { 40, 60, Wd - 40, viewH - 20 };
            DrawTextW(mem_dc_, tip, -1, &tr, DT_LEFT | DT_TOP | DT_NOPREFIX);
        }
    }

    // 3) 一次性上屏：屏幕上永远不会出现半帧或中间黑底
    BitBlt(hdc, 0, 0, Wd, viewH, mem_dc_, 0, 0, SRCCOPY);
    EndPaint(hwnd_, &ps);

    // 绘制期间又来了新帧：再挂一个重绘请求（仍然只挂一个）
    bool again = false;
    { std::lock_guard<std::mutex> lk(frame_mutex_); again = frame_dirty_; }
    if (again && !frame_posted_.exchange(true))
        PostMessageW(hwnd_, MSG_FRAME_READY, 0, 0);
}

// =============================================================================
//  on_timer() —— 刷新状态栏、日志、重绘
// =============================================================================
void MainWindow::on_timer(WPARAM wp) {
    // 小游戏重绘已改为「产一帧 -> 发一条消息」，这里不再有 16ms 定时器分支，
    // 避免两套 60Hz 时钟相互追尾造成撕裂/抖动。
    (void)wp;
    if (hStat_ && emu_) {
        SetWindowTextW(hStat_, W(emu_->status_line()).c_str());
    }
    if (log_visible_ && hLog_) {
        auto lines = Logger::instance().tail(20);
        static size_t last_count = 0;
        if (lines.size() != last_count) {
            last_count = lines.size();
            std::string all;
            for (const auto& l : lines) all += l + "\r\n";
            SetWindowTextW(hLog_, W(all).c_str());
            SendMessageW(hLog_, WM_VSCROLL, SB_BOTTOM, 0);
        }
    }
    bool dirty = false;
    { std::lock_guard<std::mutex> lk(frame_mutex_); dirty = frame_dirty_; }
    if (dirty) {
        const RECT vr = video_rect();
        InvalidateRect(hwnd_, &vr, FALSE);
    }
}

// =============================================================================
//  音频（waveOut 双缓冲）
// =============================================================================
bool MainWindow::init_audio() {
    if (!emu_) return false;
    WAVEFORMATEX wfx{};
    wfx.wFormatTag      = WAVE_FORMAT_PCM;
    wfx.nChannels       = 2;
    wfx.nSamplesPerSec  = 48000;
    wfx.wBitsPerSample  = 16;
    wfx.nBlockAlign     = 4;
    wfx.nAvgBytesPerSec = 48000 * 4;

    MMRESULT r = waveOutOpen(&hWave_, WAVE_MAPPER, &wfx,
                             reinterpret_cast<DWORD_PTR>(wave_callback),
                             reinterpret_cast<DWORD_PTR>(this),
                             CALLBACK_FUNCTION);
    if (r != MMSYSERR_NOERROR) {
        VSR_WARN(GUI, "waveOut 打开失败 (%u)，音频关闭", r);
        hWave_ = nullptr;
        return false;
    }
    for (int i = 0; i < 2; ++i) {
        audioBuf_[i].assign(AUDIO_SAMPLES * 2, 0);
        waveHdr_[i].lpData = reinterpret_cast<LPSTR>(audioBuf_[i].data());
        waveHdr_[i].dwBufferLength = static_cast<DWORD>(audioBuf_[i].size() * sizeof(s16));
        waveHdr_[i].dwFlags = 0;
        waveOutPrepareHeader(hWave_, &waveHdr_[i], sizeof(WAVEHDR));
        waveOutWrite(hWave_, &waveHdr_[i], sizeof(WAVEHDR));
    }
    audio_ready_ = true;
    VSR_INFO(GUI, "音频输出就绪: 48kHz / 16bit / 立体声 / 双缓冲");
    return true;
}

void CALLBACK MainWindow::wave_callback(HWAVEOUT hwo, UINT msg, DWORD_PTR instance,
                                        DWORD_PTR p1, DWORD_PTR p2) {
    (void)hwo; (void)p2;
    if (msg != WOM_DONE) return;
    auto* self = reinterpret_cast<MainWindow*>(instance);
    auto* hdr  = reinterpret_cast<WAVEHDR*>(p1);
    if (self && self->hwnd_ && hdr)
        PostMessageW(self->hwnd_, MSG_WAVE_DONE, 0, reinterpret_cast<LPARAM>(hdr));
}

void MainWindow::fill_audio_buffer(HWAVEOUT, WAVEHDR* hdr) {
    if (!hdr || !emu_ || !audio_ready_ || !hWave_) return;
    const u32 samples = static_cast<u32>(hdr->dwBufferLength / sizeof(s16));
    auto* dst = reinterpret_cast<s16*>(hdr->lpData);
    const u32 got = emu_->pull_audio(dst, samples);
    for (u32 i = got; i < samples; ++i) dst[i] = 0;
    hdr->dwFlags &= ~WHDR_DONE;
    waveOutWrite(hWave_, hdr, sizeof(WAVEHDR));
}

void MainWindow::shutdown_audio() {
    if (hWave_) {
        waveOutReset(hWave_);
        for (int i = 0; i < 2; ++i)
            waveOutUnprepareHeader(hWave_, &waveHdr_[i], sizeof(WAVEHDR));
        waveOutClose(hWave_);
        hWave_ = nullptr;
    }
    audio_ready_ = false;
}

// =============================================================================
//  关于 / 帮助
// =============================================================================
void MainWindow::show_about() {
    const wchar_t* about =
        L"VESPERA — 从零自研的 PlayStation 2 模拟器\n\n"
        L"模块：EE(R5900) / VU0,VU1 / GS(软件光栅) / IOP(R3000A)\n"
        L"      CDVD(ISO9660) / SPU2(ADPCM) / 记忆卡 / 手柄 / SIF / DMAC\n\n"
        L"用法：双击 ISO 或拖放到窗口即可运行，无需配置。\n"
        L"日志：%APPDATA%\\Vespera\\logs\\\n"
        L"按键：方向键 / WASD，J K L I = □ × ○ △，Enter=Start，Space=暂停\n\n"
        L"完全独立实现，未复用任何现有模拟器内核源码。";
    MessageBoxW(hwnd_, about, L"关于 VESPERA", MB_OK | MB_ICONINFORMATION);
}

void MainWindow::show_no_bios_help() {
    const std::string d = emu_ ? emu_->config().bios_dir : ".\\bios\\";
    const std::string msg =
        "没找到 PS2 BIOS。\n\n请把 BIOS 文件（2MB 或 4MB，例如 scph10000.bin）放到：\n" + d +
        "\n\n或者用菜单「文件 → 设置 PS2 BIOS 文件...」直接选择文件。\n\n"
        "BIOS 只用于引导，模拟器本身不含任何 BIOS 内容。";
    MessageBoxW(hwnd_, W(msg).c_str(), L"VESPERA — 缺少 BIOS", MB_OK | MB_ICONWARNING);
}

// =============================================================================
//  BIOS setup
//  A first-time user has no idea where a BIOS dump is supposed to live, so the
//  startup path asks for the file instead of just reporting it missing.
//  The picked file is copied into <exe>\bios\bios.bin (a name the search list
//  already accepts), which keeps the emulator "green"/portable.
// =============================================================================
static long long bios_file_size(const std::string& path) {
    std::FILE* f = fopen_utf8(path, "rb");
    if (!f) return -1;
    std::fseek(f, 0, SEEK_END);
    const long long sz = static_cast<long long>(std::ftell(f));
    std::fclose(f);
    return sz;
}

static std::string file_name_only(const std::string& p) {
    const size_t sep = p.find_last_of("\\/");
    return sep == std::string::npos ? p : p.substr(sep + 1);
}

static bool bios_size_ok(long long sz) {
    return sz == 2LL * 1024 * 1024 || sz == 4LL * 1024 * 1024;
}

// MessageBox does not wrap long paths, so break them on separators first.
static std::string wrap_path(const std::string& s, size_t n = 52) {
    std::string out;
    size_t i = 0;
    while (i < s.size()) {
        size_t take = std::min(n, s.size() - i);
        if (i + take < s.size()) {
            const size_t sep = s.rfind('\\', i + take);
            if (sep != std::string::npos && sep + 1 > i) take = sep + 1 - i;
        }
        out += s.substr(i, take);
        i += take;
        if (i < s.size()) out += '\n';
    }
    return out;
}

bool MainWindow::prompt_bios_on_startup() {
    if (!emu_) return false;
    if (emu_->config().find_bios()) {      // already installed from an earlier run
        emu_->load_bios();
        return true;
    }

    const std::wstring text =
        L"需要 PS2 BIOS\n"
        L"才能引导游戏。\n\n"
        L"模拟器不含 BIOS，\n"
        L"请自备 2MB / 4MB\n"
        L"的 .bin 或 .rom。\n\n"
        L"现在就选择吗？\n\n"
        L"选「否」也行，\n"
        L"之后在「文件 →\n"
        L"设置 PS2 BIOS」\n"
        L"里添加。";
    const int r = MessageBoxW(hwnd_, text.c_str(),
                              L"VESPERA — 首次运行",
                              MB_YESNO | MB_ICONINFORMATION | MB_DEFBUTTON1);
    if (r == IDYES) {
        if (pick_and_install_bios()) return true;
        show_no_bios_help();
        return false;
    }
    VSR_INFO(GUI, "用户跳过了 BIOS 设置，可在菜单里随时添加");
    return false;
}

bool MainWindow::pick_and_install_bios() {
    if (!emu_) return false;

    OPENFILENAMEW ofn{};
    wchar_t buf[MAX_PATH] = {0};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = hwnd_;
    ofn.lpstrFilter = L"PS2 BIOS 镜像 (*.bin;*.rom)\0*.bin;*.rom\0所有文件 (*.*)\0*.*\0\0";
    ofn.lpstrFile = buf;
    ofn.nMaxFile = MAX_PATH;
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_HIDEREADONLY;
    ofn.lpstrTitle = L"选择 PS2 BIOS 文件（2MB 或 4MB）";
    if (!GetOpenFileNameW(&ofn)) return false;

    const std::string src = wide_to_utf8(buf);
    const long long sz = bios_file_size(src);
    if (!bios_size_ok(sz)) {
        std::string msg;
        if (sz < 0) {
            msg = "无法读取文件：\n" + wrap_path(src);
        } else {
            char num[128];
            std::snprintf(num, sizeof(num), "大小：%lld 字节（%.2f MB）\n\n",
                          sz, static_cast<double>(sz) / (1024.0 * 1024.0));
            msg = std::string("这不是有效的 PS2 BIOS。\n\n") + num +
                  "必须是 2MB 或 4MB。\n\n文件：" + file_name_only(src);
        }
        MessageBoxW(hwnd_, W(msg).c_str(),
                    L"VESPERA — BIOS 文件无效", MB_OK | MB_ICONERROR);
        VSR_ERROR(GUI, "BIOS 尺寸无效: %s (%lld)", src.c_str(), sz);
        return false;
    }

    // Copy into the portable bios folder unless the user already put it there.
    const std::string dir = emu_->config().bios_dir;
    const std::string dst = dir + "bios.bin";
    create_dir_utf8(dir);
    std::wstring wsrc = utf8_to_wide(src), wdst = utf8_to_wide(dst);
    bool copied = false;
    if (wsrc != wdst) {
        copied = CopyFileW(wsrc.c_str(), wdst.c_str(), FALSE) != 0;
        if (!copied) {
            const std::string msg = "复制 BIOS 到模拟器目录失败。\n\n"
                "可以直接把文件放进「文件 → 打开 BIOS 文件夹」，\n"
                "或手动放到模拟器目录下的 bios\\ 里。";
            MessageBoxW(hwnd_, W(msg).c_str(), L"VESPERA — 复制失败", MB_OK | MB_ICONERROR);
            VSR_ERROR(GUI, "复制 BIOS 失败: %s -> %s", src.c_str(), dst.c_str());
            return false;
        }
    }

    if (!emu_->load_bios()) {
        MessageBoxW(hwnd_, L"BIOS 文件已就位，但装载失败，请查看日志。",
                    L"VESPERA — BIOS 装载失败", MB_OK | MB_ICONERROR);
        return false;
    }

    const std::string ok = "PS2 BIOS 已就绪。\n\n"
        "位置：模拟器目录\n"
        "      bios\\bios.bin\n"
        "大小：" + std::to_string(sz / (1024 * 1024)) + " MB\n\n"
        "以后可在「文件 →\n"
        "打开 BIOS 文件夹」\n"
        "里查看。";
    MessageBoxW(hwnd_, W(ok).c_str(), L"VESPERA — BIOS 设置完成",
                MB_OK | MB_ICONINFORMATION);
    VSR_INFO(GUI, "BIOS 已安装: %s (%lld 字节)", (copied ? dst : src).c_str(), sz);

    // If a game was already running without a BIOS, restart it now.
    if (emu_->running()) {
        emu_->stop();
        if (!iso_arg_.empty()) open_iso(iso_arg_);
    }
    return true;
}

void MainWindow::open_bios_folder() {
    if (!emu_) return;
    const std::string dir = emu_->config().bios_dir;
    create_dir_utf8(dir);
    const std::wstring wdir = utf8_to_wide(dir);
    const INT_PTR rc = reinterpret_cast<INT_PTR>(
        ShellExecuteW(nullptr, L"open", wdir.c_str(), nullptr, nullptr, SW_SHOWNORMAL));
    if (rc <= 32) {
        MessageBoxW(hwnd_, (L"无法打开文件夹：\n" + wdir).c_str(),
                    L"VESPERA", MB_OK | MB_ICONWARNING);
    } else {
        VSR_INFO(GUI, "打开 BIOS 目录: %s", dir.c_str());
    }
}

// =============================================================================
//  记忆卡存档导入 / 导出
//    网上下的「完美存档」几乎都是整张 8 MB 卡镜像（.ps2 / .mc2 / .mcd）。
//    导入 = 把这张镜像当成新的记忆卡；导出 = 把当前卡拷出去。
// =============================================================================
void MainWindow::import_memcard_dialog() {
    if (!emu_) return;

    const int ask = MessageBoxW(hwnd_,
        L"导入记忆卡存档\n\n"
        L"网上下的完美存档一般是\n"
        L"8 MB 的卡镜像文件，\n"
        L"扩展名 .ps2 / .mc2 / .mcd。\n\n"
        L"导入会替换当前记忆卡\n"
        L"里的全部存档，\n"
        L"旧卡自动备份成 .bak。\n\n"
        L"继续吗？",
        L"VESPERA — 导入记忆卡",
        MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON1);
    if (ask != IDYES) return;

    OPENFILENAMEW ofn{};
    wchar_t buf[MAX_PATH] = {0};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner   = hwnd_;
    ofn.lpstrFilter = L"记忆卡镜像 (*.ps2;*.mc2;*.mcd;*.bin)\0*.ps2;*.mc2;*.mcd;*.bin\0所有文件 (*.*)\0*.*\0\0";
    ofn.lpstrFile   = buf;
    ofn.nMaxFile    = MAX_PATH;
    ofn.Flags       = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_HIDEREADONLY;
    ofn.lpstrTitle  = L"选择要导入的记忆卡存档（8 MB 镜像）";
    if (!GetOpenFileNameW(&ofn)) return;

    const std::string src  = wide_to_utf8(buf);
    const long long   size = bios_file_size(src);
    const bool was_running = emu_->running();

    std::string err;
    if (!emu_->import_memcard(0, src, &err)) {
        std::string msg = "导入失败。\n\n";
        if (size >= 0) {
            char num[128];
            std::snprintf(num, sizeof(num), "文件大小：%.1f MB\n",
                          static_cast<double>(size) / (1024.0 * 1024.0));
            msg += num;
        }
        msg += "原因：" + err + "\n\n";
        msg += "需要的是一整张 8 MB\n记忆卡镜像（.ps2 / .mc2）。\n"
               "只含单个存档的 .psu /\n.mcs 文件暂时不支持。";
        MessageBoxW(hwnd_, W(msg).c_str(), L"VESPERA — 导入失败", MB_OK | MB_ICONERROR);
        return;
    }

    std::string ok = "记忆卡存档已导入。\n\n文件：\n" + wrap_path(file_name_only(src)) + "\n\n";
    if (was_running) ok += "游戏已自动重启，\n进游戏就能读到存档。\n\n";
    else ok += "启动游戏后即可\n读到下载来的存档。\n\n";
    ok += "旧卡备份：\nVesperaCard0.mc2.bak\n"
          "（在 data\\memcards\\ 里）";
    MessageBoxW(hwnd_, W(ok).c_str(), L"VESPERA — 导入完成", MB_OK | MB_ICONINFORMATION);
}

void MainWindow::export_memcard_dialog() {
    if (!emu_) return;

    const std::string dir = emu_->config().data_dir + "memcards\\";
    create_dir_utf8(dir);

    OPENFILENAMEW ofn{};
    wchar_t buf[MAX_PATH] = {0};
    std::wcsncpy(buf, L"VesperaCard0.mc2", MAX_PATH - 1);
    const std::wstring wdir = utf8_to_wide(dir);
    ofn.lStructSize     = sizeof(ofn);
    ofn.hwndOwner       = hwnd_;
    ofn.lpstrFilter     = L"记忆卡镜像 (*.mc2)\0*.mc2\0PS2 卡镜像 (*.ps2)\0*.ps2\0所有文件 (*.*)\0*.*\0\0";
    ofn.lpstrFile       = buf;
    ofn.nMaxFile        = MAX_PATH;
    ofn.lpstrInitialDir = wdir.c_str();
    ofn.lpstrDefExt     = L"mc2";
    ofn.Flags           = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST;
    ofn.lpstrTitle      = L"把当前记忆卡导出为文件";
    if (!GetSaveFileNameW(&ofn)) return;

    const std::string dst = wide_to_utf8(buf);
    std::string err;
    if (!emu_->export_memcard(0, dst, &err)) {
        MessageBoxW(hwnd_, (L"导出失败：" + W(err)).c_str(),
                    L"VESPERA — 导出失败", MB_OK | MB_ICONERROR);
        return;
    }
    const std::string ok = "记忆卡已导出。\n\n文件：\n" + wrap_path(file_name_only(dst)) +
        "\n\n可以拷给别人，\n或用「导入记忆卡存档」\n随时装回来。";
    MessageBoxW(hwnd_, W(ok).c_str(), L"VESPERA — 导出完成", MB_OK | MB_ICONINFORMATION);
}

void MainWindow::open_memcard_folder() {
    if (!emu_) return;
    const std::string dir = emu_->config().data_dir + "memcards\\";
    create_dir_utf8(dir);
    const std::wstring wdir = utf8_to_wide(dir);
    const INT_PTR rc = reinterpret_cast<INT_PTR>(
        ShellExecuteW(nullptr, L"open", wdir.c_str(), nullptr, nullptr, SW_SHOWNORMAL));
    if (rc <= 32) {
        MessageBoxW(hwnd_, (L"无法打开文件夹：\n" + wdir).c_str(),
                    L"VESPERA", MB_OK | MB_ICONWARNING);
    } else {
        VSR_INFO(GUI, "打开记忆卡目录: %s", dir.c_str());
    }
}

// =============================================================================
//  金手指（.pnach 作弊码）
//    导入后把码写进 EE 主内存，每帧重写一次 => 一直生效。
// =============================================================================
void MainWindow::import_cheat_dialog() {
    if (!emu_) return;

    OPENFILENAMEW ofn{};
    wchar_t buf[MAX_PATH] = {0};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner   = hwnd_;
    ofn.lpstrFilter = L"金手指文件 (*.pnach)\0*.pnach\0文本文件 (*.txt)\0*.txt\0所有文件 (*.*)\0*.*\0\0";
    ofn.lpstrFile   = buf;
    ofn.nMaxFile    = MAX_PATH;
    ofn.Flags       = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_HIDEREADONLY;
    ofn.lpstrTitle  = L"选择金手指文件（PCSX2 的 .pnach）";
    if (!GetOpenFileNameW(&ofn)) return;

    const std::string src = wide_to_utf8(buf);
    std::string err;
    if (!emu_->import_cheats(src, &err)) {
        const std::string msg = "导入失败。\n\n原因：" + err +
            "\n\n支持 PCSX2 的 .pnach\n文本格式，例如：\n"
            "patch=1,EE,204A5F70,\nword,000F423F\n\n"
            "条件码(joker)和\n.max 加密格式暂不支持。";
        MessageBoxW(hwnd_, W(msg).c_str(), L"VESPERA — 金手指导入失败", MB_OK | MB_ICONERROR);
        return;
    }

    if (hCtrlMenu_) {
        CheckMenuItem(hCtrlMenu_, IDM_CHEAT_TOGGLE, MF_BYCOMMAND | MF_CHECKED);
        EnableMenuItem(hCtrlMenu_, IDM_CHEAT_CLEAR, MF_BYCOMMAND | MF_ENABLED);
    }

    char num[64];
    std::snprintf(num, sizeof(num), "%u", emu_->cheat_count());
    std::string ok = "金手指已导入并开启。\n\n";
    if (!emu_->cheat_title().empty())
        ok += "游戏名：\n" + wrap_path(emu_->cheat_title()) + "\n\n";
    ok += std::string("生效条数：") + num + "\n\n"
          "码已经写进模拟器内存，\n每帧都会重新写一次。\n"
          "下次启动会自动装回来。";
    MessageBoxW(hwnd_, W(ok).c_str(), L"VESPERA — 金手指已导入", MB_OK | MB_ICONINFORMATION);
}

void MainWindow::toggle_cheats() {
    if (!emu_) return;
    if (emu_->cheat_count() == 0) {
        MessageBoxW(hwnd_,
            L"还没有金手指文件。\n\n"
            L"先用「控制 →\n"
            L"导入金手指 .pnach」\n"
            L"导入一个，\n"
            L"再回来开关。",
            L"VESPERA — 金手指", MB_OK | MB_ICONINFORMATION);
        return;
    }
    const bool on = !emu_->cheats_enabled();
    emu_->set_cheats_enabled(on);
    if (hCtrlMenu_)
        CheckMenuItem(hCtrlMenu_, IDM_CHEAT_TOGGLE,
                      MF_BYCOMMAND | (on ? MF_CHECKED : MF_UNCHECKED));

    char num[64];
    std::snprintf(num, sizeof(num), "%u", emu_->cheat_count());
    std::string msg = on ? "金手指已开启。\n\n条数：" : "金手指已关闭。\n\n条数：";
    msg += num;
    MessageBoxW(hwnd_, W(msg).c_str(),
                L"VESPERA — 金手指", MB_OK | MB_ICONINFORMATION);
}

void MainWindow::clear_cheats() {
    if (!emu_) return;
    if (emu_->cheat_count() == 0) return;
    const int r = MessageBoxW(hwnd_,
        L"清空当前金手指？\n\n"
        L"内存里的码会消失，\n"
        L"下次启动不再自动加载。\n"
        L"（data\\cheats\\ 里的\n"
        L"文件不会删）",
        L"VESPERA — 清空金手指",
        MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2);
    if (r != IDYES) return;
    emu_->clear_cheats();
    if (hCtrlMenu_) {
        CheckMenuItem(hCtrlMenu_, IDM_CHEAT_TOGGLE, MF_BYCOMMAND | MF_UNCHECKED);
        EnableMenuItem(hCtrlMenu_, IDM_CHEAT_CLEAR, MF_BYCOMMAND | MF_GRAYED);
    }
    VSR_INFO(GUI, "金手指已清空");
}

void MainWindow::destroy() {
    stop_minigame();   // 先停游戏线程（它可能在刷 framebuffer）
    shutdown_audio();
    release_back_buffer();
    if (hwnd_) {
        KillTimer(hwnd_, TIMER_ID);
        DragAcceptFiles(hwnd_, FALSE);
    }
    if (emu_) emu_->stop();
    hwnd_ = nullptr;
    g_self = nullptr;
}

// =============================================================================
//  注册表关联 .iso（W 版，HKCU，无需管理员）
// =============================================================================
bool register_iso_file_association(const std::string& exe_path) {
    auto set = [&](const wchar_t* sub, const wchar_t* name, const std::wstring& value) -> bool {
        HKEY k = nullptr;
        if (RegCreateKeyExW(HKEY_CURRENT_USER, sub, 0, nullptr, 0, KEY_ALL_ACCESS, nullptr, &k, nullptr) != ERROR_SUCCESS)
            return false;
        const LONG r = RegSetValueExW(k, name, 0, REG_SZ,
            reinterpret_cast<const BYTE*>(value.c_str()),
            static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t)));
        RegCloseKey(k);
        return r == ERROR_SUCCESS;
    };
    const std::wstring wexe = utf8_to_wide(exe_path);
    set(L"Software\\Classes\\Vespera.ISO", nullptr, L"VESPERA PS2 光盘镜像");
    const std::wstring cmd = L"\"" + wexe + L"\" \"%1\"";
    set(L"Software\\Classes\\Vespera.ISO\\shell\\open\\command", nullptr, cmd);
    set(L"Software\\Classes\\Vespera.ISO\\DefaultIcon", nullptr, wexe + L",0");
    const bool ok = set(L"Software\\Classes\\.iso", nullptr, L"Vespera.ISO");
    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST | SHCNF_FLUSHNOWAIT, nullptr, nullptr);
    VSR_INFO(GUI, "注册 .iso 文件关联: %s", ok ? "成功" : "失败");
    return ok;
}

// =============================================================================
//  取消 .iso 关联
//   只删掉我们创建的那套键；.iso 的默认值恢复为空，让系统回到"选择打开方式"。
//   注意：不猜/不覆盖用户原本的关联（我们注册时也没备份），只是不再指向 Vespera。
// =============================================================================
bool unregister_iso_file_association() {
    auto del_key = [&](const wchar_t* sub) -> bool {
        const LONG r = RegDeleteTreeW(HKEY_CURRENT_USER, sub);
        if (r != ERROR_SUCCESS && r != ERROR_FILE_NOT_FOUND)
            VSR_INFO(GUI, "RegDeleteTreeW(%ls) result: %d", sub, r);
        return true;
    };
    // 删掉我们建的文件类型定义
    del_key(L"Software\\Classes\\Vespera.ISO");
    // 把 .iso 的默认值彻底删除（让系统回到"选择打开方式"）
    bool ok = true;
    HKEY k = nullptr;
    const LONG r1 = RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Classes\\.iso", 0,
                      KEY_SET_VALUE, &k);
    if (r1 == ERROR_SUCCESS) {
        // 删除默认值（lpValueName 为 nullptr 表示默认值）
        const LONG r2 = RegDeleteValueW(k, nullptr);
        if (r2 != ERROR_SUCCESS && r2 != ERROR_FILE_NOT_FOUND) {
            VSR_INFO(GUI, "RegDeleteValueW(.iso default) result: %d", r2);
            ok = false;
        }
        RegCloseKey(k);
    } else {
        VSR_INFO(GUI, "RegOpenKeyExW(.iso) result: %d", r1);
        ok = false;
    }
    // 通知 shell 刷新
    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST | SHCNF_FLUSHNOWAIT, nullptr, nullptr);
    VSR_INFO(GUI, "取消 .iso 文件关联: %s", ok ? "成功" : "失败");
    return ok;
}

// =============================================================================
//  按键设置对话框
//
//  交互：
//    * 左侧列表 24 行，每行「PS2 按键 ... 当前键」
//    * 选中一行 → 点「改绑」→ 直接按下想要的键盘键 → 立即生效并写入 ini
//    * 「清除」把该项设为未绑定；「恢复默认」恢复出厂键位
//    * 冲突自动处理：同一物理键绑到别处时，旧绑定会被清空（Pad::bind 内部保证）
//  全程在软件内完成，用户不需要打开任何文件。
// =============================================================================
static MainWindow* g_km_self = nullptr;

void MainWindow::show_keymap_dialog() {
    if (!emu_ || !emu_->pad()) return;
    if (km_dlg_) { SetForegroundWindow(km_dlg_); return; }

    g_km_self = this;
    // 用 RegisterClass 注册一个一次性对话框类
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = KeyMapProc;
    wc.hInstance = hInst_;
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_3DFACE + 1);
    wc.lpszClassName = L"VesperaKeyMapDlg";
    RegisterClassExW(&wc);

    const int W = 560, H = 560;
    RECT pr{};
    GetWindowRect(hwnd_, &pr);
    const int x = pr.left + ((pr.right - pr.left) - W) / 2;
    const int y = pr.top + ((pr.bottom - pr.top) - H) / 2;

    km_dlg_ = CreateWindowExW(WS_EX_DLGMODALFRAME, L"VesperaKeyMapDlg",
        L"按键设置 — 选中一项后点「改绑」，再按任意键即可",
        WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_VISIBLE,
        x, y, W, H, hwnd_, nullptr, hInst_, nullptr);
    if (!km_dlg_) return;

    // 列表
    km_list_ = CreateWindowExW(WS_EX_CLIENTEDGE, L"LISTBOX", L"",
        WS_CHILD | WS_VISIBLE | WS_VSCROLL | LBS_NOTIFY | LBS_USETABSTOPS,
        12, 12, 400, 460, km_dlg_,
        reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_KM_LIST)), hInst_, nullptr);
    SendMessageW(km_list_, WM_SETFONT,
        reinterpret_cast<WPARAM>(GetStockObject(DEFAULT_GUI_FONT)), TRUE);
    // 两列：PS2 按键名 / 当前绑定（tabstop 数组用局部变量，消息是同步的）
    int tabstops[1] = { 210 };
    SendMessageW(km_list_, LB_SETTABSTOPS, 1, reinterpret_cast<LPARAM>(tabstops));

    // 按钮与提示
    CreateWindowExW(0, L"BUTTON", L"改绑(&B)", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
        425, 12, 115, 32, km_dlg_,
        reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_KM_REBIND)), hInst_, nullptr);
    CreateWindowExW(0, L"BUTTON", L"清除(&C)", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
        425, 52, 115, 32, km_dlg_,
        reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_KM_CLEAR)), hInst_, nullptr);
    CreateWindowExW(0, L"BUTTON", L"恢复默认(&D)", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
        425, 92, 115, 32, km_dlg_,
        reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_KM_DEFAULT)), hInst_, nullptr);
    CreateWindowExW(0, L"BUTTON", L"关闭", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
        425, 440, 115, 32, km_dlg_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDCANCEL)), hInst_, nullptr);
    CreateWindowExW(0, L"STATIC",
        L"提示：选中一项 → 点「改绑」→ 按下想用的键。\n"
        L"改完自动保存，立即生效，无需重启。\n"
        L"同一个键不会重复绑定两项。",
        WS_CHILD | WS_VISIBLE | SS_LEFT,
        425, 140, 115, 280, km_dlg_,
        reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_KM_HINT)), hInst_, nullptr);

    keymap_rebuild_list(km_list_);
    EnableWindow(hwnd_, FALSE);   // 模态
    SetFocus(km_list_);
}

void MainWindow::keymap_rebuild_list(HWND hList) {
    if (!hList || !emu_ || !emu_->pad()) return;
    auto* pad = emu_->pad();
    const int keep = static_cast<int>(SendMessageW(hList, LB_GETCURSEL, 0, 0));
    SendMessageW(hList, WM_SETREDRAW, FALSE, 0);
    SendMessageW(hList, LB_RESETCONTENT, 0, 0);
    for (int i = 0; i < PK_COUNT; ++i) {
        const std::wstring line = utf8_to_wide(pad_key_name(i)) + L"\t" + vk_name(pad->binding(i));
        SendMessageW(hList, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(line.c_str()));
    }
    if (keep >= 0 && keep < PK_COUNT) SendMessageW(hList, LB_SETCURSEL, keep, 0);
    SendMessageW(hList, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(hList, nullptr, TRUE);
}

void MainWindow::keymap_do_rebind(HWND hDlg) {
    km_selected_ = static_cast<int>(SendMessageW(km_list_, LB_GETCURSEL, 0, 0));
    if (km_selected_ < 0) {
        MessageBoxW(hDlg, L"请先在列表里选中一个 PS2 按键。", L"按键设置", MB_OK | MB_ICONINFORMATION);
        return;
    }
    km_waiting_key_ = true;
    const std::wstring hint = L"请现在按下要绑定给「" +
        utf8_to_wide(pad_key_name(km_selected_)) + L"」的键盘按键...\n(Esc 取消)";
    SetWindowTextW(hDlg, hint.c_str());
    SetFocus(hDlg);
}

LRESULT CALLBACK MainWindow::KeyMapProc(HWND h, UINT m, WPARAM wp, LPARAM lp) {
    MainWindow* self = g_km_self;
    if (!self) return DefWindowProcW(h, m, wp, lp);

    auto finish = [&]() {
        self->km_waiting_key_ = false;
        self->km_dlg_ = nullptr;
        self->km_list_ = nullptr;
        g_km_self = nullptr;
        if (self->hwnd_) EnableWindow(self->hwnd_, TRUE);
        DestroyWindow(h);
    };

    switch (m) {
    case WM_KEYDOWN: {
        if (!self->km_waiting_key_) break;
        const u32 vk = static_cast<u32>(wp);
        if (vk == VK_ESCAPE) {   // 取消
            self->km_waiting_key_ = false;
            SetWindowTextW(h, L"按键设置 — 选中一项后点「改绑」，再按任意键即可");
            return 0;
        }
        // 忽略纯修饰键单独按下（Shift/Ctrl/Alt 通常作为组合键，这里直接允许绑定）
        auto* pad = self->emu_ ? self->emu_->pad() : nullptr;
        if (pad && self->km_selected_ >= 0) {
            pad->bind(self->km_selected_, vk);
            pad->save_mapping(pad->mapping_path());
            VSR_INFO(GUI, "键位改绑: %s -> %ls",
                     pad_key_name(self->km_selected_), vk_name(vk).c_str());
        }
        self->km_waiting_key_ = false;
        SetWindowTextW(h, L"按键设置 — 选中一项后点「改绑」，再按任意键即可");
        self->keymap_rebuild_list(self->km_list_);
        return 0;
    }
    case WM_COMMAND: {
        const int id = LOWORD(wp);
        if (HIWORD(wp) == LBN_SELCHANGE && id == IDC_KM_LIST) {
            self->km_selected_ = static_cast<int>(SendMessageW(self->km_list_, LB_GETCURSEL, 0, 0));
            return 0;
        }
        auto* pad = self->emu_ ? self->emu_->pad() : nullptr;
        switch (id) {
        case IDC_KM_REBIND:
            self->keymap_do_rebind(h);
            return 0;
        case IDC_KM_CLEAR: {
            const int sel = static_cast<int>(SendMessageW(self->km_list_, LB_GETCURSEL, 0, 0));
            if (pad && sel >= 0) {
                pad->clear_binding(sel);
                pad->save_mapping(pad->mapping_path());
                self->keymap_rebuild_list(self->km_list_);
            }
            return 0;
        }
        case IDC_KM_DEFAULT:
            if (pad) {
                pad->reset_defaults();
                pad->save_mapping(pad->mapping_path());
                self->keymap_rebuild_list(self->km_list_);
                VSR_INFO(GUI, "键位已恢复出厂默认");
            }
            return 0;
        case IDCANCEL:
            finish();
            return 0;
        }
        break;
    }
    case WM_CLOSE:
        finish();
        return 0;
    }
    return DefWindowProcW(h, m, wp, lp);
}

} // namespace vsr
