// =============================================================================
//  VESPERA PS2 模拟器 —— ISO9660 文件系统解析
//  文件: include/vsr/isofs.h
//
//  PS2 游戏光盘是 ISO9660（通常是 Mode2 / 2352 字节扇区，也可能是
//  Mode1 / 2048 字节扇区的 .iso）。用户丢进来什么我们就自适应：
//    * 探测扇区大小：读偏移 0x8000 附近找 "CD001" 魔数，
//      尝试 2048 / 2324 / 2336 / 2352 四种步长。
//    * 解析 PVD（Primary Volume Descriptor）拿到根目录 extent + 数据长度。
//    * 递归/迭代遍历目录记录，建立 "路径 -> (LBA, 大小)" 的索引。
//    * 提供 open(path) / read() 供 CDVD 与 BIOS 的 cdRead 调用。
//
//  为什么不用现成库？一是保持零依赖，二是 PS2 游戏里常有非标准
//  的 Joliet/Romeo 文件名、以及大写带 ";1" 的版本后缀，需要自己兜底。
// =============================================================================
#pragma once

#include "vsr/common.h"
#include <string>
#include <vector>
#include <unordered_map>
#include <cstdio>

namespace vsr {

struct ISOFileEntry {
    std::string name;        // 规范化后的名字（大写、去掉 ;1、去掉前导斜杠）
    std::string full_path;   // 完整路径（大写）
    u32 lba = 0;             // 起始逻辑块号
    u32 size = 0;            // 字节数
    bool is_dir = false;
};

class ISOFileSystem {
public:
    ISOFileSystem() = default;
    ~ISOFileSystem() { close(); }

    // 打开镜像（自动探测扇区大小）。返回 false 时可用 error() 取原因。
    bool open(const std::string& iso_path);
    void close();

    bool is_open() const { return fp_ != nullptr; }
    const std::string& error() const { return error_; }

    // ---- 文件访问 ----
    //  path 不区分大小写，允许 "SLUS_123.45;1" / "\\SLUS_123.45" / "SLUS_123.45"
    bool  find(const std::string& path, ISOFileEntry& out) const;
    //  从某个 LBA 读取 count 个“用户数据扇区”（每扇区 2048 字节）
    u32   read_sectors(u32 lba, u32 count, u8* dst) const;
    //  读取文件到缓冲（最多 buf_size 字节），返回实际字节数
    u32   read_file(const std::string& path, u8* dst, u32 buf_size) const;

    // ---- 元数据 ----
    u32 sector_size() const { return sector_size_; }
    u32 user_sector_size() const { return 2048; }
    u32 volume_sectors() const { return volume_sectors_; }
    const std::string& volume_id() const { return volume_id_; }
    const std::string& system_id() const { return system_id_; }
    const std::string& publisher() const { return publisher_; }

    // 列出根目录（GUI 的“光盘内容”面板用）
    const std::vector<ISOFileEntry>& root() const { return entries_; }

    // 自动找 PS2 的可执行文件：SYSTEM.CNF 里 "BOOT2 = cdrom0:\\SLUS_XXX.XX;1"
    bool find_boot_elf(std::string& out_path) const;

private:
    bool detect_sector_size();
    bool parse_pvd();
    void parse_dir(u32 lba, u32 size, const std::string& prefix, int depth);
    static std::string normalize(std::string s);

    std::FILE* fp_ = nullptr;
    std::string path_;
    std::string error_;
    u32 sector_size_ = 2048;     // 物理扇区大小（含头）
    u32 data_offset_ = 0;        // 用户数据在物理扇区里的偏移
    u32 volume_sectors_ = 0;
    u32 root_lba_ = 0;
    u32 root_size_ = 0;

    std::string volume_id_, system_id_, publisher_;
    std::vector<ISOFileEntry> entries_;
    std::unordered_map<std::string, u32> index_;   // full_path -> entries_ 下标

    // 读取一个物理扇区（含同步头）到 buf，buf 至少 sector_size_
    bool read_raw_sector(u32 lba, u8* buf) const;
};

} // namespace vsr
