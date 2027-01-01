// =============================================================================
//  VESPERA PS2 模拟器 —— CDVD 实现
//  文件: src/cdvd.cpp
// =============================================================================
#include "vsr/cdvd.h"
#include "vsr/sif.h"
#include "vsr/iop.h"
#include "vsr/platform.h"
#include "vsr/logger.h"
#include <cstring>

namespace vsr {

CDVD::CDVD() = default;
CDVD::~CDVD() = default;

void CDVD::init(Sif* sif, IOP* iop) { sif_ = sif; iop_ = iop; reset(); }

void CDVD::reset() {
    cmd_ = status_ = result_ = 0;
    lba_ = count_ = cur_lba_ = 0;
    sectors_left_ = 0;
    sector_valid_ = false;
    state_ = 0;
    delay_ = 0;
    cmd_qn_ = 0;
    nparam_n_ = 0;
    disc_type_ = 0;
    std::memset(sector_buf_, 0, sizeof(sector_buf_));
}

// -----------------------------------------------------------------------------
// 装载 ISO：探测扇区大小，判定盘片类型
//   DVD 镜像通常 > 1GB；CD 镜像 < 700MB。
//   这里只是给 BIOS 一个“合理”的类型值，不影响实际读数据。
// -----------------------------------------------------------------------------
bool CDVD::mount(const std::string& iso_path) {
    if (!fs_.open(iso_path)) return false;
    iso_path_ = iso_path;

    std::FILE* f = fopen_utf8(iso_path, "rb");
    u64 file_size = 0;
    if (f) {
        std::fseek(f, 0, SEEK_END);
        const long end = std::ftell(f);
        if (end > 0) file_size = static_cast<u64>(end);
        std::fclose(f);
    }
    disc_type_ = (file_size > 800ull * 1024 * 1024) ? 0x14 : 0x12;   // DVD / CD
    status_ = 0x02;   // ready
    VSR_INFO(CDVD, "光盘装载: '%s' 类型=0x%02X 大小=%llu MB 扇区=%u",
             iso_path.c_str(), disc_type_,
             (unsigned long long)(file_size / (1024 * 1024)), fs_.sector_size());
    return true;
}

void CDVD::unmount() {
    fs_.close();
    iso_path_.clear();
    reset();
}

// =============================================================================
//  MMIO：IOP 侧的 8bit 寄存器
//   0x1F801800 (offset 0) = 状态 / 命令触发（N 命令）
//   0x1F801801 (offset 1) = 结果 / 参数
//   0x1F801802 (offset 2) = 命令参数
//   0x1F801803 (offset 3) = 磁盘类型 / 错误
// =============================================================================
bool CDVD::mmio_read8(u32 offset, u8& out) {
    switch (offset & 0xF) {
    case 0x0: out = read_status(); return true;
    case 0x1: out = read_result(); return true;
    case 0x2: out = (nparam_n_ > 0) ? nparams_[0] : 0; return true;
    case 0x3: out = disc_type_; return true;
    case 0x4: out = static_cast<u8>(cur_lba_); return true;
    case 0x5: out = static_cast<u8>(cur_lba_ >> 8); return true;
    case 0x6: out = static_cast<u8>(cur_lba_ >> 16); return true;
    case 0x7: out = static_cast<u8>(cur_lba_ >> 24); return true;
    case 0x8: out = 0; return true;   // 无错误
    default: out = 0; return true;
    }
}

bool CDVD::mmio_write8(u32 offset, u8 val) {
    switch (offset & 0xF) {
    case 0x0:
        // 写命令并触发
        write_command(val);
        return true;
    case 0x1:
        result_ = val;
        return true;
    case 0x2:
        if (nparam_n_ < 16) nparams_[nparam_n_++] = val;
        return true;
    case 0x4: cur_lba_ = (cur_lba_ & 0xFFFFFF00u) | val; lba_ = cur_lba_; return true;
    case 0x5: cur_lba_ = (cur_lba_ & 0xFFFF00FFu) | (static_cast<u32>(val) << 8);  lba_ = cur_lba_; return true;
    case 0x6: cur_lba_ = (cur_lba_ & 0xFF00FFFFu) | (static_cast<u32>(val) << 16); lba_ = cur_lba_; return true;
    case 0x7: cur_lba_ = (cur_lba_ & 0x00FFFFFFu) | (static_cast<u32>(val) << 24); lba_ = cur_lba_; return true;
    case 0x8: count_ = val; return true;
    default: return true;
    }
}

u8 CDVD::read_status() {
    // bit0=busy / bit1=ready / bit6=数据可读
    u8 s = status_;
    if (state_ != 0) s |= 1;
    if (sector_valid_) s |= 0x40;
    return s;
}

u8 CDVD::read_result() { return result_; }

void CDVD::write_command(u8 cmd) {
    static int cmd_n = 0;
    if (++cmd_n <= 40)
        VSR_INFO(CDVD, "CDVD 命令 #%d cmd=0x%02X lba=0x%08X count=%u",
                 cmd_n, cmd, cur_lba_, count_);
    cmd_ = cmd;
    nparam_n_ = 0;
    exec_command();
}

void CDVD::set_lba(u32 lba, u32 count) {
    lba_ = cur_lba_ = lba;
    count_ = count;
    sectors_left_ = count;
}

u32 CDVD::read_sectors(u8* dst, u32 max_bytes) {
    u32 total = 0;
    while (sectors_left_ > 0 && total + 2048 <= max_bytes) {
        const u32 n = fs_.read_sectors(cur_lba_, 1, sector_buf_);
        if (n != 2048) break;
        std::memcpy(dst + total, sector_buf_, 2048);
        total += 2048;
        ++cur_lba_;
        --sectors_left_;
        sector_valid_ = true;
    }
    return total;
}

// =============================================================================
//  命令执行：机械延迟由 tick() 推进
// =============================================================================
void CDVD::exec_command() {
    switch (cmd_) {
    case 0x00: // NOP
        complete(0x00);
        break;
    case 0x01: // Reset
        reset();
        status_ = 0x02;
        complete(0x00);
        break;
    case 0x02: // Standby
    case 0x03: // Stop
    case 0x04: // Pause
        complete(0x00);
        break;
    case 0x05: // Seek
        state_ = 1;
        delay_ = 40000;    // ~1ms @36.864MHz
        result_ = 0x01;
        break;
    case 0x06: // Read (N 命令)
    case 0x08: // ReadCDDA
        if (!mounted()) { complete(0xFF); break; }
        // 参数里通常带 LBA(4B) 与扇区数(4B)
        if (nparam_n_ >= 8) {
            lba_ = static_cast<u32>(nparams_[0]) | (static_cast<u32>(nparams_[1]) << 8) |
                   (static_cast<u32>(nparams_[2]) << 16) | (static_cast<u32>(nparams_[3]) << 24);
            count_ = static_cast<u32>(nparams_[4]) | (static_cast<u32>(nparams_[5]) << 8);
        }
        if (count_ == 0) count_ = 1;
        cur_lba_ = lba_;
        sectors_left_ = count_;
        state_ = 2;
        delay_ = 80000;    // 模拟寻道 + 首扇区延迟
        result_ = 0x01;
        status_ |= 0x01;
        break;
    case 0x0B: // GetDiscType
        complete(disc_type_);
        break;
    case 0x0C: // GetError
        complete(0x00);
        break;
    case 0x0D: // GetToc —— 返回空 TOC
        complete(0x00);
        break;
    default:
        VSR_WARN(CDVD, "未知命令 0x%02X", cmd_);
        complete(0x00);
        break;
    }
}

void CDVD::complete(u8 result) {
    result_ = result;
    status_ = (status_ & ~0x01u) | 0x02u;   // 清 busy，置 ready
    state_ = 0;
    delay_ = 0;
    // 通过 SIF 通知 IOP：命令完成
    if (sif_) sif_->iop_write(static_cast<u32>(result_) | 0x10000000u);
    if (iop_) iop_->cdvd_irq();
}

void CDVD::tick(u64 iop_cycles) {
    if (state_ == 0) return;
    if (delay_ > iop_cycles) { delay_ -= iop_cycles; return; }
    delay_ = 0;

    if (state_ == 1) {           // 寻道完成
        sector_valid_ = false;
        complete(0x00);
    } else if (state_ == 2) {    // 读完成：把扇区放进缓冲并置 DMA 就绪
        const u32 n = fs_.read_sectors(cur_lba_, 1, sector_buf_);
        if (n == 2048) {
            sector_valid_ = true;
            if (sif_) sif_->iop_write(static_cast<u32>(cur_lba_) | 0x20000000u);
            complete(0x00);
        } else {
            complete(0xFF);
        }
    }
}

} // namespace vsr
