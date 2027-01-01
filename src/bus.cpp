// =============================================================================
//  VESPERA PS2 模拟器 —— 总线实现
//  文件: src/bus.cpp
//
//  【地址译码流程】
//    1) 虚拟地址 -> 物理地址（phys_addr，把 KSEG0/KSEG1 折叠掉）
//    2) 按物理地址的高位 nibble 做区间判断
//    3) RAM 走 memcpy 直通，寄存器区走 MMIODevice 虚分派
//
//  【异常哲学】
//    真实的 PS2 在访问非法地址时会触发 Bus Error 异常，BIOS 会挂起。
//    我们在仿真里不抛异常（会打断整帧），而是：
//      * 返回 0
//      * 累加 unmapped 计数
//      * 前若干次打 Warn 日志（后面静默，避免刷屏）
//    这对调试更友好 —— 大多数游戏在启动阶段都会探几个未映射地址。
// =============================================================================
#include "vsr/bus.h"
#include "vsr/logger.h"
#include "vsr/gs.h"
#include "vsr/spu2.h"
#include "vsr/cdvd.h"
#include "vsr/pad.h"
#include "vsr/memcard.h"
#include "vsr/vu.h"
#include "vsr/ee.h"
#include "vsr/iop.h"
#include "vsr/dmac.h"
#include "vsr/sif.h"

namespace vsr {

Bus::Bus() = default;
Bus::~Bus() = default;

// -----------------------------------------------------------------------------
// MMIO 分派：EE 侧物理地址
// -----------------------------------------------------------------------------
bool Bus::mmio_read(u32 paddr, AccessType, int width, u64& out) {
    out = 0;

    // ---- EE 内部寄存器区 0x1000_0000 ~ 0x1000_FFFF ----
    if (paddr >= EE_REG_BASE && paddr < 0x10100000u) {
        const u32 off = paddr - EE_REG_BASE;
        // DMAC
        if (paddr >= EE_DMAC_BASE && paddr < EE_DMAC_BASE + 0x1000u && dmac_) {
            if (width == 32) { u32 v = 0; if (dmac_->mmio_read32(paddr - EE_DMAC_BASE, v)) { out = v; return true; } }
        }
        // EE 定时器：真实布局 4 个 timer 各占 0x800 字节，基址 0x10000000。
        //   timer0=0x10000000, timer1=0x10000800, timer2=0x10001000, timer3=0x10001800
        //   每个 timer 内 COUNT=+0x0, MODE=+0x10, COMP=+0x20, HOLD=+0x30
        // BIOS 引导用 timer0 做延时（写 MODE=0x83 后轮询 COUNT）。
        // The game's generated SifCallRpc stub reuses timer3 COMP (0x10001820)
        // as the RPC completion mailbox. Return the IOP-published value there.
        // Writes from the EE go through timer_write32 and are intercepted below.
        if (sif_ && paddr == 0x10001820u && width == 32) {
            out = sif_->rpc_mailbox();
            return true;
        }
        if (ee_ && paddr >= 0x10000000u && paddr < 0x10002000u && width == 32) {
            const u32 tofs = paddr - 0x10000000u;
            const u32 idx = tofs >> 11;          // /0x800
            const u32 reg = (tofs & 0x7FF) >> 4; // COUNT/MODE/COMP/HOLD（0..3）
            if (idx < 4) {
                u32 v = 0;
                if (ee_->timer_read32(idx * 0x10 + reg, v)) { out = v; return true; }
            }
            out = 0; return true;
        }
        // INTC: I_STAT = 0x1000F000 (write 1 to clear), I_MASK = 0x1000F010.
        // The old check used EE_REG_BASE + 0x0F00 (0x10000F00), which sits inside
        // the timer block, so the real INTC was never reachable and I_STAT always
        // read back 0. Guest code at EE 0x00317570 writes 4 here and then spins on
        // bit 2, waiting for that interrupt to be delivered again.
        if (ee_ && paddr >= 0x1000F000u && paddr < 0x1000F020u && width == 32) {
            u32 v = 0;
            const u32 ofs = (paddr == 0x1000F000u) ? 0u : 1u;
            if (ee_->intc_read32(ofs, v)) {
                static u32 n = 0;
                if (++n <= 10)
                    VSR_INFO(EE, "INTC r32: [0x%08X] -> 0x%08X (PC=0x%08X)", paddr, v, (u32)ee_->pc());
                out = v; return true;
            }
        }
        // SIF / SBUS registers (EE side) 0x1000F200..0x1000F4FF
        if (sif_ && paddr >= 0x1000F200u && paddr < 0x1000F500u) {
            {
                static u32 n = 0;
                if (++n <= 60)
                    VSR_INFO(EE, "SIFMMIO r32: [0x%08X] -> (PC=0x%08X)",
                             paddr, ee_ ? (u32)ee_->pc() : 0);
            }
            switch (paddr) {
            case 0x1000F200u: out = sif_->mscom(); return true;   // MSCOM (EE->IOP main)
            case 0x1000F210u: out = sif_->smcom(); return true;   // SMCOM (IOP->EE main)
            case 0x1000F220u: out = 0x10000u; return true;        // MSFLG (EE side ready)
            case 0x1000F230u: out = 0x10000u; return true;        // SMFLG (IOP side ready hint)
            case 0x1000F240u: out = 0x00000002u; return true;     // SIF_CTRL (initialized-ish)
            case 0x1000F260u: out = 0x00010000u; return true;     // compat status slot
            case 0x1000F300u: case 0x1000F310u: case 0x1000F320u: case 0x1000F330u:
            case 0x1000F340u: case 0x1000F350u: case 0x1000F360u: case 0x1000F370u:
                out = 0; return true;                             // DMA/queue status placeholders
            case 0x1000F380u: // EE side FIFO read (SIF0 data)
            case 0x1000F3C0u: {
                u32 v = 0;
                if (sif_->ee_read(v)) out = v; else out = 0;
                return true;
            }
            // MCH 内存控制器寄存器（BIOS 引导轮询 RDRAM 初始化状态）
            // MCH_RICM=0x1000F430, MCH_DRD=0x1000F440。
            // BIOS 在 0x9FC42A5C `bltz $v1,loop` 轮询 MCH_RICM 的 bit31：置位=仍在初始化，
            // 清零=就绪。故返回 bit31=0 让轮询退出（返回 0xFFFFFFFF 会死循环）。
            case 0x1000F430u: out = 0x00000000u; return true;
            case 0x1000F440u: out = 0x00000000u; return true;
            default:
                out = 0; return true;
            }
        }
        (void)off;
        out = 0;
        return true;
    }

    // ---- VU0 / VU1 ----
    if (paddr >= VU0_BASE && paddr < VU0_BASE + 0x10000u) {
        if (vu0_ && width == 32) { u32 v = 0; if (vu0_->mmio_read32(paddr - VU0_BASE, v)) { out = v; return true; } }
        out = 0; return true;
    }
    if (paddr >= VU1_BASE && paddr < VU1_BASE + 0x10000u) {
        if (vu1_ && width == 32) { u32 v = 0; if (vu1_->mmio_read32(paddr - VU1_BASE, v)) { out = v; return true; } }
        out = 0; return true;
    }

    // ---- GIF (在 EE 寄存器区内，单独处理) ----
    if (paddr >= 0x10003000u && paddr < 0x10004000u) {
        // GIF 由 DMAC 通道 2 驱动，寄存器读回通常返回 0
        out = 0; return true;
    }

    // ---- GS 特权寄存器 0x1200_0000 ~ 0x1200_0FFF ----
    if (paddr >= 0x12000000u && paddr < 0x12001000u) {
        if (gs_ && width == 32) {
            u32 v = 0;
            if (gs_->priv_read32(paddr - 0x12000000u, v)) { out = v; return true; }
        }
        out = 0; return true;
    }

    // ---- IOP 内存窗口 0x1C00_0000 ----
    if (paddr >= IOP_RAM_BASE && paddr < IOP_RAM_BASE + iop_ram_size_) {
        const u32 off = (paddr - IOP_RAM_BASE) & (iop_ram_size_ - 1);
        switch (width) {
            case 8:  out = iop_ram_[off]; return true;
            case 16: out = rd16(iop_ram_ + off); return true;
            case 32: out = rd32(iop_ram_ + off); return true;
            case 64: out = rd64(iop_ram_ + off); return true;
        }
        return true;
    }

    // ---- IOP 外设寄存器 0x1F80_0000 ~ 0x1FB0_0000 ----
    if (paddr >= IOP_REG_BASE && paddr < 0x1FB00000u) {
        const u32 off = paddr - IOP_REG_BASE;
        // SPU2
        if (spu2_ && paddr >= SPU2_BASE && paddr < SPU2_BASE + 0x1000u) {
            if (width == 16) { u16 v; if (spu2_->mmio_read16(paddr - SPU2_BASE, v)) { out = v; return true; } }
            if (width == 32) { u32 v; if (spu2_->mmio_read32(paddr - SPU2_BASE, v)) { out = v; return true; } }
        }
        // CDVD
        if (cdvd_ && paddr >= IOP_CDVD_BASE && paddr < IOP_CDVD_BASE + 0x10u) {
            if (width == 8) { u8 v; if (cdvd_->mmio_read8(paddr - IOP_CDVD_BASE, v)) { out = v; return true; } }
            if (width == 32) { u8 v; if (cdvd_->mmio_read8(paddr - IOP_CDVD_BASE, v)) { out = v; return true; } }
        }
        // PAD / SIO2
        if (pad_ && ((paddr >= IOP_SIO2_BASE && paddr < IOP_SIO2_BASE + 0x100u) ||
                     (paddr >= IOP_PAD_BASE && paddr < IOP_PAD_BASE + 0x40u))) {
            if (width == 32) { u32 v; if (pad_->mmio_read32(paddr, v)) { out = v; return true; } }
        }
        // MemoryCard
        if (mc_ && paddr >= 0x1F801800u + 0x0C0u && paddr < 0x1F802000u) {
            if (width == 8) { u8 v; if (mc_->mmio_read8(paddr, v)) { out = v; return true; } }
        }
        if (iop_ && width == 32) {
            u32 v = 0;
            if (iop_->mmio_read32(off, v)) { out = v; return true; }
        }
        if (iop_ && width == 8) {
            u8 v = 0;
            if (iop_->mmio_read8(off, v)) { out = v; return true; }
        }
        out = 0; return true;
    }

    // ---- BIOS 0x1FC0_0000 ----
    if (paddr >= BIOS_BASE && paddr < BIOS_BASE + 0x400000u) {
        if (!bios_ || bios_size_ == 0) { out = 0; return true; }
        u32 off = (paddr - BIOS_BASE) % bios_size_;   // 2MB BIOS 会在 4MB 空间里重复映射
        switch (width) {
            case 8:  out = bios_[off]; return true;
            case 16: out = rd16(bios_ + off); return true;
            case 32: out = rd32(bios_ + off); return true;
            case 64: out = rd64(bios_ + off); return true;
        }
        return true;
    }

    return false;   // 未映射
}

bool Bus::mmio_write(u32 paddr, AccessType, int width, u64 val) {
    // ---- EE 内部寄存器 ----
    if (paddr >= EE_REG_BASE && paddr < 0x10100000u) {
        if (paddr >= EE_DMAC_BASE && paddr < EE_DMAC_BASE + 0x1000u && dmac_ && width == 32) {
            if (dmac_->mmio_write32(paddr - EE_DMAC_BASE, static_cast<u32>(val))) return true;
        }
        // SifCallRpc publishes the request rec_id to the RPC mailbox.
        if (sif_ && paddr == 0x10001820u && width == 32) {
            sif_->request_rpc(static_cast<u32>(val));
            // Still update the underlying timer3 COMP so other readers see it.
        }
        // EE 定时器（真实布局，见 mmio_read 注释）
        if (ee_ && paddr >= 0x10000000u && paddr < 0x10002000u && width == 32) {
            const u32 tofs = paddr - 0x10000000u;
            const u32 idx = tofs >> 11;
            const u32 reg = (tofs & 0x7FF) >> 4;
            if (idx < 4) {
                const u32 tv = static_cast<u32>(val);
                static u32 tm_n = 0;
                if (paddr == 0x10000010u && ++tm_n <= 3)
                    VSR_INFO(EE, "Timer0 MODE <= 0x%08X (BIOS 启动延时)", tv);
                if (ee_->timer_write32(idx * 0x10 + reg, tv)) return true;
            }
            return true;
        }
        if (ee_ && paddr >= 0x1000F000u && paddr < 0x1000F020u && width == 32) {
            const u32 ofs = (paddr == 0x1000F000u) ? 0u : 1u;
            if (ee_->intc_write32(ofs, static_cast<u32>(val))) {
                static u32 n = 0;
                if (++n <= 10)
                    VSR_INFO(EE, "INTC w32: [0x%08X] <= 0x%08X (PC=0x%08X)", paddr, (u32)val, (u32)ee_->pc());
                return true;
            }
        }
        // SIF / SBUS registers (EE side)
        if (sif_ && paddr >= 0x1000F200u && paddr < 0x1000F500u) {
            {
                static u32 n = 0;
                if (++n <= 60)
                    VSR_INFO(EE, "SIFMMIO w32: [0x%08X] <= 0x%08X (PC=0x%08X)",
                             paddr, (u32)val, ee_ ? (u32)ee_->pc() : 0);
            }
            switch (paddr) {
            case 0x1000F200u: sif_->set_mscom(static_cast<u32>(val)); return true;
            case 0x1000F210u: sif_->set_smcom(static_cast<u32>(val)); return true;
            case 0x1000F220u: /* MSFLG write */ return true;
            case 0x1000F230u: /* SMFLG write */ return true;
            case 0x1000F240u: /* CTRL */ return true;
            case 0x1000F380u:
            case 0x1000F3C0u:
                sif_->ee_write(static_cast<u32>(val));
                return true;
            default:
                return true;
            }
        }
        return true;
    }

    // ---- VU0 / VU1 ----
    if (paddr >= VU0_BASE && paddr < VU0_BASE + 0x10000u) {
        if (vu0_ && width == 32) {
            if (vu0_->mmio_write32(paddr - VU0_BASE, static_cast<u32>(val))) return true;
        }
        return true;
    }
    if (paddr >= VU1_BASE && paddr < VU1_BASE + 0x10000u) {
        if (vu1_ && width == 32) {
            if (vu1_->mmio_write32(paddr - VU1_BASE, static_cast<u32>(val))) return true;
        }
        return true;
    }

    // ---- GS 特权寄存器 ----
    if (paddr >= 0x12000000u && paddr < 0x12001000u) {
        if (gs_ && width == 32) {
            if (gs_->priv_write32(paddr - 0x12000000u, static_cast<u32>(val))) return true;
        }
        return true;
    }

    // ---- IOP 内存窗口 ----
    if (paddr >= IOP_RAM_BASE && paddr < IOP_RAM_BASE + iop_ram_size_) {
        const u32 off = (paddr - IOP_RAM_BASE) & (iop_ram_size_ - 1);
        switch (width) {
            case 8:  iop_ram_[off] = static_cast<u8>(val); return true;
            case 16: wr16(iop_ram_ + off, static_cast<u16>(val)); return true;
            case 32: wr32(iop_ram_ + off, static_cast<u32>(val)); return true;
            case 64: wr64(iop_ram_ + off, val); return true;
        }
        return true;
    }

    // ---- IOP 外设 ----
    if (paddr >= IOP_REG_BASE && paddr < 0x1FB00000u) {
        const u32 off = paddr - IOP_REG_BASE;
        if (spu2_ && paddr >= SPU2_BASE && paddr < SPU2_BASE + 0x1000u) {
            if (width == 16) { if (spu2_->mmio_write16(paddr - SPU2_BASE, static_cast<u16>(val))) return true; }
            if (width == 32) { if (spu2_->mmio_write32(paddr - SPU2_BASE, static_cast<u32>(val))) return true; }
        }
        if (cdvd_ && paddr >= IOP_CDVD_BASE && paddr < IOP_CDVD_BASE + 0x10u) {
            if (cdvd_->mmio_write8(paddr - IOP_CDVD_BASE, static_cast<u8>(val))) return true;
        }
        if (pad_ && ((paddr >= IOP_SIO2_BASE && paddr < IOP_SIO2_BASE + 0x100u) ||
                     (paddr >= IOP_PAD_BASE && paddr < IOP_PAD_BASE + 0x40u))) {
            if (pad_->mmio_write32(paddr, static_cast<u32>(val))) return true;
        }
        if (mc_ && paddr >= 0x1F801840u && paddr < 0x1F802000u) {
            if (mc_->mmio_write8(paddr, static_cast<u8>(val))) return true;
        }
        if (iop_) {
            if (width == 32 && iop_->mmio_write32(off, static_cast<u32>(val))) return true;
            if (width == 8  && iop_->mmio_write8(off, static_cast<u8>(val))) return true;
        }
        return true;
    }

    // ---- BIOS 只读：写忽略 ----
    if (paddr >= BIOS_BASE && paddr < BIOS_BASE + 0x400000u)
        return true;

    return false;
}

// -----------------------------------------------------------------------------
// 统一入口：虚拟地址 -> 物理地址 -> 分派
// -----------------------------------------------------------------------------
// ScratchPad 哨兵地址判断（EE::mmu_translate 把 SPR 映射翻译到此）
static inline bool is_scratch(u32 p) { return p >= Bus::SCRATCH_PHYS_BASE && p < Bus::SCRATCH_PHYS_BASE + Bus::SCRATCH_SIZE; }

u8 Bus::read8(u32 vaddr) {
    const u32 p = phys_addr(vaddr);
    if (p < ee_ram_size_) return ee_ram_[p];
    if (is_scratch(p)) return scratch_[p - SCRATCH_PHYS_BASE];
    u64 out = 0;
    if (mmio_read(p, AccessType::Read, 8, out)) return static_cast<u8>(out);
    unmapped_reads++; last_bad_addr = vaddr;
    return 0;
}

u16 Bus::read16(u32 vaddr) {
    const u32 p = phys_addr(vaddr);
    if (p + 2 <= ee_ram_size_) return rd16(ee_ram_ + p);
    if (is_scratch(p)) return rd16(scratch_ + (p - SCRATCH_PHYS_BASE));
    u64 out = 0;
    if (mmio_read(p, AccessType::Read, 16, out)) return static_cast<u16>(out);
    unmapped_reads++; last_bad_addr = vaddr; return 0;
}

u32 Bus::read32(u32 vaddr) {
    const u32 p = phys_addr(vaddr);
    if (p + 4 <= ee_ram_size_) return rd32(ee_ram_ + p);
    if (is_scratch(p)) return rd32(scratch_ + (p - SCRATCH_PHYS_BASE));
    u64 out = 0;
    if (mmio_read(p, AccessType::Read, 32, out)) return static_cast<u32>(out);
    unmapped_reads++; last_bad_addr = vaddr; return 0;
}

u64 Bus::read64(u32 vaddr) {
    const u32 p = phys_addr(vaddr);
    if (p + 8 <= ee_ram_size_) return rd64(ee_ram_ + p);
    if (is_scratch(p)) return rd64(scratch_ + (p - SCRATCH_PHYS_BASE));
    u64 out = 0;
    if (mmio_read(p, AccessType::Read, 64, out)) return out;
    unmapped_reads++; last_bad_addr = vaddr; return 0;
}

void Bus::write8(u32 vaddr, u8 v) {
    const u32 p = phys_addr(vaddr);
    if (p < ee_ram_size_) { ee_ram_[p] = v; return; }
    if (is_scratch(p)) { scratch_[p - SCRATCH_PHYS_BASE] = v; return; }
    if (mmio_write(p, AccessType::Write, 8, v)) return;
    unmapped_writes++; last_bad_addr = vaddr;
}

void Bus::write16(u32 vaddr, u16 v) {
    const u32 p = phys_addr(vaddr);
    if (p + 2 <= ee_ram_size_) { wr16(ee_ram_ + p, v); return; }
    if (is_scratch(p)) { wr16(scratch_ + (p - SCRATCH_PHYS_BASE), v); return; }
    if (mmio_write(p, AccessType::Write, 16, v)) return;
    unmapped_writes++; last_bad_addr = vaddr;
}

void Bus::write32(u32 vaddr, u32 v) {
    const u32 p = phys_addr(vaddr);
    if (p + 4 <= ee_ram_size_) { wr32(ee_ram_ + p, v); return; }
    if (is_scratch(p)) { wr32(scratch_ + (p - SCRATCH_PHYS_BASE), v); return; }
    if (mmio_write(p, AccessType::Write, 32, v)) return;
    unmapped_writes++; last_bad_addr = vaddr;
}

void Bus::write64(u32 vaddr, u64 v) {
    const u32 p = phys_addr(vaddr);
    if (p + 8 <= ee_ram_size_) { wr64(ee_ram_ + p, v); return; }
    if (is_scratch(p)) { wr64(scratch_ + (p - SCRATCH_PHYS_BASE), v); return; }
    if (mmio_write(p, AccessType::Write, 64, v)) return;
    unmapped_writes++; last_bad_addr = vaddr;
}

// -----------------------------------------------------------------------------
// 128 位访问：LQ / SQ 指令专用
//   注意：PS2 上 LQ/SQ 要求 16 字节对齐，非对齐行为未定义。
//   我们这里“容忍”非对齐（把地址向下对齐），因为有些游戏的自制代码会这么干。
// -----------------------------------------------------------------------------
Reg128 Bus::read128(u32 vaddr) {
    Reg128 r;
    const u32 a = vaddr & ~15u;
    const u32 p = phys_addr(a);
    if (p + 16 <= ee_ram_size_) {
        std::memcpy(&r, ee_ram_ + (p & EE_RAM_MASK), 16);
        return r;
    }
    // 越界：逐 64 位走 MMIO（更慢但安全）
    r.lo = read64(a);
    r.hi = read64(a + 8);
    return r;
}

void Bus::write128(u32 vaddr, const Reg128& v) {
    const u32 a = vaddr & ~15u;
    const u32 p = phys_addr(a);
    // 【诊断】监视 RAM 代码区 qword 首字清零
    if (p >= 0xD00u && p <= 0xE40u && ee_ram_) {
        const u32 old0 = rd32(ee_ram_ + p);
        if (v.v[0] == 0 && old0 != 0)
            VSR_ERROR(EE, "!!! SQ 清零 RAM[0x%03X] 首字 (旧=0x%08X) PC=0x%08X v={%08X,%08X,%08X,%08X}",
                      p, old0, ee_ ? (u32)ee_->pc() : 0, v.v[0], v.v[1], v.v[2], v.v[3]);
    }
    if (p + 16 <= ee_ram_size_) {
        std::memcpy(ee_ram_ + (p & EE_RAM_MASK), &v, 16);
        return;
    }
    write64(a, v.lo);
    write64(a + 8, v.hi);
}

// -----------------------------------------------------------------------------
// IOP 侧访问：IOP 的地址空间和 EE 不同
//   0x0000_0000 ~ 0x001F_FFFF  -> IOP RAM (2MB)
//   0x1F80_0000 ~              -> IOP 外设
//   0x1FC0_0000 ~              -> BIOS
// IOP 也会用 KSEG0/KSEG1 地址取指（复位向量 0xBFC00000 = KSEG1）。
// 必须先把高 3 位折叠掉，否则取指永远落到 MMIO 空洞、读到 0 -> PC 跑飞。
static inline u32 iop_phys(u32 addr) { return addr & 0x1FFFFFFFu; }

// ---- IOP cache control ----
// CCR lives at 0xFFFE0130 (physical 0x1FFE0130). Bit 2 means "isolate cache":
// accesses to the low 4KB then hit the cache scratchpad instead of main RAM.
// BIOS flushes its cache with stores of 0 into 0x0..0xFF0 while isolated.
// Without isolation those stores land in RAM and erase whatever was loaded at
// the start of memory (the mis-diagnosed "BSS clears the module code" bug).
static constexpr u32 kIopCcrAddr      = 0x1FFE0130u;
static constexpr u32 kIopCacheIsolate = 0x0004u;
static constexpr u32 kIopCacheSize    = 0x1000u;

//  0x0000_0000 ~ 0x001F_FFFF  -> IOP RAM (2MB)
//  0x1F80_0000 ~              -> IOP 外设
//  0x1FC0_0000 ~              -> BIOS
// -----------------------------------------------------------------------------
u8 Bus::iop_read8(u32 paddr) {
    paddr = iop_phys(paddr);
#ifndef VSR_IOP_CCR_OFF
    if (paddr == kIopCcrAddr) return static_cast<u8>(iop_ccr_);
    if ((iop_ccr_ & kIopCacheIsolate) && paddr < kIopCacheSize) return iop_cache_[paddr];
#endif
    if (paddr < iop_ram_size_) return iop_ram_[paddr];
    if (paddr >= 0x1FC00000u && bios_) return bios_[(paddr - 0x1FC00000u) % bios_size_];
    if (paddr >= 0x1F800000u && paddr < 0x1FB00000u) {
        u64 out = 0;
        if (mmio_read(paddr, AccessType::Read, 8, out)) return static_cast<u8>(out);
    }
    return 0;
}

u16 Bus::iop_read16(u32 paddr) {
    paddr = iop_phys(paddr);
#ifndef VSR_IOP_CCR_OFF
    if ((iop_ccr_ & kIopCacheIsolate) && paddr + 2 <= kIopCacheSize) return rd16(iop_cache_ + paddr);
#endif
    if (paddr + 2 <= iop_ram_size_) return rd16(iop_ram_ + paddr);
    if (paddr >= 0x1FC00000u && bios_) return rd16(bios_ + (paddr - 0x1FC00000u) % bios_size_);
    u64 out = 0;
    if (mmio_read(paddr, AccessType::Read, 16, out)) return static_cast<u16>(out);
    return 0;
}

u32 Bus::iop_read32(u32 paddr) {
    paddr = iop_phys(paddr);
#ifndef VSR_IOP_CCR_OFF
    if (paddr == kIopCcrAddr) return iop_ccr_;
    if ((iop_ccr_ & kIopCacheIsolate) && paddr + 4 <= kIopCacheSize) return rd32(iop_cache_ + paddr);
#endif
    if (paddr + 4 <= iop_ram_size_) return rd32(iop_ram_ + paddr);
    // 【关键修复】IOP 取指/读数据也会访问 BIOS (0x1FC00000)。
    // 旧代码漏了这条，导致 IOP 从 0xBFC00000 读到全 0、PC 一路跑飞到 0xC2Exxxxx。
    if (paddr >= 0x1FC00000u && bios_)
        return rd32(bios_ + ((paddr - 0x1FC00000u) % bios_size_));
    u64 out = 0;
    if (mmio_read(paddr, AccessType::Read, 32, out)) return static_cast<u32>(out);
    return 0;
}

void Bus::iop_write8(u32 paddr, u8 v) {
    paddr = iop_phys(paddr);
#ifndef VSR_IOP_CCR_OFF
    if (paddr == kIopCcrAddr) { iop_ccr_ = v; return; }
    if ((iop_ccr_ & kIopCacheIsolate) && paddr < kIopCacheSize) { iop_cache_[paddr] = v; return; }
#endif
    if (paddr < iop_ram_size_) { iop_ram_[paddr] = v; return; }
    mmio_write(paddr, AccessType::Write, 8, v);
}

void Bus::iop_write16(u32 paddr, u16 v) {
    paddr = iop_phys(paddr);
#ifndef VSR_IOP_CCR_OFF
    if ((iop_ccr_ & kIopCacheIsolate) && paddr + 2 <= kIopCacheSize) { wr16(iop_cache_ + paddr, v); return; }
#endif
    if (paddr + 2 <= iop_ram_size_) { wr16(iop_ram_ + paddr, v); return; }
    mmio_write(paddr, AccessType::Write, 16, v);
}

void Bus::iop_write32(u32 paddr, u32 v) {
    paddr = iop_phys(paddr);
#ifndef VSR_IOP_CCR_OFF
    if (paddr == kIopCcrAddr) {
#ifdef VSR_IOP_CCR_TRACE
        static u32 n = 0;
        if (++n <= 8) VSR_INFO(IOP, "CCR write 0x%08X (PC=0x%08X)", v, iop_ ? iop_->pc() : 0);
#endif
        iop_ccr_ = v; return;
    }
    if ((iop_ccr_ & kIopCacheIsolate) && paddr + 4 <= kIopCacheSize) { wr32(iop_cache_ + paddr, v); return; }
#endif
    // 【诊断】监视 IOP 模块链表头 RAM[0x100]（BIOS loadcore 建立）
    if (paddr == 0x100u && v != 0) {
        static u32 n = 0;
        if (++n <= 5)
            VSR_INFO(IOP, "模块链表头 RAM[0x100] <= 0x%08X (PC=0x%08X)", v, iop_ ? iop_->pc() : 0);
    }
    if (paddr + 4 <= iop_ram_size_) { wr32(iop_ram_ + paddr, v); return; }
    mmio_write(paddr, AccessType::Write, 32, v);
}

} // namespace vsr
