// =============================================================================
//  VESPERA PS2 模拟器 —— Emotion Engine (R5900) 主 CPU
//  文件: include/vsr/ee.h
//
//  ┌────────────────────────────────────────────────────────────────────────┐
//  │  Emotion Engine 规格                                                   │
//  ├────────────────────────────────────────────────────────────────────────┤
//  │  架构      : MIPS III + MMI (Multimedia Instructions) + 自定义单精度FPU │
//  │  主频      : 294.912 MHz                                               │
//  │  GPR       : 32 个 128 位通用寄存器（r0 恒为 0）                       │
//  │  FPR       : 32 个 32 位浮点寄存器（EE 只有单精度）                    │
//  │  COP0      : 32 个系统控制寄存器（TLB / 中断 / 计数器）                │
//  │  流水线    : 6 级（IF1, IF2, ID, EX, MEM, WB），含分支延迟槽           │
//  │  TLB       : 48 项全相联                                               │
//  │  ITLB/DTLB : 无独立缓存，统一 TLB                                      │
//  │  指令缓存  : 16 KB 2 路组相联                                          │
//  │  数据缓存  : 8 KB 2 路 + 16 KB 便签 RAM (Scratchpad)                   │
//  └────────────────────────────────────────────────────────────────────────┘
//
//  【FORK 分支延迟槽说明】
//    所有跳转指令（J/JAL/JR/JALR/BEQ/BNE/BLEZ/BGTZ/BLTZ/BGEZ）后面紧跟的
//    一条指令是“延迟槽指令”，无论跳转是否发生都会先执行它。
//    实现方式：执行跳转时不立即改 PC，而是写入 delay_slot_target_，
//    下一条指令执行完后统一提交。这是最容易写错的地方，见 step() 注释。
//
//  【流水线时序仿真说明】
//    我们不做逐周期的晶体管级仿真（那会让 3GHz 的 PC 跑不到 1fps），
//    而是做一个“结构级时序模型”：
//      * 每个周期推进 6 个 stage 的占用位
//      * load 后紧跟使用 -> 插入 1 周期 stall
//      * 乘除法按真实延迟产生 stall（MULT 8 周期、DIV 37 周期）
//      * 分支按“预测不跳转”策略产生 penalty
//    这样得到的时间比例接近真机（误差约 5~15%），足以让游戏的计时器、
//    中断节拍、音频节拍都对得上。
// =============================================================================
#pragma once

#include <unordered_map>
#include <vector>
#include <map>

#include "vsr/common.h"
#include "vsr/memmap.h"

namespace vsr {

class Bus;
class VU;
class DMAC;

// -----------------------------------------------------------------------------
// 流水级
// -----------------------------------------------------------------------------
enum class PipeStage : u8 { IF1 = 0, IF2, ID, EX, MEM, WB, HALTED, COUNT };

const char* pipe_stage_name(PipeStage s);

// -----------------------------------------------------------------------------
// EE 的 CP0 寄存器索引
// -----------------------------------------------------------------------------
enum Cop0Reg : u32 {
    CP0_INDEX    = 0,
    CP0_RANDOM   = 1,
    CP0_ENTRYLO0 = 2,
    CP0_ENTRYLO1 = 3,
    CP0_CONTEXT  = 4,
    CP0_PAGEMASK = 5,
    CP0_WIRED    = 6,
    CP0_BADVADDR = 8,
    CP0_COUNT    = 9,
    CP0_ENTRYHI  = 10,
    CP0_COMPARE  = 11,
    CP0_STATUS   = 12,
    CP0_CAUSE    = 13,
    CP0_EPC      = 14,
    CP0_PRID     = 15,
    CP0_CONFIG   = 16,
    CP0_LLADDR   = 17,
    CP0_WATCHLO  = 18,
    CP0_WATCHHI  = 19,
    CP0_XCONTEXT = 20,
    CP0_DEBUG    = 23,
    CP0_PERF     = 25,
    CP0_ECODE    = 26,
    CP0_ERROREPC = 30,
    CP0_I_STAT   = 0,
    CP0_I_MASK   = 1,
};

// EE 的 PRID（处理器 ID）：低字节 0x59 表示 R5900
constexpr u32 EE_PRID_VALUE = 0x00000059u;

// -----------------------------------------------------------------------------
// TLB 项（PS2 的 TLB 每项覆盖 4KB / 16KB / 1MB / 16MB）
// -----------------------------------------------------------------------------
struct TLBEntry {
    bool valid = false;
    u32  vpn2    = 0;      // 虚拟页号
    u32  pfn0    = 0;      // 偶数页物理页号
    u32  pfn1    = 0;      // 奇数页物理页号
    u32  asid    = 0;      // 地址空间 ID
    u32  mask    = 0;      // 页掩码
    bool g       = false;  // 全局
    u8   c0 = 0, c1 = 0;   // 缓存属性
    bool d0 = false, d1 = false;  // 脏位
    bool v0 = false, v1 = false;  // 有效位
    bool scratch = false;   // EntryLo0.bit31：整条 entry 映射到 16KB Scratchpad
};

constexpr int TLB_ENTRIES = 48;

// -----------------------------------------------------------------------------
// 定时器（EE 有 4 个：T0/T1/T2/T3）
//   寄存器：COUNT, MODE, COMP, HOLD
// -----------------------------------------------------------------------------
struct EETimer {
    u32 count = 0;
    u32 mode  = 0;
    u32 comp  = 0;
    u32 hold  = 0;
    u64 accumulator = 0;   // 亚周期累加
    bool overflow_flag = false;
    void reset() { count = mode = comp = hold = 0; accumulator = 0; overflow_flag = false; }
};

// -----------------------------------------------------------------------------
// 指令缓存行（用于诊断与“自修改代码”检测）
// -----------------------------------------------------------------------------
struct ICacheLine {
    u32 tag = 0xFFFFFFFFu;
    u32 words[4] = {0,0,0,0};
    bool valid = false;
};

// -----------------------------------------------------------------------------
// 流水线统计（GUI 的“性能”面板显示这些数字）
// -----------------------------------------------------------------------------
struct PipelineStats {
    u64 instructions = 0;   // 退休指令数
    u64 cycles       = 0;   // 周期数
    u64 stalls_load  = 0;   // load-use 停顿
    u64 stalls_muldiv = 0;  // 乘除停顿
    u64 stalls_branch = 0;  // 分支惩罚
    u64 stalls_cache = 0;   // 缓存未命中
    u64 exceptions   = 0;
    u64 illegal      = 0;
    void reset() { std::memset(this, 0, sizeof(*this)); }
};

// =============================================================================
//  EE —— 主类
// =============================================================================
class EE {
public:
    EE();
    ~EE();

    // ---- 生命周期 ----
    void init(Bus* bus, VU* vu0, VU* vu1, DMAC* dmac);
    void reset();
    bool load_bios(const u8* data, u32 size);
    // 快速启动：把 PC 直接指向 ELF 入口（跳过 BIOS 引导）
    void set_entry(u32 addr) {
        pc_ = addr; next_pc_ = addr + 4;
        has_branch_ = in_delay_slot_ = redirect_pc_ = false;
        halted_ = false;
        // 清除 BEV：快速启动后异常向量应指向 0x80000080（正常向量），
        // 否则 SYSCALL 会跳到 0xBFC00200（BIOS 启动向量，游戏会卡死在那里）。
        cp0_[CP0_STATUS] &= ~SR_BEV;
    }

    // ---- 执行 ----
    //  运行至少 cycles 个周期（会停在完整指令边界上）
    void run(u64 cycles);
    //  空转循环快进：等 VBlank / 等 DMA 时的自跳循环不必逐条执行。
    //  返回 true 表示已识别并快进（调用方应停止本帧剩余的 EE 执行）。
    bool try_fast_forward_idle(u64 remaining_cycles);
    //  单步（一条指令）
    void step();

    // ---- 状态查询 ----
    u64  pc()        const { return pc_; }
    u64  cycles()    const { return stats_.cycles; }
    bool halted()    const { return halted_; }
    const PipelineStats& stats() const { return stats_; }

    // ---- 记忆卡 / 存档用 ----
    u8*  ram()             { return ram_; }
    u32  ram_size()  const { return EE_RAM_SIZE; }

    // ---- 中断 ----
    void raise_interrupt(u32 bits);   // bits 是 EEInterrupt 的组合
    void clear_interrupt(u32 bits);
    u32  i_stat() const { return i_stat_; }
    u32  i_mask() const { return i_mask_; }

    // ---- MMIO（由 Bus 转发） ----
    bool timer_read32(u32 ofs, u32& out);
    bool timer_write32(u32 ofs, u32 val);
    bool intc_read32(u32 ofs, u32& out);
    bool intc_write32(u32 ofs, u32 val);

    // ---- 寄存器快照（GUI 调试面板） ----
    struct Snapshot {
        u64 pc;
        u64 gpr[32];
        u32 fpr_bits[32];
        u32 cp0_status, cp0_cause, cp0_epc, cp0_badvaddr, cp0_count;
        PipeStage stage;
        u64 cycles;
        u64 instructions;
        u32 hi_lo[4];   // HI, LO, HI1, LO1
    };
    void snapshot(Snapshot& s) const;

    // SIF RPC 完成信号：IOP 侧处理完 RPC 后，由 Emulator 调用，
    // 模拟 IOP 的 SignalSema，让 EE 上等待 RPC 的线程继续。
    void signal_rpc_semas() {
        for (auto& kv : semas_) if (kv.second <= 0) kv.second = 1;
    }

    // 反汇编一条指令（调试用，EE 反汇编器在 ee_disasm.cpp）
    std::string disasm(u32 addr) const;

    // Dump a byte range of EE memory to a file (debug: disassemble runtime stubs).
    void dump_ram(u32 start, u32 length, const std::string& path) const;

    bool trace_enabled = false;

    // ---- PC 热点采样（诊断"游戏卡在哪"用）----
    //  每 N 条指令记录一次 PC 与几个关键寄存器，运行结束后统计命中最多的 PC。
    //  游戏黑屏时看这个就知道它卡在哪个循环、在轮询哪个硬件寄存器。
    struct PCSample {
        u32 pc;
        u32 insn;
        u32 a0, a1, a2, v0, v1, ra, sp;   // $a0/$a1 常是轮询的地址，v0/v1 是读到的值
        u64 hits;
    };
    std::unordered_map<u32, PCSample> pc_samples_;
    bool  pc_sampling_ = false;
    void  record_pc_sample(u32 pc, u32 insn);
    void  dump_pc_samples() const;
    void  enable_pc_sampling(bool on) { pc_sampling_ = on; }

    // 信号量 HLE（兼容桩）：让 WaitSema 在没信号时"阻塞"到下一帧边界，
    // 模拟真实硬件上「等 VBlank 中断信号」的语义，避免游戏死等。
    std::unordered_map<u32, int> semas_;
    bool  yield_requested_ = false;
    // SetSyscall(0x74) 注册的自定义 syscall -> handler 地址
    std::unordered_map<u32, u32> custom_syscalls_;

    // 已载入 ELF 的物理地址区间 [lo, hi)。
    // custom syscall handler 若落在这个区间外（典型 0x8007xxxx 的游戏 IRX 模块区），
    // 说明 fast_boot 跳过了模块加载、那片 RAM 全 0 —— 绝不能跳过去执行。
    u32 loaded_code_lo_ = 0xFFFFFFFFu, loaded_code_hi_ = 0;
    // A handler is executable if it lies in the loaded ELF image OR if the
    // game itself generated real code there at runtime. Some games build their
    // SIF RPC stubs in the 0x8007xxxx window by writing MIPS opcodes into RAM
    // (and register them through SetSyscall); rejecting those as "unloaded IRX"
    // would break the RPC path entirely. Implemented in ee.cpp so it can read
    // the actual memory contents through bus_.
    bool handler_has_code(u32 h) const;
    void set_loaded_code_range(u32 lo, u32 hi) { loaded_code_lo_ = lo; loaded_code_hi_ = hi; }

private:
    // ---------------- 流水线 ----------------
    struct PipeSlot {
        u64  pc = 0;
        u32  insn = 0;
        bool valid = false;
        u8   cycles_left = 0;   // EX 级剩余周期
    };

    void pipeline_tick();
    void fetch();
    void decode_execute();
    void commit_branch();

    // ---------------- 执行核心 ----------------
    void exec_special(u32 insn);
    void exec_regimm(u32 insn);
    void exec_mmi(u32 insn);
    void exec_mmi0(u32 insn);
    void exec_mmi1(u32 insn);
    void exec_mmi2(u32 insn);
    void exec_mmi3(u32 insn);
    void exec_mmi_shift_group(u32 insn, u32 fn);   // MMI0 的移位/打包子组
    void exec_qfsrv(u32 insn);                     // 128 位漏斗移位
    void exec_cop0(u32 insn);
    void exec_cop1(u32 insn);
    void exec_cop1_s(u32 insn);
    void exec_main(u32 insn);      // 按 opcode 分派

    // 内存
    template <typename T> T    load (u32 vaddr);
    template <typename T> void store(u32 vaddr, T v);
    u32  lwl_lwr(bool left, u32 vaddr, u32 cur);
    u64  ldl_ldr(bool left, u32 vaddr, u64  cur);

    // 分支
    void branch(bool taken, s32 offset, bool likely = false);
    void jump(u32 target_hi28);
    void jump_reg(u32 target);

    // 中断与异常
    void check_interrupts();
    void exception(u32 cause_code, u64 epc, u32 baddvaddr = 0);
    void eret();

    // COP0 访问
    u32 cop0_read (u32 reg);
    void cop0_write(u32 reg, u32 val);
    bool tlb_probe(u32 vaddr, u32& phys, TLBEntry*& entry);
    void tlb_write_random(bool random);
    void tlb_read();
    void tlb_probe_insn();
    u32  mmu_translate(u32 vaddr, bool is_write);

    // 定时器
    void timers_tick(u64 cycles);

    // ---------------- 状态 ----------------
public:
    // GPR 用 128 位，兼容 MMI 指令
    Reg128 gpr[32];
    Reg128 hi_lo[2];          // [0]=HI:LO  [1]=HI1:LO1
    f32    fpr[32];
    u32    fcr[32];           // 浮点控制寄存器 (FCR0..FCR31)
    Reg128 acc;               // MMI 累加器 (用于 MADD/PMADDW)

private:
    Bus*  bus_  = nullptr;
    VU*   vu0_  = nullptr;
    VU*   vu1_  = nullptr;
    DMAC* dmac_ = nullptr;

    u8*   ram_  = nullptr;
    u32   pc_   = 0x80000000u;   // 复位向量：KSEG0 + 0x1FC00000
    bool  halted_ = false;

    // 流水线
    u64   next_pc_        = 0;
    u64   delay_target_   = 0;   // 待提交的跳转目标
    bool  in_delay_slot_  = false;
    u32   branch_delay_left_ = 0;
    u64   branch_pending_ = 0;   // 延迟槽结束后要提交的目标地址
    bool  has_branch_     = false;   // 已执行分支，下一条是延迟槽
    bool  redirect_pc_    = false;   // 异常 / ERET 已直接改写 PC
    bool  skip_delay_slot_ = false;  // likely 分支未跳转：丢弃延迟槽指令

    // COP0
    u32   cp0_[32];
    TLBEntry tlb_[TLB_ENTRIES];
    u32   tlb_wired_  = 0;
    u32   tlb_random_ = 47;

    // 中断
    u32   i_stat_ = 0;
    u32   i_mask_ = 0;

    // 定时器
    EETimer timer_[4];

    // 统计
    PipelineStats stats_;
    u64   last_report_ = 0;

    // 分支预测（简单双模态，命中率统计）
    u32   bpred_bits_ = 0xFFFFFFFFu;

    // 空转检测：在执行回跳分支时打标记，run() 里据此累计
    u32   idle_pc_ = 0;        // 最近一次回跳分支所在的 64 字节窗口
    u32   idle_hits_ = 0;      // 连续命中次数
    bool  idle_detected_ = false;
    bool  last_was_backbranch_ = false;   // 最近 512 条内出现过回跳分支
    u32   idle_decay_ = 0;               // 标记衰减计数
    u64   last_store_insn_ = 0;          // 最近一条「写内存」指令的序号

    // ELF 执行追踪（诊断：游戏跑几条就跳回 BIOS）
    struct ElfTrace { u32 pc; u32 insn; } elf_trace_[8] = {};
    u64   elf_trace_n_ = 0;
    bool  elf_trace_active_ = false;

    // 通用跑飞检测：环形缓冲记录最近 16 条指令，PC 非对齐/非法时 dump
    struct RunTrace { u32 pc; u32 insn; u32 ra; u32 epc; u32 cause; };
    static constexpr u32 RUN_TRACE_SIZE = 64;
    RunTrace run_trace_[RUN_TRACE_SIZE] = {};
    u32      run_trace_pos_ = 0;
    u64      run_trace_n_ = 0;
    bool     runaway_reported_ = false;
};

} // namespace vsr
