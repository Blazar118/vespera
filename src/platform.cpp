// =============================================================================
//  VESPERA PS2 模拟器 —— 平台适配层实现
//  文件: src/platform.cpp
// =============================================================================
#include "vsr/platform.h"
#include <cstring>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <shlobj.h>
#include <shellapi.h>
#endif

namespace vsr {

std::wstring utf8_to_wide(const std::string& s) {
    if (s.empty()) return {};
#if defined(_WIN32)
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    if (n <= 0) return {};
    std::wstring w(static_cast<size_t>(n - 1), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, w.data(), n);
    return w;
#else
    // 非 Windows：窄字符直接搬（核心层仍可编译，只是不做宽字符语义）
    return std::wstring(s.begin(), s.end());
#endif
}

std::string wide_to_utf8(const std::wstring& w) {
    if (w.empty()) return {};
#if defined(_WIN32)
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string s(static_cast<size_t>(n - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, s.data(), n, nullptr, nullptr);
    return s;
#else
    return std::string(w.begin(), w.end());
#endif
}

std::FILE* fopen_utf8(const std::string& path, const char* mode) {
#if defined(_WIN32)
    const std::wstring wp = utf8_to_wide(path);
    std::wstring wm;
    for (const char* p = mode; *p; ++p) wm.push_back(static_cast<wchar_t>(*p));
    return _wfopen(wp.c_str(), wm.c_str());
#else
    return std::fopen(path.c_str(), mode);
#endif
}

bool create_dir_utf8(const std::string& path) {
    if (path.empty()) return false;
#if defined(_WIN32)
    // 用 SHCreateDirectoryExW 一次性递归创建（CreateDirectoryW 不会建父目录，
    // 且传带尾部反斜杠的路径在某些系统组合下会失败）。
    // 先去掉末尾分隔符，避免 "...\logs\" 这类路径被拒绝。
    std::wstring wp = utf8_to_wide(path);
    while (!wp.empty() && (wp.back() == L'\\' || wp.back() == L'/')) wp.pop_back();
    if (wp.empty()) return false;
    const int r = SHCreateDirectoryExW(nullptr, wp.c_str(), nullptr);
    // ERROR_SUCCESS / ERROR_ALREADY_EXISTS / ERROR_FILE_EXISTS 都算成功
    if (r == ERROR_SUCCESS || r == ERROR_ALREADY_EXISTS || GetLastError() == ERROR_ALREADY_EXISTS)
        return true;
    // 兜底：逐级创建（某些精简系统没有 shell32）
    for (size_t i = 0; i < wp.size(); ++i) {
        if (wp[i] == L'\\' || wp[i] == L'/') {
            if (i >= 2) {
                const std::wstring sub = wp.substr(0, i);
                CreateDirectoryW(sub.c_str(), nullptr);
            }
        }
    }
    return CreateDirectoryW(wp.c_str(), nullptr) != FALSE ||
           GetLastError() == ERROR_ALREADY_EXISTS;
#else
    (void)path;
    return true;
#endif
}

bool file_exists_utf8(const std::string& path) {
    if (path.empty()) return false;
    std::FILE* f = fopen_utf8(path, "rb");
    if (f) { std::fclose(f); return true; }
    return false;
}

// List regular files in `dir` whose name ends with `ext` (e.g. ".pnach").
// `ext` is matched case-insensitively; pass "" to list every file.
std::vector<std::string> list_files_utf8(const std::string& dir, const std::string& ext) {
    std::vector<std::string> out;
#if defined(_WIN32)
    std::wstring pattern = utf8_to_wide(dir);
    if (pattern.empty()) return out;
    if (pattern.back() != L'\\' && pattern.back() != L'/') pattern += L'\\';
    pattern += L'*';

    std::wstring wext = utf8_to_wide(ext);
    for (auto& c : wext) c = static_cast<wchar_t>(::towlower(c));

    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW(pattern.c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return out;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        std::wstring name = fd.cFileName;
        if (!wext.empty()) {
            if (name.size() < wext.size()) continue;
            std::wstring tail = name.substr(name.size() - wext.size());
            for (auto& c : tail) c = static_cast<wchar_t>(::towlower(c));
            if (tail != wext) continue;
        }
        std::string full = dir;
        if (!full.empty() && full.back() != '\\' && full.back() != '/') full += '\\';
        full += wide_to_utf8(name);
        out.push_back(full);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
#else
    (void)dir; (void)ext;
#endif
    return out;
}

} // namespace vsr
