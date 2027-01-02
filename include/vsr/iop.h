// =============================================================================
//  VESPERA PS2 模拟器 —— IOP 子系统 (MIPS R3000A)
//  文件: include/vsr/iop.h
//
//  ┌────────────────────────────────────────────────────────────────────────┐
//  │  IOP (I/O Processor) 规格                                             │
//  ├────────────────────────────────────────────────────────────────────────┤
//  │  CPU      : MIPS R3000A，32 位，33.8688 / 36.864 MHz                   │
//  │  GPR      : 32 × 32bit                                                │
//  │  COP0     : 12 个寄存器（含 Cause/Status/EPC/BadVaddr）               │
//  │  内存     : 2MB RAM @ 0x00000000                                       │
//  │  BIOS     : 与 EE 共用 4MB ROM（从 0x1FC00000 起，IOP 从 KSEG1 取指） │
//  │  中断     : 11 条 IRQ 线（VBLANK / GPU / CDVD / DMA / SIO / SPU2 ...） │
//  │  外设     : CDVD / SIO2(Pad+MC) / SPU2 / DMAC / Timers / SIF          │
//  └────────────────────────────────────────────────────────────────────────┘
//
//  【IOP 与 EE 的时钟比】
//    EE 294.912MHz ÷ IOP 36.864MHz = 8 : 1
//    我们在 Emulator::run_frame() 里每跑 8 个 EE 周期就跑 1 个 IOP 周期，
//    这样两边的定时器、音频节拍、中断都能对齐。
//
//  【HLE 的取舍】
//    真实的 IOP BIOS 是一大坨二进制，会自己做线程/事件调度。
//    我们不做完整 HLE，只把最常见的“BIOS 服务调用”用高级函数接管
//    （cdRead / 读记忆卡 / 播放 ADPCM），其余指令照常解释执行。
// =============================================================================
#pragma once

#include "vsr/common.h"
#include "vsr/memmap.h"
#include <string>
#include <unordered_map>
#include <tuple>
#include <vector>

namespace vsr {

class Bus;
class Sif;
class CDVD;
class SPU2;
class Pad;
class MemoryCard;
class ISOFileSystem;

// IOP 中断位（I_STAT / I_MASK）
enum IOPIrq : u32 {
    IOP_IRQ_VBLANK_START = 1u << 0,
    IOP_IRQ_VBLANK_END   = 1u << 1,
    IOP_IRQ_GPU          = 1u << 2,
    IOP_IRQ_CDVD         = 1u << 3,
    IOP_IRQ_DMA          = 1u << 4,
    IOP_IRQ_SIO0         = 1u << 6,
    IOP_IRQ_SIO1         = 1u << 7,
    IOP_IRQ_SPU2         = 1u << 9,
    IOP_IRQ_PIO          = 1u << 10,
    IOP_IRQ_SIF          = 1u << 11,
};

class IOP {
public:
    IOP();
    ~IOP();

    void init(Bus* bus, Sif* sif, CDVD* cdvd, SPU2* spu2, Pad* pad, MemoryCard* mc);
    void reset();

    // ---- 执行 ----
    void run(u64 cycles);
    void step();
    void set_pc(u32 pc) { pc_ = pc; has_branch_ = in_delay_ = redirect_ = false; }
    bool halted() const { return halted_; }
    u64  cycles() const { return cycles_; }

    // ---- 内存 ----
    u8*  ram()       { return ram_; }
    u32  ram_size() const { return IOP_RAM_SIZE; }

    // ---- 中断 ----
    void raise_irq(u32 bits);
    void clear_irq(u32 bits);
    void cdvd_irq();             // CDVD 命令完成时回调

    // ---- MMIO（offset 相对 IOP_REG_BASE） ----
    bool mmio_read32(u32 offset, u32& out);
    bool mmio_write32(u32 offset, u32 val);
    bool mmio_read8(u32 offset, u8& out);
    bool mmio_write8(u32 offset, u8 val);

    // ---- 定时器 tick ----
    void timers_tick(u64 cycles);

    // ---- 统计 / 调试 ----
    u64 instructions() const { return instructions_; }
    u32 pc() const { return pc_; }

private:
    void exec(u32 insn);
    void exec_special(u32 insn);
    void exec_regimm(u32 insn);
    void exec_cop0(u32 insn);
    void branch(bool taken, s32 offset);
    void check_interrupts();
    void exception(u32 code, u32 epc);

    template <typename T> T    load(u32 addr);
    template <typename T> void store(u32 addr, T v);

    Bus*  bus_  = nullptr;
    Sif*  sif_  = nullptr;
    CDVD* cdvd_ = nullptr;
    SPU2* spu2_ = nullptr;
    Pad*  pad_  = nullptr;
    MemoryCard* mc_ = nullptr;

    // 跑飞检测：环形缓冲记录最近 32 条指令，PC 跳进未映射区时 dump
    struct IopTrace { u32 pc, insn, ra; };
    static constexpr int IOP_TRACE_SIZE = 32;
    IopTrace iop_trace_[IOP_TRACE_SIZE] = {};
    int      iop_trace_pos_ = 0;
    u64      iop_trace_n_ = 0;
    bool     iop_runaway_reported_ = false;

    u8*   ram_  = nullptr;
    u32   gpr_[32] = {0};
    u32   hi_ = 0, lo_ = 0;
    u32   pc_ = 0xBFC00000u;
    u32   cp0_[32] = {0};
    bool  halted_ = false;

    // 延迟槽
    bool  has_branch_ = false;
    bool  in_delay_   = false;
    bool  redirect_   = false;
    u32   branch_target_ = 0;

    // 中断
    u32   i_stat_ = 0, i_mask_ = 0;
    u64   cycles_ = 0;
    u64   instructions_ = 0;

    // 空转快进（与 EE 同理：IOP 大部分时间都在等中断的自跳循环里）
    u32   idle_pc_ = 0;
    u32   idle_hits_ = 0;
    u32   idle_decay_ = 0;
    bool  last_was_backbranch_ = false;

    // 定时器（5 个 16bit + 5 个 32bit，简化为 6 个计数器）
    struct Timer { u32 count=0, mode=0, target=0; u64 acc=0; };
    Timer timer_[6];

    // IOP DMA 控制器寄存器：两段
    //   0x1F801080-0x1F8010FF : 通道 0-6 + PCR(0xF0)/ICR(0xF4)
    //   0x1F801500-0x1F80157F : 通道 7-12 (SIF0/SIF1/SIO2 等)
    // 每通道 4 个 u32: MADR/BCR/CHCR/TADR
    u32 dma_reg_[0x80 / 4] = {};   // 第一段，以 4 字节为单位
    u32 dma_reg2_[0x80 / 4] = {};  // 第二段 0x1500
    // DMA 寄存器读写辅助（offset 相对 IOP_REG_BASE）
    bool dma_read(u32 offset, u32& out);
    bool dma_write(u32 offset, u32 val);
    void trigger_iop_dma(int ch);   // CHCR STR 触发传输

    // ---- HLE：BIOS 系统调用
    void  hle_bios_call();

    // ---- IOP 模块加载 (IRX) ----
    struct IrxModule {
        std::string name;
        u32 load_addr = 0;      // 加载基址 (IOP RAM)
        u32 text_addr = 0;      // .text 段地址
        u32 text_size = 0;
        u32 data_addr = 0;      // .data 段地址
        u32 data_size = 0;
        u32 bss_size = 0;
        u32 entry = 0;          // 入口点
        u32 gp = 0;             // GP 寄存器值
        bool loaded = false;
        bool started = false;
    };

    // 加载并注册一个 IRX 模块
    u32 load_irx_module(const std::string& path);
    // 执行已加载模块的入口点
    u32 exec_irx_module(u32 mod_id, u32 argp, u32 arg_len, u32 gp_reg);
    // 查找已加载模块
    IrxModule* find_module(const std::string& name);
    // 导出符号表：导出名 -> 地址
    std::unordered_map<std::string, u32> export_symbols_;
    // 导入待解析表：(模块名, 导出名) -> 待填充地址
    std::vector<std::tuple<std::string, std::string, u32>> import_pending_;

    // 已加载模块列表
    std::vector<IrxModule> modules_;
    u32 next_iop_alloc_ = 0x100000;  // IOP RAM 模块加载分配指针

public:
    // Map the BIOS-side IOP boot package (IOPRP300.IMG) into IOP RAM.
    // Every entry is a romdir record whose payload is a PS2 IRX (ELF32 mipsel);
    // segments are placed segment-relative so modules stay position independent.
    // Returns the number of modules mapped, 0 when the package is missing.
    u32 load_boot_modules(ISOFileSystem& iso);
    const std::vector<IrxModule>& modules() const { return modules_; }

    // SIF RPC 处理 (兼容模式下由 Emulator 帧循环驱动)
    bool sif_process_rpc();
};

} // namespace vsr
