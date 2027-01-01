// =============================================================================
//  VESPERA PS2 模拟器 —— CD/DVD 光驱
//  文件: include/vsr/cdvd.h
//
//  PS2 的 CDVD 是挂在 IOP 侧的一个命令驱动设备：
//    IOP 往 0x1F801800 的寄存器写命令码（N 命令 / S 命令），
//    通过 DMA 读扇区到 IOP RAM，再通过 SIF 转给 EE。
//
//  【本实现】
//    * 用 ISOFileSystem 做后端，扇区读取直接走 read_sectors()。
//    * 用状态机模拟“寻道 -> 读 -> 完成”的延迟，避免游戏轮询过快死循环。
//    * 维护一个扇区缓冲（读取后缓存），支持 cdRead / cdSeek / cdGetDiscType。
//    * 盘片类型：PS2 DVD (0x14) / PS2 CD (0x12) / PS1 CD (0x11)。
//
//  命令码（N 命令，写 0x1F801800 bit0=1 启动）：
//    0x00 NOP / 0x01 Reset / 0x02 Standby / 0x03 Stop
//    0x04 Pause / 0x05 Seek / 0x06 Read / 0x08 ReadCDDA
//    0x0B GetDiscType / 0x0C GetError / 0x0D GetToc ...
// =============================================================================
#pragma once

#include "vsr/common.h"
#include "vsr/bus.h"
#include "vsr/isofs.h"

namespace vsr {

class CDVD : public MMIODevice {
public:
    CDVD();
    ~CDVD();

    void init(class Sif* sif, class IOP* iop);
    void reset();

    // 装载 ISO（GUI 拖放 / 双击时调用）
    bool mount(const std::string& iso_path);
    void unmount();
    bool mounted() const { return fs_.is_open(); }
    const std::string& iso_path() const { return iso_path_; }

    // ---- MMIO（offset 相对 IOP_CDVD_BASE） ----
    bool mmio_read8(u32 offset, u8& out) override;
    bool mmio_write8(u32 offset, u8 val) override;
    const char* mmio_name() const override { return "CDVD"; }

    // ---- 命令接口（也可由 IOP 的 HLE 直接调） ----
    void  write_command(u8 cmd);
    u8    read_status();
    u8    read_result();
    void  set_lba(u32 lba, u32 count);
    // 把当前扇区数据写到目标缓冲（DMA 模拟）
    u32   read_sectors(u8* dst, u32 max_bytes);

    // ---- 时序推进（每 IOP 周期调用） ----
    void  tick(u64 iop_cycles);

    // ---- 元数据 ----
    u8    disc_type() const { return disc_type_; }
    const ISOFileSystem& fs() const { return fs_; }

private:
    void  exec_command();
    void  complete(u8 result);

    ISOFileSystem fs_;
    std::string iso_path_;
    class Sif* sif_ = nullptr;
    class IOP* iop_ = nullptr;

    u8  cmd_      = 0;
    u8  status_   = 0;      // bit0=busy, bit1=ready, bit7=error
    u8  result_   = 0;
    u8  disc_type_= 0;

    u32 lba_      = 0;
    u32 count_    = 0;
    u32 cur_lba_  = 0;
    u32 sectors_left_ = 0;
    u8  sector_buf_[2048];
    bool sector_valid_ = false;

    // 状态机：0=idle 1=seeking 2=reading 3=done
    int  state_   = 0;
    u64  delay_   = 0;      // 剩余 IOP 周期（模拟机械延迟）
    u8   cmd_queue_[16];
    int  cmd_qn_  = 0;

    // N 命令参数（由多次写寄存器拼出）
    u8   nparams_[16];
    int  nparam_n_ = 0;
};

} // namespace vsr
