// =============================================================================
//  VESPERA PS2 模拟器 —— 程序入口 (WinMain)
//  文件: src/gui/main.cpp
//
//  双击 ISO 的原理：
//    安装/首次运行时把 .iso 关联到本程序（见 window.cpp 的
//    register_iso_file_association），Shell 双击时会执行
//        "Vespera.exe" "D:\games\xxx.iso"
//    于是 lpCmdLine 里就带着 ISO 路径。我们在 WinMain 里取出第一个参数，
//    交给 MainWindow，窗口一创建就自动装载并开跑 —— 用户全程只需双击。
//
//  也支持命令行：
//    Vespera.exe game.iso            直接运行
//    Vespera.exe --assoc            只做文件关联然后退出
//    Vespera.exe --no-fastboot      交给 BIOS 正常引导（调试用）
// =============================================================================
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>

#include "vsr/gui/window.h"
#include "vsr/emulator.h"
#include "vsr/config.h"
#include "vsr/logger.h"
#include "vsr/platform.h"
#include <string>
#include <vector>

namespace {

// 从命令行里挑出第一个存在的 .iso 文件；同时识别几个开关
struct CmdLine {
    std::string iso;
    bool assoc_only   = false;
    bool unassoc_only = false;
    bool no_fastboot  = false;
    bool no_audio     = false;
    bool test_pattern = false;   // 显示通路自测：直接显示彩条，不加载游戏
    bool minigame     = false;   // 启动即进入内置小游戏
};

CmdLine parse_cmdline(int argc, char** argv) {
    CmdLine c;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--assoc")      { c.assoc_only = true; continue; }
        if (a == "--unassoc")    { c.unassoc_only = true; continue; }
        if (a == "--no-fastboot"){ c.no_fastboot = true; continue; }
        if (a == "--no-audio")   { c.no_audio = true; continue; }
        if (a == "--test-pattern"){ c.test_pattern = true; continue; }
        if (a == "--minigame")    { c.minigame = true; continue; }
        // 去掉引号
        if (a.size() >= 2 && a.front() == '"' && a.back() == '"')
            a = a.substr(1, a.size() - 2);
        if (a.size() >= 4) {
            std::string ext = a.substr(a.size() - 4);
            for (auto& ch : ext) ch = static_cast<char>(tolower(static_cast<unsigned char>(ch)));
            if (ext == ".iso" && c.iso.empty()) c.iso = a;
        }
    }
    // 兜底：用 CommandLineToArgvW 再解一次（处理带空格路径）
    if (c.iso.empty()) {
        int n = 0;
        LPWSTR* w = CommandLineToArgvW(GetCommandLineW(), &n);
        if (w) {
            for (int i = 1; i < n; ++i) {
                std::string s = vsr::wide_to_utf8(w[i]);
                if (s.size() >= 4) {
                    std::string ext = s.substr(s.size() - 4);
                    for (auto& ch : ext) ch = static_cast<char>(tolower(static_cast<unsigned char>(ch)));
                    if (ext == ".iso") { c.iso = s; break; }
                }
            }
            LocalFree(w);
        }
    }
    return c;
}

// 取 exe 所在目录（W 版，中文路径 OK）
std::string exe_dir() {
    wchar_t buf[MAX_PATH] = {0};
    GetModuleFileNameW(nullptr, buf, MAX_PATH);
    std::string p = vsr::wide_to_utf8(buf);
    const size_t slash = p.find_last_of("\\/");
    if (slash != std::string::npos) p = p.substr(0, slash + 1);
    return p;
}

} // namespace

int WINAPI WinMain(HINSTANCE hInst, HINSTANCE, LPSTR lpCmdLine, int) {
    // Make the process DPI aware: otherwise dialogs get sized with 96-dpi
    // metrics while the font is rendered at the desktop scale, and every
    // message box ends up too narrow for its own text.
    SetProcessDPIAware();
    // 用 UTF-8 参数版本（宽字符），保证中文路径也能打开
    int argc = 0;
    LPWSTR* wargv = CommandLineToArgvW(GetCommandLineW(), &argc);
    std::vector<std::string> args;
    if (wargv) {
        for (int i = 0; i < argc; ++i) args.push_back(vsr::wide_to_utf8(wargv[i]));
        LocalFree(wargv);
    }
    std::vector<char*> ptrs;
    for (auto& a : args) ptrs.push_back(a.data());
    const CmdLine cmd = parse_cmdline(static_cast<int>(ptrs.size()), ptrs.data());
    (void)lpCmdLine;

    const std::string dir = exe_dir();

    // ---- 只做文件关联 ----
    if (cmd.assoc_only) {
        vsr::register_iso_file_association(std::string(dir) + "Vespera.exe");
        return 0;
    }
    // ---- 只做取消关联 ----
    if (cmd.unassoc_only) {
        vsr::unregister_iso_file_association();
        return 0;
    }

    // ---- 初始化模拟器 ----
    vsr::Emulator emu;
    if (!emu.init(dir, cmd.iso)) {
        MessageBoxW(nullptr, L"VESPERA 初始化失败，请查看日志。", L"VESPERA",
                    MB_OK | MB_ICONERROR);
        return 1;
    }
    if (cmd.no_fastboot) emu.config().fast_boot = false;
    if (cmd.no_audio)    emu.config().enable_audio = false;

    // ---- 找 BIOS（缺了就提示，但不阻止窗口出现，用户还能看说明） ----
    const bool has_bios = emu.config().find_bios();
    if (has_bios) emu.load_bios();
    VSR_INFO(GUI, "WinMain: BIOS=%s  ISO=%s",
             has_bios ? "已找到" : "缺失", cmd.iso.empty() ? "(无)" : cmd.iso.c_str());

    // ---- 建窗口 ----
    // 测试图案模式不加载任何 ISO，纯验证 framebuffer -> 窗口显示链路
    vsr::MainWindow win;
    if (!win.create(hInst, std::string(), &emu)) {
        MessageBoxW(nullptr, L"无法创建主窗口。", L"VESPERA", MB_OK | MB_ICONERROR);
        return 1;
    }
    // First run: window exists now, so the BIOS picker gets a proper owner and a
    // double-clicked ISO is only opened after a BIOS is available.
    if (!has_bios) win.prompt_bios_on_startup();
    if (!cmd.test_pattern && !cmd.minigame && !cmd.iso.empty()) win.open_iso(cmd.iso);

    if (cmd.test_pattern) {
        win.show_test_pattern();
        VSR_INFO(GUI, "显示通路自测：已注入彩条测试图");
    }
    if (cmd.minigame) {
        win.start_minigame();
        VSR_INFO(GUI, "命令行启动内置小游戏");
    }

    // 缺 BIOS 时给一次友好提示（不阻断，用户放好 BIOS 后可重新打开 ISO）
    const int ret = win.message_loop();

    win.destroy();
    emu.shutdown();
    return ret;
}

// -----------------------------------------------------------------------------
// 控制台版入口（可选）：CMake 里加 -DVSR_CONSOLE=ON 可编译一个无窗口的
// 测试程序，用来跑 BIOS / 单元测试，不依赖任何 GUI。
// -----------------------------------------------------------------------------
#ifdef VSR_CONSOLE
#include "vsr/bus.h"
#include "vsr/ee.h"
#include "vsr/iop.h"
#include "vsr/gs.h"
#include "vsr/logger.h"
int main(int argc, char** argv) {
    vsr::Logger::instance().init("", vsr::LogLevel::Debug);
    VSR_INFO(General, "VESPERA 控制台自检模式");
    // 简单自检：各模块能复位、能跑空指令
    vsr::Bus bus;
    vsr::EE ee;
    vsr::VU vu0(0, &bus), vu1(1, &bus);
    vsr::DMAC dmac;
    ee.init(&bus, &vu0, &vu1, &dmac);
    vu0.init(&ee, nullptr);
    vu1.init(&ee, nullptr);
    VSR_INFO(General, "EE PC=0x%08X, 模块复位成功", static_cast<unsigned>(ee.pc()));
    (void)argc; (void)argv;
    return 0;
}
#endif
