// =============================================================================
//  VESPERA PS2 模拟器 —— 物理内存映射表
//  文件: include/vsr/memmap.h
//
//  【重要】这张表是整个模拟器的骨架。所有模块的地址都从这里取，
//  不要在别处硬编码魔数。PS2 的地址空间是统一的 32 位物理空间，
//  EE 侧和 IOP 侧看到的区域不同，但底层物理内存是同一块。
//
//  ┌──────────────────────────────────────────────────────────────────────┐
//  │  EE (R5900) 视角的物理地址映射                                        │
//  ├──────────────────┬──────────┬────────────────────────────────────────┤
//  │ 0x0000_0000      │  32 MB   │ EE 主内存 (RDRAM)                      │
//  │ 0x1000_0000      │ 64 KB    │ EE 内部寄存器 (TIMER/INTC/DMAC/...)     │
//  │   0x1000_8000    │          │   -> Timer (T0..T3)                     │
//  │   0x1000_A000    │          │   -> INTC (中断控制器)                  │
//  │   0x1000_E000    │          │   -> DMAC (DMA 控制器)                  │
//  │ 0x1100_0000      │ 16 KB    │ VU0 (微指令存储 + 数据存储 + 寄存器)    │
//  │ 0x1200_0000      │ 16 KB    │ VU1 (同上)                              │
//  │ 0x1300_0000      │ 16 KB    │ GS 特权寄存器 (PRIVREG)                 │
//  │ 0x1C00_0000      │  2 MB    │ IOP 内存 (R3000A 的 RAM)                │
//  │ 0x1C20_0000      │ 256 KB   │ IOP 外设寄存器镜像                       │
//  │   0x1F80_1000    │          │   -> Timer (IOP 侧)                     │
//  │   0x1F80_1800    │          │   -> SIF0/SIF1 (EE<IOP 通道)            │
//  │   0x1F80_2000    │          │   -> CDVD (光驱)                        │
//  │   0x1F80_1000..  │          │   -> SIO2 (手柄 / 记忆卡)               │
//  │ 0x1F90_0000      │  4 KB    │ SPU2 音频寄存器                          │
//  │ 0x1FC0_0000      │  4 MB    │ BIOS ROM (只读)                         │
//  └──────────────────┴──────────┴────────────────────────────────────────┘
//
//  BIOS 大小分两种：老版 4MB（0x1FC0_0000-0x1FFF_FFFF），
//  新版 2MB（0x1FC0_0000-0x1FDF_FFFF 有效，其余镜像）。
//  我们的规则：读越界一律返回 0，写 BIOS 区一律忽略。
// =============================================================================
#pragma once

#include "vsr/common.h"

namespace vsr {

// -----------------------------------------------------------------------------
// EE 主内存
// -----------------------------------------------------------------------------
constexpr u32 EE_RAM_SIZE      = 32u * 1024 * 1024;   // 0x02000000
constexpr u32 EE_RAM_MASK      = EE_RAM_SIZE - 1;

constexpr u32 EE_REG_BASE      = 0x10000000u;         // EE 内部寄存器
constexpr u32 VU0_BASE         = 0x11000000u;         // VU0
constexpr u32 VU1_BASE         = 0x12000000u;         // VU1
constexpr u32 GS_PRIV_BASE     = 0x13000000u;         // GS 特权寄存器
constexpr u32 IOP_RAM_BASE     = 0x1C000000u;         // IOP 内存窗口 (2MB)
constexpr u32 IOP_MEMCARD_BASE = 0x1C200000u;         // IOP 内存卡窗口
constexpr u32 SPU2_BASE        = 0x1F900000u;         // SPU2
constexpr u32 BIOS_BASE        = 0x1FC00000u;         // BIOS ROM
constexpr u32 BIOS_SIZE_4MB    = 4u * 1024 * 1024;
constexpr u32 BIOS_SIZE_2MB    = 2u * 1024 * 1024;

// EE 内部寄存器的子区域（相对 EE_REG_BASE 的偏移）
constexpr u32 EE_TIMER_OFS      = 0x0800u;   // 0x10000800
constexpr u32 EE_INTC_OFS       = 0x0A00u;   // 0x10000A00  (实际 0x1000F000，见下)
constexpr u32 EE_DMAC_OFS       = 0x0E00u;   // 0x10000E00  (实际 0x1000E000)

// 更准确的偏移（PS2 手册）：
//   Timer  0x10000800 ~ 0x100008FF
//   INTC   0x1000F000 ~ 0x1000F0FF
//   实际 PCSX2 使用: INTC=0x1000F000, DMAC=0x1000E000, TIMER=0x10000010? 
// 我们采用业界公认的布局：
constexpr u32 EE_INTC_BASE      = 0x1000F000u;
constexpr u32 EE_TIMER_BASE     = 0x10000010u;  // 实际 0x10000010 附近
constexpr u32 EE_DMAC_BASE      = 0x1000E000u;

// -----------------------------------------------------------------------------
// IOP 外设（从 IOP 侧看，基址 0x1F80_0000）
// -----------------------------------------------------------------------------
constexpr u32 IOP_REG_BASE      = 0x1F800000u;
constexpr u32 IOP_TIMER_BASE    = 0x1F801100u;
constexpr u32 IOP_CDVD_BASE     = 0x1F801800u;   // 光驱命令/状态
constexpr u32 IOP_SIO_BASE      = 0x1F801000u;   // SIO0 (记忆卡/手柄 老接口)
constexpr u32 IOP_SIO2_BASE     = 0x1F808200u;   // SIO2 (PS2 的 MemoryCard/Pad)
constexpr u32 IOP_PAD_BASE      = 0x1F801040u;   // 手柄
constexpr u32 IOP_SIF_BASE      = 0x1F801800u;   // SIF
constexpr u32 IOP_DMAC_BASE     = 0x1F801080u;
constexpr u32 IOP_RAM_SIZE      = 2u * 1024 * 1024;

// -----------------------------------------------------------------------------
// EE 中断位（INTC 的 I_STAT / I_MASK 寄存器）
//   这些位决定了哪些硬件在“喊”CPU。
// -----------------------------------------------------------------------------
enum EEInterrupt : u32 {
    INT_GS        = 1u << 0,   // GS 画完一帧 / 垂直回扫
    INT_SBUS      = 1u << 1,   // SBUS (子总线)
    INT_VB_ON     = 1u << 2,   // V同步开始
    INT_VB_OFF    = 1u << 3,   // V同步结束
    INT_VIF0      = 1u << 4,   // VIF0 (EE -> VU0)
    INT_VIF1      = 1u << 5,   // VIF1 (EE -> VU1)
    INT_VU0       = 1u << 6,   // VU0 微程序结束
    INT_VU1       = 1u << 7,   // VU1 微程序结束
    INT_IPU       = 1u << 8,   // 图像处理单元
    INT_TIMER0    = 1u << 9,
    INT_TIMER1    = 1u << 10,
    INT_TIMER2    = 1u << 11,
    INT_TIMER3    = 1u << 12,
    INT_SFIFO     = 1u << 13,  // SIF 到 IOP 的 FIFO
    INT_VU0_WAIT  = 1u << 14,
    INT_DMAC      = 1u << 15,  // DMA 通道 0..3
    INT_DMAC_HI   = 1u << 16,  // DMA 通道 4..6
    INT_SIF0      = 1u << 17,  // SIF0 (IOP -> EE)
    INT_SIF1      = 1u << 18,  // SIF1 (EE -> IOP)
    INT_SIF2      = 1u << 19,
    INT_VIF       = 1u << 20,  // 通用 VIF
};

// EE 协处理器 0 的 Cause 寄存器中断挂起位
constexpr u32 CAUSE_IP3 = 1u << 10;  // 硬件中断
constexpr u32 CAUSE_IP2 = 1u << 10;  // 与 IP3 共用位宽（EE 用 IP2/IP3 两个软件位）

// SR 寄存器位
constexpr u32 SR_IE   = 1u << 0;     // 全局中断使能（MIPS 标准）
constexpr u32 SR_EXL  = 1u << 1;     // 异常级别
constexpr u32 SR_ERL  = 1u << 2;     // 错误级别
constexpr u32 SR_EIE  = 1u << 16;    // R5900 扩展中断使能（DI/EI 操作的就是它）
constexpr u32 SR_KSU  = 3u << 3;     // 内核/用户模式
constexpr u32 SR_IM   = 0xFFu << 8;  // 中断屏蔽掩码
constexpr u32 SR_BEV  = 1u << 22;    // 启动异常向量

// -----------------------------------------------------------------------------
// GS 特权寄存器 (0x1300_0000 + 偏移)
// -----------------------------------------------------------------------------
constexpr u32 GS_PMODE    = 0x00;
constexpr u32 GS_SMODE1   = 0x10;
constexpr u32 GS_SMODE2   = 0x20;
constexpr u32 GS_SRFSH    = 0x30;
constexpr u32 GS_SYNCH1   = 0x40;
constexpr u32 GS_SYNCH2   = 0x50;
constexpr u32 GS_SYNCV    = 0x60;
constexpr u32 GS_DISPFB1  = 0x70;
constexpr u32 GS_DISPLAY1 = 0x80;
constexpr u32 GS_DISPFB2  = 0x90;
constexpr u32 GS_DISPLAY2 = 0xA0;
constexpr u32 GS_EXTBUF   = 0xB0;
constexpr u32 GS_EXTDATA  = 0xC0;
constexpr u32 GS_EXTWRITE = 0xD0;
constexpr u32 GS_BGCOLOR  = 0xE0;
constexpr u32 GS_CSR      = 0x1000;
constexpr u32 GS_IMR      = 0x1010;
constexpr u32 GS_BUSDIR   = 0x1040;
constexpr u32 GS_SIGLBLID= 0x1080;

// -----------------------------------------------------------------------------
// GS 私有寄存器（通过 GIF 通道 0 访问，基址 0x1200_0000）
// -----------------------------------------------------------------------------
constexpr u32 GIF_BASE     = 0x10003000u;  // 在 EE 内部寄存器区
constexpr u32 GIF_REG_BASE = 0x10003000u;

// -----------------------------------------------------------------------------
// VU 内部布局（相对 VU0_BASE / VU1_BASE 的偏移）
// -----------------------------------------------------------------------------
constexpr u32 VU_MICRO_OFS  = 0x0000;  // 微指令存储 (VU0: 4KB=1K insn; VU1: 16KB=4K insn)
constexpr u32 VU_DATA_OFS   = 0x4000;  // 数据存储 (VU0: 4KB; VU1: 16KB)
constexpr u32 VU_REGS_OFS   = 0x4100;  // VF/VI/状态寄存器
constexpr u32 VU0_MICRO_SIZE = 4096;
constexpr u32 VU0_DATA_SIZE  = 4096;
constexpr u32 VU1_MICRO_SIZE = 16384;
constexpr u32 VU1_DATA_SIZE  = 16384;

} // namespace vsr
