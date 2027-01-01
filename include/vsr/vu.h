// =============================================================================
//  VESPERA PS2 模拟器 —— 矢量单元 VU0 / VU1
//  文件: include/vsr/vu.h
//
//  ┌────────────────────────────────────────────────────────────────────────┐
//  │  VU (Vector Unit) 规格                                                 │
//  ├────────────────────────────────────────────────────────────────────────┤
//  │  两个实例: VU0 (宏模式/微模式), VU1 (主要供 GIF 打包几何数据)          │
//  │  指令位宽: 64 bit —— 高 32 位 = upper（矢量 FMAC），                    │
//  │                      低 32 位 = lower（整数/标量/分支/load-store）      │
//  │  同一个周期里 upper 和 lower 可以并行发射（VLIW 风格）                 │
//  │  VF 寄存器: 32 个 128bit (4 × f32)，VI 寄存器: 16 个 16bit             │
//  │  ACC       : 128bit 累加器；Q / I / R / P 为 4 个标量寄存器             │
//  │  微指令存储: VU0 = 4KB (1024 条)，VU1 = 16KB (4096 条)                 │
//  │  数据存储  : VU0 = 4KB，VU1 = 16KB                                     │
//  │  FMAC 流水 : 4 级（乘加结果延迟 4 周期），需要 stall 检测                 │
//  └────────────────────────────────────────────────────────────────────────┘
//
//  【微程序执行模型】
//    VIF（VPU Interface）把微程序通过 DMA 写进 micro_mem_，然后写 VU 的
//    CMSAR0 触发 start_program(pc)。VU 独立运行，不占用 EE 周期；
//    我们在 Emulator::run_frame() 里按 EE:VU = 1:1 的比例给 VU 配额。
//    微程序结束后置 E-bit 并通过 VIF 向 EE 发中断（INT_VU0 / INT_VU1）。
// =============================================================================
#pragma once

#include "vsr/common.h"
#include "vsr/bus.h"

namespace vsr {

class EE;
class GS;

class VU : public MMIODevice {
public:
    VU(int id, Bus* bus);
    ~VU();

    void init(EE* ee, GS* gs);
    void reset();

    // ---- 微程序 / 数据内存（供 VIF / DMAC 写入） ----
    void upload_micro(const u8* data, u32 size);   // 覆盖写入（从地址 0）
    void write_micro32(u32 byte_addr, u32 v);
    u64  read_micro(u32 pc) const;                 // pc 以“指令”为单位
    void write_data(u32 byte_addr, const u8* src, u32 size);
    u8   read_data8(u32 byte_addr) const;

    // ---- 执行 ----
    void start_program(u32 pc);       // VIF 触发
    void stop_program();
    void run(u64 cycles);             // 跑 N 个 VU 周期
    void step();                      // 执行一条 64bit VU 指令
    bool running() const { return running_; }
    bool finished() const { return ebit_; }
    u64  cycles() const { return cycles_; }

    // ---- 状态寄存器 ----
    Reg128 vf[32];                 // 矢量浮点寄存器
    u16    vi[16];                 // 整数寄存器（vi[0] 恒为 0）
    Reg128 acc;                    // 累加器
    f32    q, i_reg, r_reg, p_reg; // 标量：商 / 倒数 / 随机数 / 谓词
    u32    status = 0;             // VU 状态（含 FBRST / VBS / ...）
    u32    mac_flag = 0;           // MAC 标志（溢出 / 下溢 / 除零 / 无效）
    u32    clip_flag = 0;          // CLIP 标志
    u32    cmsar0 = 0;             // Call MS Address Register 0
    u16    cmsar1 = 0;             // VU1 的拓扑寄存器
    u32    pc_ = 0;                // 微程序 PC（指令单位）
    u32    fbrst = 0;              // 标志位复位

    int id() const { return id_; }

    // ---- MMIO（offset 相对 VU0_BASE / VU1_BASE） ----
    bool mmio_read32(u32 offset, u32& out) override;
    bool mmio_write32(u32 offset, u32 val) override;
    const char* mmio_name() const override { return "VU"; }

private:
    // upper（矢量）与 lower（标量）分派
    void exec_upper(u32 insn);
    void exec_lower(u32 insn);
    void exec_cop2_special(u32 insn);   // upper 的 COP2 特例（VU0 宏模式）

    // 矢量运算辅助：按 dest 掩码写回
    void write_vf(int reg, const Reg128& v, u32 dest_mask);
    void update_mac(f32 old, f32 val);
    f32   clamp_float(f32 v);

    // FMAC 流水延迟：记录“哪个 VF 在第几周期才可用”
    u32   vf_ready_cycle_[32];
    void  stall_until(u32 cycle);

    // 分支延迟
    void  branch(u32 target, bool link);
    bool  branch_pending_ = false;
    u32   branch_target_  = 0;
    int   branch_delay_   = 0;
    bool  branch_link_    = false;

    // 整数 load/store 的延迟槽
    bool  load_pending_   = false;
    u32   load_dest_      = 0;
    u32   load_value_     = 0;
    int   load_delay_     = 0;

    bool  running_ = false;
    bool  ebit_    = false;         // 微程序结束标志
    u64   cycles_  = 0;

    int   id_ = 0;
    Bus*  bus_ = nullptr;
    EE*   ee_  = nullptr;
    GS*   gs_  = nullptr;

    std::vector<u8> micro_mem_;
    std::vector<u8> data_mem_;
    u32 micro_size_ = 0;
    u32 data_size_  = 0;

    // 随机数发生器（R 寄存器）
    u32 rng_state_ = 0x12345678u;
    f32 next_random();
};

} // namespace vsr
