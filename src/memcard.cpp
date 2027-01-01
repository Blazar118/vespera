// =============================================================================
//  VESPERA PS2 模拟器 —— 记忆卡实现
//  文件: src/memcard.cpp
// =============================================================================
#include "vsr/memcard.h"
#include "vsr/platform.h"
#include "vsr/logger.h"
#include <cstring>

namespace vsr {

MemoryCard::MemoryCard() = default;
MemoryCard::~MemoryCard() { close(); }

void MemoryCard::close() {
    save();
    if (fp_) { std::fclose(fp_); fp_ = nullptr; }
    path_.clear();
}

bool MemoryCard::load(const std::string& path, u32 size_mb) {
    std::lock_guard<std::mutex> lk(m_);
    if (fp_) { std::fclose(fp_); fp_ = nullptr; }
    path_ = path;
    card_size_ = size_mb * 1024u * 1024u;

    fp_ = fopen_utf8(path, "rb");
    if (fp_) {
        // 已有卡：检查大小
        std::fseek(fp_, 0, SEEK_END);
        const long sz = std::ftell(fp_);
        std::fclose(fp_);
        if (sz == static_cast<long>(card_size_)) {
            fp_ = fopen_utf8(path, "r+b");
            VSR_INFO(MEMCARD, "载入记忆卡: %s (%u MB)", path.c_str(), size_mb);
            return fp_ != nullptr;
        }
        // 大小不符，重建
        VSR_WARN(MEMCARD, "记忆卡大小不符(%ld != %u)，重新格式化", sz, card_size_);
    }

    // 新建卡文件（全 0xFF，再写超级块）
    fp_ = fopen_utf8(path, "w+b");
    if (!fp_) {
        VSR_ERROR(MEMCARD, "无法创建记忆卡文件: %s", path.c_str());
        return false;
    }
    format_new_card();
    VSR_INFO(MEMCARD, "创建并格式化新记忆卡: %s (%u MB)", path.c_str(), size_mb);
    return true;
}

// -----------------------------------------------------------------------------
// 格式化：初始化超级块（PS2 MCFS 的关键字段）
//   offset 0x00: "Sony PS2 Memory Card Format 1.2.0.0" 魔数
//   之后是版本/扇区数/簇大小等，游戏 BIOS 会读这些字段判断卡是否有效。
// -----------------------------------------------------------------------------
void MemoryCard::format_new_card() {
    if (!fp_) return;
    std::vector<u8> blank(card_size_, 0xFF);

    // 超级块魔数（PS2 记忆卡标准）
    static const char magic[] = "Sony PS2 Memory Card Format 1.2.0.0";
    std::memcpy(blank.data(), magic, sizeof(magic) - 1);
    // 版本 / 每扇区字节数 = 512 / 每簇扇区数 = 2 / 每簇字节 = 1024
    wr16(blank.data() + 0x30, 512);       // sector size
    wr16(blank.data() + 0x32, 2);         // sectors per cluster
    wr32(blank.data() + 0x34, card_size_ / 1024);  // cluster count
    wr32(blank.data() + 0x38, 0);         // allocatable offset (简化)
    // FAT / 目录区保持全 FF（空闲）
    std::fwrite(blank.data(), 1, blank.size(), fp_);
    std::fflush(fp_);
}

void MemoryCard::save() {
    if (fp_) std::fflush(fp_);
}

u32 MemoryCard::read_sector(u32 lba, u8* dst) {
    if (!fp_) return 0;
    const u64 off = static_cast<u64>(lba) * SECTOR_SIZE;
    if (off + SECTOR_SIZE > card_size_) return 0;
    std::fseek(fp_, static_cast<long>(off), SEEK_SET);
    return static_cast<u32>(std::fread(dst, 1, SECTOR_SIZE, fp_));
}

u32 MemoryCard::write_sector(u32 lba, const u8* src) {
    if (!fp_) return 0;
    const u64 off = static_cast<u64>(lba) * SECTOR_SIZE;
    if (off + SECTOR_SIZE > card_size_) return 0;
    std::fseek(fp_, static_cast<long>(off), SEEK_SET);
    return static_cast<u32>(std::fwrite(src, 1, SECTOR_SIZE, fp_));
}

// =============================================================================
//  SIO2 命令处理
//    会话格式: 0x81(选中卡) 命令 参数... 0x81(结束)
//    0x21 读 / 0x22 写 / 0x23 读状态 / 0x26 取容量 / 0x27 认证
// =============================================================================
void MemoryCard::sio2_write(u8 val) {
    if (cmd_n_ < 64) cmd_[cmd_n_++] = val;
    if (state_ == 2) {
        // 正在接收写扇区数据
        if (write_n_ < static_cast<int>(SECTOR_SIZE)) write_buf_[write_n_++] = val;
        if (write_n_ == static_cast<int>(SECTOR_SIZE)) {
            write_sector(rw_lba_, write_buf_);
            state_ = 0;
            // 写完成响应
            resp_n_ = resp_pos_ = 0;
            resp_[resp_n_++] = 0xFF; resp_[resp_n_++] = 0x81;
            resp_[resp_n_++] = 0x00;  // 成功
        }
        return;
    }
    if (val == 0x81) {   // 会话结束标记
        exec_command();
    }
}

u8 MemoryCard::sio2_read() {
    if (resp_pos_ < resp_n_) return resp_[resp_pos_++];
    return 0xFF;
}

void MemoryCard::exec_command() {
    resp_n_ = resp_pos_ = 0;
    if (cmd_n_ < 2) return;
    const u8 c = cmd_[1];
    resp_[resp_n_++] = 0xFF;   // 空闲
    resp_[resp_n_++] = 0x81;   // 卡选中

    switch (c) {
    case 0x21: { // 读扇区：cmd[2..5] = LBA (big endian 或按字节拼)
        if (cmd_n_ >= 6) {
            rw_lba_ = (static_cast<u32>(cmd_[2]) << 24) | (static_cast<u32>(cmd_[3]) << 16) |
                      (static_cast<u32>(cmd_[4]) << 8)  |  static_cast<u32>(cmd_[5]);
        }
        u8 sec[SECTOR_SIZE];
        const u32 n = read_sector(rw_lba_, sec);
        resp_[resp_n_++] = 0x00;   // 命令确认
        for (u32 i = 0; i < n && resp_n_ < static_cast<int>(SECTOR_SIZE + 64); ++i) resp_[resp_n_++] = sec[i];
        resp_[resp_n_++] = 0x00;   // 校验和占位
        state_ = 0;
        break;
    }
    case 0x22: { // 写扇区：先给确认，然后进入接收数据状态
        if (cmd_n_ >= 6) {
            rw_lba_ = (static_cast<u32>(cmd_[2]) << 24) | (static_cast<u32>(cmd_[3]) << 16) |
                      (static_cast<u32>(cmd_[4]) << 8)  |  static_cast<u32>(cmd_[5]);
        }
        resp_[resp_n_++] = 0x00;
        write_n_ = 0;
        state_ = 2;   // 后续 512 字节是数据
        break;
    }
    case 0x23: // 读状态
        resp_[resp_n_++] = 0x00;
        resp_[resp_n_++] = 0x00;
        break;
    case 0x26: // 取容量：返回总扇区数 (4B)
        resp_[resp_n_++] = 0x00;
        {
            const u32 sectors = card_size_ / SECTOR_SIZE;
            resp_[resp_n_++] = static_cast<u8>(sectors);
            resp_[resp_n_++] = static_cast<u8>(sectors >> 8);
            resp_[resp_n_++] = static_cast<u8>(sectors >> 16);
            resp_[resp_n_++] = static_cast<u8>(sectors >> 24);
        }
        break;
    case 0x27: // 认证（简化：直接通过）
        authed_ = true;
        resp_[resp_n_++] = 0x00;
        break;
    default:
        resp_[resp_n_++] = 0x00;
        break;
    }
    cmd_n_ = 0;
}

// =============================================================================
//  MMIO（SIO2 记忆卡端口，绝对地址）
// =============================================================================
bool MemoryCard::mmio_read8(u32 paddr, u8& out) {
    if (paddr >= 0x1F801840u && paddr < 0x1F801900u) {
        out = sio2_read();
        return true;
    }
    return false;
}

bool MemoryCard::mmio_write8(u32 paddr, u8 val) {
    if (paddr >= 0x1F801840u && paddr < 0x1F801900u) {
        sio2_write(val);
        return true;
    }
    return false;
}

} // namespace vsr
