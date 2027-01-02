// =============================================================================
//  VESPERA PS2 模拟器 —— 平台适配层（Windows 宽字符 / UTF-8 路径）
//  文件: include/vsr/platform.h
//
//  【为什么需要这一层】
//    Windows 的 CRT `fopen` 和 Win32 的 A 版 API 都按「系统 ANSI 代码页」
//    （中文 Windows = GBK/936）解释 char* 字符串。而本工程内部统一用 UTF-8
//    保存路径与界面文字，直接传进去就会：
//      * 界面显示成「锟斤拷」（UTF-8 被当 GBK 解码）
//      * 中文路径的 ISO / BIOS / 记忆卡文件打不开
//    解决办法：所有「跨 Win32 边界」的字符串都转成 UTF-16，走 W 版 API。
//
//  【封装原则】
//    核心仿真层（除本文件对应的 platform.cpp 外）仍然是纯 C++17，
//    不出现 windows.h；只有这一层做编码转换与系统调用。
// =============================================================================
#pragma once

#include "vsr/common.h"
#include <string>
#include <vector>
#include <cstdio>

namespace vsr {

// UTF-8 <-> UTF-16 转换（Windows 下 wchar_t 为 16bit；其它平台兜底为窄字符语义）
std::wstring utf8_to_wide(const std::string& s);
std::string  wide_to_utf8(const std::wstring& w);

// 用 UTF-8 路径打开文件（Windows 内部走 _wfopen，其它平台走 fopen）
std::FILE* fopen_utf8(const std::string& path, const char* mode);

// 创建目录（UTF-8 路径，已存在不报错）
bool create_dir_utf8(const std::string& path);

// 判断文件是否存在（UTF-8 路径）
bool file_exists_utf8(const std::string& path);

// 列出目录里的文件（UTF-8 路径，返回完整路径）
// ext 只保留该后缀的文件（不区分大小写，如 ".pnach"；传空串表示全部）
std::vector<std::string> list_files_utf8(const std::string& dir, const std::string& ext = "");

} // namespace vsr
