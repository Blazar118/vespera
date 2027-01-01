// =============================================================================
//  VESPERA PS2 模拟器 —— 配置实现
//  文件: src/config.cpp
// =============================================================================
#include "vsr/config.h"
#include "vsr/platform.h"
#include "vsr/logger.h"
#include <chrono>
#include <ctime>
#include <cstdlib>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <shlobj.h>
#endif

namespace vsr {

// -----------------------------------------------------------------------------
// 建目录（统一走 platform 层的 CreateDirectoryW，支持中文路径）
// -----------------------------------------------------------------------------
static void make_dir(const std::string& p) {
    create_dir_utf8(p);   // 内部走 CreateDirectoryW，支持中文路径
}

static std::string get_appdata() {
#if defined(_WIN32)
    wchar_t buf[MAX_PATH] = {0};
    if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_APPDATA, nullptr, 0, buf)))
        return wide_to_utf8(buf) + "\\Vespera\\";
#endif
    const char* home = std::getenv("USERPROFILE");
    if (home) return std::string(home) + "\\AppData\\Roaming\\Vespera\\";
    return ".\\Vespera\\";
}

std::string Config::timestamp() {
    using namespace std::chrono;
    const std::time_t t = system_clock::to_time_t(system_clock::now());
    std::tm tm{};
#if defined(_WIN32)
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    char b[32];
    std::snprintf(b, sizeof(b), "%04d%02d%02d_%02d%02d%02d",
                  tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
                  tm.tm_hour, tm.tm_min, tm.tm_sec);
    return b;
}

void Config::ensure_dirs() {
    make_dir(data_dir);
    make_dir(data_dir + "memcards\\");
    make_dir(data_dir + "logs\\");
    make_dir(app_dir + "bios\\");
    // 也把 %APPDATA% 的 bios 目录建出来（作为 BIOS 的备选位置，写不进就忽略）
    const std::string alt = get_appdata() + "bios\\";
    make_dir(alt);
}

bool Config::load_defaults(const std::string& exe_dir) {
    app_dir = exe_dir;
    if (!app_dir.empty() && app_dir.back() != '\\' && app_dir.back() != '/')
        app_dir += "\\";
    // 【默认把数据放在 exe 同级目录】
    // 绿色软件惯例：日志/记忆卡/BIOS 全在程序自己旁边，用户一眼能找到，
    // 也不会因为 %APPDATA% 权限或组策略限制而写不进去（这是之前日志丢失的原因）。
    // 同时仍会扫描 %APPDATA%\Vespera\bios\ 作为 BIOS 的备选位置。
    data_dir = app_dir + "data\\";
    bios_dir = app_dir + "bios\\";
    memcard0_path = data_dir + "memcards\\VesperaCard0.mc2";
    memcard1_path = data_dir + "memcards\\VesperaCard1.mc2";
    log_path = data_dir + "logs\\vespera_" + timestamp() + ".log";
    ensure_dirs();
    return true;
}

std::vector<std::string> Config::bios_candidates() const {
    std::vector<std::string> out;
    // 常见 BIOS 文件名（用户只要把任意一个丢进 bios 目录即可）
    static const char* names[] = {
        "scph10000.bin", "scph39001.bin", "scph70012.bin", "scph10001.bin",
        "SCPH-70004_BIOS_V12_PAL_200.BIN", "ps2bios.bin", "bios.bin",
        "scph10000.rom", "PS2_BIOS.bin"
    };
    const std::string alt = get_appdata() + "bios\\";
    for (const char* n : names) {
        out.push_back(bios_dir + n);
        out.push_back(alt + n);
    }
    return out;
}

// -----------------------------------------------------------------------------
// 找 BIOS：先按已知文件名找，再扫描目录里任意 2MB/4MB 的 .bin/.rom
// -----------------------------------------------------------------------------
bool Config::find_bios() {
    // 1) 精确文件名
    for (const auto& p : bios_candidates()) {
        std::FILE* f = fopen_utf8(p, "rb");
        if (!f) continue;
        std::fseek(f, 0, SEEK_END);
        const long sz = std::ftell(f);
        std::fclose(f);
        if (sz == 2 * 1024 * 1024 || sz == 4 * 1024 * 1024) {
            bios_path = p;
            VSR_INFO(BIOS, "找到 BIOS: %s (%ld 字节)", p.c_str(), sz);
            return true;
        }
    }

    // 2) 扫描两个目录（用 W 版 FindFirstFile，支持中文目录/文件名）
    auto scan = [&](const std::string& dir) -> bool {
#if defined(_WIN32)
        WIN32_FIND_DATAW fd{};
        const std::wstring pattern = utf8_to_wide(dir + "*");
        HANDLE h = FindFirstFileW(pattern.c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) return false;
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            const std::string name = wide_to_utf8(fd.cFileName);
            const std::string ext = (name.size() >= 4) ? name.substr(name.size() - 4) : "";
            if (ext != ".bin" && ext != ".rom" && ext != ".BIN" && ext != ".ROM") continue;
            const std::size_t sz = (static_cast<std::size_t>(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
            if (sz == 2u * 1024 * 1024 || sz == 4u * 1024 * 1024) {
                bios_path = dir + name;
                FindClose(h);
                VSR_INFO(BIOS, "扫描到 BIOS: %s", bios_path.c_str());
                return true;
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
#endif
        return false;
    };
    if (scan(bios_dir)) return true;
    const std::string alt = get_appdata() + "bios\\";
    if (scan(alt)) return true;

    VSR_ERROR(BIOS, "未找到 BIOS。请放到: %s 或 %s",
              bios_dir.c_str(), alt.c_str());
    return false;
}

} // namespace vsr
