// =============================================================================
//  VESPERA PS2 模拟器 —— 记忆卡
//  文件: include/vsr/memcard.h
//
//  PS2 记忆卡是挂在 SIO2 上的 8MB(或 16/32/64MB) 闪存，逻辑上分成：
//    超级块 (Superblock) -> 目录项 (64 字节/项) -> FAT 簇链 -> 文件数据
//  文件系统是 Sony 私有的“PS2 MCFS”，不是 FAT。
//
//  本实现：
//    * 用宿主上的一个 .mc2 文件当 backing store，首次启动自动格式化成
//      可用的空卡（写超级块 + 全 FF 的 FAT/目录），游戏即可存档。
//    * SIO2 命令：0x21 读扇区 / 0x22 写扇区 / 0x23 读状态 / 0x26 获取容量
//    * 每扇区 512 字节，PS2 记忆卡扇区 = 512B。
//  开箱即用：用户不用手动建卡文件。
// =============================================================================
#pragma once

#include "vsr/common.h"
#include "vsr/bus.h"
#include <string>
#include <mutex>

namespace vsr {

class MemoryCard : public MMIODevice {
public:
    MemoryCard();
    ~MemoryCard();

    // 加载/创建记忆卡文件（GUI 启动时调用，路径来自默认配置）
    bool load(const std::string& path, u32 size_mb = 8);
    void save();
    void close();

    bool present() const { return fp_ != nullptr; }
    const std::string& path() const { return path_; }

    // ---- SIO2 命令接口 ----
    void sio2_write(u8 val);
    u8   sio2_read();

    // ---- MMIO（绝对地址） ----
    bool mmio_read8(u32 paddr, u8& out) override;
    bool mmio_write8(u32 paddr, u8 val) override;
    const char* mmio_name() const override { return "MC"; }

    u32 size_bytes() const { return card_size_; }

private:
    void format_new_card();
    void exec_command();
    u32  read_sector(u32 lba, u8* dst);
    u32  write_sector(u32 lba, const u8* src);

    std::FILE* fp_ = nullptr;
    std::string path_;
    u32 card_size_ = 0;
    std::mutex m_;

    // SIO2 会话状态
    static constexpr u32 SECTOR_SIZE = 512;
    u8  cmd_[64];
    u8  resp_[SECTOR_SIZE + 64];
    int cmd_n_ = 0, resp_n_ = 0, resp_pos_ = 0;
    u32 rw_lba_ = 0;
    int state_ = 0;   // 0=idle 1=命令中 2=写数据 3=读数据
    u8  write_buf_[SECTOR_SIZE];
    int write_n_ = 0;
    bool authed_ = false;
};

} // namespace vsr
