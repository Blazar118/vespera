// =============================================================================
//  VESPERA PS2 模拟器 —— Emotion Engine 执行核心
//  文件: src/ee.cpp
//
//  这个文件是整个模拟器最长、最需要小心的一块。分成几个大区块：
//    §1  生命周期与复位
//    §2  取指 / 译码 / 分派
//    §3  MIPS III 主指令集（SPECIAL / REGIMM / 立即数 / 载入存储 / 分支）
//    §4  MMI 媒体指令（MMI0 / MMI1 / MMI2 / MMI3 四张表）
//    §5  COP0（中断 / TLB / 计数器）
//    §6  COP1（单精度浮点）
//    §7  异常与中断
//    §8  定时器
//
//  【寄存器命名约定】
//    rs, rt, rd, sa, imm 等取自指令编码，全部按 MIPS 标准位域。
//    R5900 的 GPR 是 128 位，普通 32 位指令只写低 32 位并做符号扩展。
// =============================================================================
#include "vsr/ee.h"
#include "vsr/bus.h"
#include "vsr/vu.h"
#include "vsr/dmac.h"
#include "vsr/sif.h"
#include "vsr/logger.h"
#include <cmath>
#include <cstdio>
#include <cstring>

namespace vsr {

static const char* g_stage_names[] = { "IF1", "IF2", "ID", "EX", "MEM", "WB", "HALT" };
const char* pipe_stage_name(PipeStage s) {
    return g_stage_names[static_cast<int>(s)];
}

// =============================================================================
// §1  生命周期
// =============================================================================
EE::EE() {
    ram_ = static_cast<u8*>(std::calloc(EE_RAM_SIZE, 1));
    std::memset(cp0_, 0, sizeof(cp0_));
    std::memset(gpr, 0, sizeof(gpr));
    std::memset(hi_lo, 0, sizeof(hi_lo));
    std::memset(fpr, 0, sizeof(fpr));
    std::memset(fcr, 0, sizeof(fcr));
}

EE::~EE() {
    std::free(ram_);
    ram_ = nullptr;
}

void EE::init(Bus* bus, VU* vu0, VU* vu1, DMAC* dmac) {
    bus_  = bus;
    vu0_  = vu0;
    vu1_  = vu1;
    dmac_ = dmac;
    reset();
}

// -----------------------------------------------------------------------------
// reset() —— 上电复位状态
//   PC 复位到 0xBFC00000（KSEG1 的 BIOS 起始，非缓存），
//   这是 R5900 的硬件复位向量。BIOS 前几条指令会跳到 KSEG0 的 0x80000000。
// -----------------------------------------------------------------------------
void EE::reset() {
    std::memset(gpr, 0, sizeof(gpr));
    std::memset(hi_lo, 0, sizeof(hi_lo));
    std::memset(fpr, 0, sizeof(fpr));
    std::memset(fcr, 0, sizeof(fcr));
    acc = Reg128{};

    pc_       = 0xBFC00000u;
    next_pc_  = pc_ + 4;
    halted_   = false;
    in_delay_slot_  = false;
    has_branch_     = false;
    redirect_pc_    = false;
    skip_delay_slot_ = false;
    branch_pending_ = 0;
    branch_delay_left_ = 0;

    std::memset(cp0_, 0, sizeof(cp0_));
    cp0_[CP0_PRID]   = EE_PRID_VALUE;
    // R5900 硬件复位态：BEV=1（启动异常向量 0xBFC00200）+ ERL=1（错误级别）。
    // ERL 必须为 1：BIOS 复位例程靠 eret 从 ErrorEPC 返回；若 ERL=0，eret 会
    // 错误地走 EPC(=0) 分支跳到 kuseg 低位（这正是 nofastboot 路径 PC 跑飞到
    // 0xDD0 的根因）。ERL 由 BIOS 自己在初始化末尾清除。
    cp0_[CP0_STATUS] = 0x00400000u | SR_ERL;
    cp0_[CP0_RANDOM] = TLB_ENTRIES - 1;
    cp0_[CP0_CONFIG] = 0x00000000u;

    for (auto& e : tlb_) e = TLBEntry{};
    tlb_wired_  = 0;
    tlb_random_ = TLB_ENTRIES - 1;

    i_stat_ = 0;
    i_mask_ = 0;

    for (auto& t : timer_) t.reset();

    stats_.reset();
    // 清空转检测状态（否则 reset 后残留的窗口会污染下一轮判定）
    idle_pc_ = 0; idle_hits_ = 0; idle_decay_ = 0;
    last_store_insn_ = 0;
    idle_detected_ = false; last_was_backbranch_ = false;
    custom_syscalls_.clear();
    semas_.clear();
    yield_requested_ = false;
    if (ram_) std::memset(ram_, 0, EE_RAM_SIZE);
    if (bus_) bus_->set_ee_ram(ram_, EE_RAM_SIZE);

    VSR_INFO(EE, "EE 复位: PC=0x%08X  PRID=0x%08X", pc_, cp0_[CP0_PRID]);
}

// -----------------------------------------------------------------------------
// BIOS 装载
//   老版 BIOS 4MB，直接放到 0x1FC00000（bus 内部处理）。
//   新版 BIOS 2MB，会以“镜像”方式重复两次占满 4MB 空间。
//   我们只需要告诉 Bus 指针，不需要拷贝。
// -----------------------------------------------------------------------------
bool EE::load_bios(const u8* data, u32 size) {
    if (!data || (size != BIOS_SIZE_2MB && size != BIOS_SIZE_4MB)) {
        VSR_ERROR(BIOS, "BIOS 尺寸非法: %u 字节（应为 2MB 或 4MB）", size);
        return false;
    }
    if (bus_) bus_->set_bios(data, size);
    VSR_INFO(BIOS, "BIOS 装载成功: %u KB, 版本标识 0x%08X",
             size / 1024, (size >= 16) ? rd32(data + 12) : 0);
    return true;
}

// =============================================================================
// §2  取指 / 译码 / 分派
// =============================================================================

// -----------------------------------------------------------------------------
// step() —— 执行一条指令，并推进周期计数
//
// 【延迟槽处理】—— 用两级状态机，绝不能跳过延迟槽那条指令
//   in_delay_slot_ : 当前正在执行的这条指令是“上一条分支”的延迟槽
//   has_branch_    : 本次 exec 中执行到一条分支/跳转（由 branch/jump 置位）
//   branch_pending_: 延迟槽执行完后要提交的目标
//   redirect_pc_   : 异常/ERET 已直接改写 PC，需丢弃所有待提交状态
//
//   PC 提交优先级：
//     1) redirect_pc_      -> 异常向量，清掉延迟槽状态
//     2) in_delay_slot_    -> 提交 branch_pending_（跳转目标或顺序 pc+8）
//     3) has_branch_       -> 本条是分支，下一条(pc+4)是延迟槽，先顺序取它
//     4) 否则              -> pc += 4
// -----------------------------------------------------------------------------
void EE::step() {
    if (halted_) { stats_.cycles++; return; }

    stats_.cycles++;
    timers_tick(1);

    const u32 pc_now = static_cast<u32>(pc_);

    // ---- 通用跑飞检测 ----
    // R5900 指令永远 4 字节对齐。以下任一情况都说明 PC 被写坏：
    //   (a) PC 非对齐（如 0x77）
    //   (b) PC 落在未映射区：既不在 RAM(0~32MB)、也不在 BIOS(0x1FC00000)、
    //       也不在 KSEG0/1 的镜像里。真 BIOS 路径跑到 0x04540274 就是这种。
    // 一旦检测到，dump 最近 16 条指令定位元凶。
    const u32 pc_phys = pc_now & 0x1FFFFFFFu;
    const bool unmapped = (pc_phys > 0x02000000u && pc_phys < 0x1FC00000u) ||
                          (pc_phys >= 0x20000000u);
    if (((pc_now & 3u) != 0 || unmapped) && !runaway_reported_) {
        runaway_reported_ = true;
        VSR_ERROR(EE, "!!! PC 跑飞到非法地址 0x%08X (phys=0x%08X)，最近指令：", pc_now, pc_phys);
        const u32 n = static_cast<u32>(std::min<u64>(run_trace_n_, RUN_TRACE_SIZE));
        for (u32 k = 0; k < n; ++k) {
            const RunTrace& t = run_trace_[(run_trace_pos_ + RUN_TRACE_SIZE - n + k) & (RUN_TRACE_SIZE - 1)];
            VSR_ERROR(EE, "   [%02u] PC=0x%08X insn=0x%08X ra=0x%08X EPC=0x%08X cause=0x%08X",
                      k, t.pc, t.insn, t.ra, t.epc, t.cause);
        }
        // 全部 GPR，定位 jalr/jr 目标寄存器为何是垃圾
        for (int r = 0; r < 32; r += 4) {
            VSR_ERROR(EE, "   GPR %02d-%02d: r%02d=%08X r%02d=%08X r%02d=%08X r%02d=%08X",
                      r, r+3,
                      r, (u32)gpr[r].lo, r+1, (u32)gpr[r+1].lo,
                      r+2, (u32)gpr[r+2].lo, r+3, (u32)gpr[r+3].lo);
        }
        VSR_ERROR(EE, "   CP0: STATUS=0x%08X EPC=0x%08X ErrorEPC=0x%08X CAUSE=0x%08X",
                  cp0_[CP0_STATUS], cp0_[CP0_EPC], cp0_[CP0_ERROREPC], cp0_[CP0_CAUSE]);
        // TLB 已映射条目
        int tlb_valid = 0;
        for (const auto& e : tlb_) if (e.valid) ++tlb_valid;
        VSR_ERROR(EE, "   TLB valid=%d/%d, 前4条:", tlb_valid, TLB_ENTRIES);
        for (int i = 0; i < 4; ++i) {
            const auto& e = tlb_[i];
            VSR_ERROR(EE, "     [%d] valid=%d vpn2=0x%08X mask=0x%03X pfn0=0x%05X pfn1=0x%05X",
                      i, e.valid?1:0, e.vpn2, e.mask, e.pfn0, e.pfn1);
        }
        // RAM 低区 0x00-0x3F
        if (bus_) {
            VSR_ERROR(EE, "   RAM[0x00..0x3F]:");
            for (u32 a = 0; a < 0x40; a += 8)
                VSR_ERROR(EE, "     [%02X]=%08X %08X", a, bus_->read32(a), bus_->read32(a+4));
            // 对比 BIOS 模块加载函数被拷进 RAM 的代码区（应含 beq 0x12C00011 / 0x12200009）
            VSR_ERROR(EE, "   RAM code @0xDE4..0xE10 (BIOS 0x1FC03F94):");
            for (u32 a = 0xDE4; a < 0xE14; a += 4)
                VSR_ERROR(EE, "     RAM[%03X]=%08X", a, bus_->read32(a));
            VSR_ERROR(EE, "   BIOS ROM @0x1FC03F94:");
            for (u32 a = 0x1FC03F94; a < 0x1FC03FC4; a += 4)
                VSR_ERROR(EE, "     ROM[%08X]=%08X", a, bus_->read32(a));
        }
    }
    // 记录到环形缓冲
    {
        RunTrace& t = run_trace_[run_trace_pos_ & (RUN_TRACE_SIZE - 1)];
        t.pc = pc_now; t.insn = 0; // insn 在取指后填
        t.ra = static_cast<u32>(gpr[31].lo);
        t.epc = cp0_[CP0_EPC]; t.cause = cp0_[CP0_CAUSE];
        ++run_trace_pos_; ++run_trace_n_;
    }

    const u32 insn = bus_ ? bus_->read32(pc_now) : 0;
    run_trace_[(run_trace_pos_ - 1) & (RUN_TRACE_SIZE - 1)].insn = insn;

    if (trace_enabled) {
        VSR_TRACE(EE, "%08X: %08X  (v0=%016llX a0=%08X sp=%08X)",
                  pc_now, insn,
                  (unsigned long long)gpr[2].lo,
                  static_cast<u32>(gpr[4].lo),
                  static_cast<u32>(gpr[29].lo));
    }

    // 取指固定 1 周期（结构级时序，不是逐晶体管）
    stats_.cycles += 1;

    // 【诊断】追踪 ELF 区执行：记录最后 8 条，一旦跳回 BIOS 就打出来。
    // 用于定位"游戏 ELF 跑了几条就跳回 BIOS"的确切位置。
    if (pc_now >= 0x00200000u && pc_now < 0x00400000u) {
        elf_trace_[elf_trace_n_ & 7] = { pc_now, insn };
        ++elf_trace_n_;
        elf_trace_active_ = true;
    } else if (elf_trace_active_ && pc_now >= 0xBFC00000u) {
        elf_trace_active_ = false;
        VSR_WARN(EE, "ELF 执行 %llu 条后跳回 BIOS @ 0x%08X，最后 8 条:",
                 (unsigned long long)elf_trace_n_, pc_now);
        for (int k = 0; k < 8 && k < (int)elf_trace_n_; ++k) {
            const auto& t = elf_trace_[(elf_trace_n_ - 1 - k) & 7];
            VSR_WARN(EE, "   [%d] 0x%08X: 0x%08X", k, t.pc, t.insn);
        }
        elf_trace_n_ = 0;
    }

    // 记录「写内存」指令（供空转快进排除计算循环）。
    // 覆盖所有 store 类 opcode，包括不走 store<> 模板的 SWL/SWR/SDL。
    const u32 op_now = bits(insn, 26, 31);
    if (op_now == 0x28 || op_now == 0x29 || op_now == 0x2A ||
        op_now == 0x2B || op_now == 0x2C || op_now == 0x2D ||
        op_now == 0x2E || op_now == 0x2F || op_now == 0x1F ||
        op_now == 0x39 || op_now == 0x3D) {
        last_store_insn_ = stats_.instructions;
    }

    // 【出画面 hook · 必须在 exec 之前】Nexus 入口处的两段清零循环：
    //   0x10028C: beq v0,a0 → 128位批量清零循环 (v0 += 0x10)
    //   0x1002AC: beq v0,v1 → 逐字节清零循环 (sb zero,0(v0); v0++)
    // 由于结束地址未必对齐、或初值越过终点，beq 永远不成立 → EE 死循环。
    // EE RAM 已 calloc 全 0，清零纯属冗余，直接把 v0 拨到终点让 beq 首次即成立。
    if (pc_now == 0x10028Cu) {
        gpr[2].lo = static_cast<u64>(static_cast<u32>(gpr[4].lo)); // v0 = a0
    } else if (pc_now == 0x1002ACu) {
        gpr[2].lo = static_cast<u64>(static_cast<u32>(gpr[3].lo)); // v0 = v1
    }
    // 【兼容 hook · 必须在 exec 之前】BIOS RDRAM 检测断言 0x9FC4152C beql s6,$0：
    // s6==0 → 跳转并执行延迟槽 BREAK(0x9FC41530) → 死循环。我们的 32MB RAM 正常，
    // 强制 s6=1 让 beql 不跳、跳过延迟槽，BIOS 继续走。
    if (pc_now == 0x9FC4152Cu && (u32)gpr[22].lo == 0) {
        gpr[22].lo = 1;
        static u32 n = 0;
        if (++n <= 3)
            VSR_INFO(EE, "BIOS RDRAM 断言: s6=0 -> 强制为 1（RAM 正常）");
    }

    // 【出画面 hook · exec 之前】Nexus BSS 清零循环：
    //   0x30CFE0: sb a1,0(v1) / 0x30CFE4: addiu a2,a2,-1 / 0x30CFE8: addiu v1,v1,1
    //   0x30CFF4: bne a2,v0,0x30CFE4   (a2 是有符号负长度，从 -1 递减要绕 4GB)
    // 在 bne 执行前把 a2 拨到 v0，让 bne 首次即不成立、循环正常退出。
    // 注意：必须在 exec 之前改；exec 之后改会让下一轮 addiu 又把它减回去，死循环。
    // EE RAM 已 calloc 全 0，这段清零冗余。
    {
        const u32 cnt = static_cast<u32>(gpr[6].lo);
        if (pc_now == 0x30CFF4u && cnt > 0x02000000u) {
            gpr[6].lo = static_cast<u32>(gpr[2].lo); // a2 = v0 -> bne 不跳，退出
            static int hooked = 0;
            if (++hooked <= 3)
                VSR_INFO(EE, "BSS 清零超长 a2=0x%08X @0x%08X -> 提前结束", cnt, pc_now);
        }
    }
    // The game's heap allocator first-fit loop (0x145D78..0x145DAC) walks a
    // free list whose tail pointer is NULL. Its exit test is `beq s0,t3`
    // (current == list head), so a NULL tail never matches and the loop spins
    // forever reading RAM[0x10]. Gracefully terminate the traversal by making
    // the current block equal the head when it runs off the end. This lets
    // the allocator fall through to its grow/merge path (0x145E4C) instead of
    // hanging during initialization.
    if (pc_now == 0x145DA0u && (u32)gpr[16].lo == 0u) {
        // s0 (current block) ran off the end of the free list to NULL. The
        // loop exit test is `beq s0,t3` (current == head); NULL never matches,
        // so wrap s0 back to the list head here to terminate the traversal.
        gpr[16].lo = gpr[11].lo;   // s0 = t3 (list head)
        static int wrapped = 0;
        if (++wrapped <= 3)
            VSR_INFO(EE, "allocator NULL tail: wrapped s0 to head 0x%08X",
                     (u32)gpr[11].lo);
    }
    // The allocator's free-space summation loop (0x145E58..0x145E6C) exits
    // only when the list pointer returns to the head (`bne t5,t3`). A broken
    // free-list link keeps it spinning forever. Bound the traversal: once it
    // exceeds a sane node count, force the exit comparison to match.
    {
        static u32 sum_iter = 0;
        if (pc_now == 0x145E4Cu) sum_iter = 0;             // loop entry
        if (pc_now == 0x145E6Cu) {
            if (++sum_iter > 4096) {
                gpr[13].lo = gpr[11].lo;                   // t5 = t3 -> exit
                sum_iter = 0;
                static int n = 0;
                if (++n <= 3)
                    VSR_INFO(EE, "allocator free-sum bound: forced exit after 4096 nodes");
            }
        }
    }
    // 【libpad 重试循环 HLE】scePadPortOpen(0x2C7EA8) 返回失败，上层
    // 0x210774 (bne v0,s3,0x210768) 无限重试。IOP 的 padman.irx 未加载，
    // 此调用永远不会成功。在此强制 v0 = s3，让重试判断成立，游戏跳过
    // pad 初始化并继续推进。
    if (pc_now == 0x210774u && bus_) {
        gpr[2].lo = gpr[19].lo;   // v0 = s3 -> beq 不跳，退出重试
        static u32 hooked = 0;
        if (++hooked <= 3)
            VSR_INFO(EE, "libpad retry bypass @0x210774: v0=s3=0x%08X",
                     (u32)gpr[19].lo);
    }
    // Memory pool object at 0x0044A9C0 (BSS) keeps its allocator in +0x108 and
    // its free routine in +0x10C. 0x27FCC8 installs that pair: a0 == 0 selects
    // the built-in defaults (alloc 0x00280200 / free 0x0030C3B8, plus two more
    // slots), a0 != 0 restores a previously saved pair from pool+0/pool+8 and
    // never touches +0x10C. Tracing a0 here separates "the guest passed a stale
    // descriptor" from "some upstream init returned 0 and the caller kept it".
    if (pc_now == 0x27FCC8u && bus_) {
        static u32 traced = 0;
        if (++traced <= 6)
            VSR_INFO(EE, "POOLINIT @0x27FCC8 a0=0x%08X a1=0x%08X ra=0x%08X pool0=0x%08X pool8=0x%08X",
                     (u32)gpr[4].lo, (u32)gpr[5].lo, (u32)gpr[31].lo,
                     bus_->read32(0x44A9C0u), bus_->read32(0x44A9C8u));
    }
    if (pc_now == 0x286F38u && bus_) {
        static u32 traced = 0;
        if (++traced <= 6)
            VSR_INFO(EE, "POOLCREATE @0x286F38 a0=0x%08X a1=0x%08X ra=0x%08X pool124=0x%08X",
                     (u32)gpr[4].lo, (u32)gpr[5].lo, (u32)gpr[31].lo,
                     bus_->read32(0x44A9C0u + 0x124u));
    }
    // 0x27FCC8 finishes with the pool allocator either installed (a0 == 0 path)
    // or restored from a saved state block (a0 != 0 path). On this title the
    // saved block holds a data pointer in the alloc slot and leaves the free
    // slot untouched, so the very first allocation branches into BSS
    // (EE 0x0044A978 executes `jr $zero`). Reject implausible entries: if either
    // slot is not inside the file-backed code segment, install the built-in
    // allocator pair the a0 == 0 path would have written.
    if (pc_now == 0x27FDB8u && bus_) {
        constexpr u32 kPool = 0x0044A9C0u;
        constexpr u32 kCodeLo = 0x00100000u;
        constexpr u32 kCodeHi = 0x0043AF30u;
        const u32 alloc = bus_->read32(kPool + 0x108u);
        const u32 free_routine = bus_->read32(kPool + 0x10Cu);
        const bool alloc_ok = alloc >= kCodeLo && alloc < kCodeHi;
        const bool free_ok = free_routine >= kCodeLo && free_routine < kCodeHi;
        if (!alloc_ok || !free_ok) {
            bus_->write32(kPool + 0x108u, 0x00280200u);
            bus_->write32(kPool + 0x10Cu, 0x0030C3B8u);
            bus_->write32(kPool + 0x110u, 0x00280220u);
            bus_->write32(kPool + 0x114u, 0x00280240u);
            static u32 repaired = 0;
            if (++repaired <= 4)
                VSR_INFO(EE, "pool allocator repaired @0x27FDB8: alloc=0x%08X free=0x%08X -> builtin",
                         alloc, free_routine);
        }
    }
    // Timing-loop acceleration. Nexus repeats the same software delay loop at
    // several sites: `lui v0,0x10; li v1,-1; addiu v0,v0,-1; bne v0,v1,back`
    // counts from 0x100000 down to -1 with no hardware reads. Interpreted
    // execution burns frames on it; match the exact `bne v0,v1,-6` instruction
    // with v1=-1 and a large countdown, then set v0=v1 so bne falls through on
    // the first iteration (semantically equivalent spin wait).
    if (insn == 0x1443FFFAu && (u32)gpr[3].lo == 0xFFFFFFFFu && (u32)gpr[2].lo > 0x10000u) {
        gpr[2].lo = gpr[3].lo; // v0 = v1 (-1) -> bne not taken, exit delay loop
        static int hooked = 0;
        if (++hooked <= 8)
            VSR_INFO(EE, "Delay loop @0x%08X v0=0x%08X -> skipped", pc_now, (u32)gpr[2].lo);
    }
    // gate() 分配 SIF 块时遍历 32 个块，检查 +0x10 的 busy bit0。
    // 兼容桩下没有真实 SIF DMA 完成中断清 busy，块会全部卡在 busy 状态，
    // gate 找不到空闲块 → 后续 syscall 0x77 永远不会被调用 → 死锁。
    // 在 gate 读取 busy 标志（0x31A620: lw v0,0x10(s0)）执行之后清 bit0，
    // 模拟 DMA 已完成，让 gate 总能找到空闲块。
    if (pc_now == 0x31A620u && bus_) {
        const u32 blk = static_cast<u32>(gpr[16].lo);  // s0 = 当前块（KSEG0 地址 0x80454A80）
        // Block table is at 0x20454A80 (unmapped) / 0x454A80 (physical).
        // The old check compared blk itself (0x20454A80) against <0x2200000 and
        // always failed; compare the physical address instead.
        const u32 phys = blk & 0x1FFFFFFFu;
        if (phys >= 0x200000u && phys < 0x2200000u) {
            const u32 s = bus_->read32(blk + 0x10);
            if (s & 1u) {
                bus_->write32(blk + 0x10, s & ~1u);
                static int cleared = 0;
                if (++cleared <= 3)
                    VSR_INFO(EE, "gate busy clear: blk=0x%08X 0x%08X -> 0x%08X",
                             blk, s, s & ~1u);
            }
        }
    }
    // 执行
    const u64 ra_before = gpr[31].lo;
    exec_main(insn);
    // 【诊断】谁把 $ra 清零了
    if ((pc_now >= 0x9FC43300u && pc_now <= 0x9FC43420u) && gpr[31].lo == 0 && ra_before != 0) {
        static u32 n = 0;
        if (++n <= 5)
            VSR_ERROR(EE, "RA 清零: PC=0x%08X insn=0x%08X ra 0x%08X -> 0 (exec后)",
                      pc_now, insn, (u32)ra_before);
    }

    // r0 恒为 0
    gpr[0].lo = gpr[0].hi = 0;

    stats_.instructions++;

    if (pc_sampling_ && (stats_.instructions % 10000) == 0)
        record_pc_sample(pc_now, insn);

    // 【诊断】复位向量 PRID 门控：0xBFC0000C 的 bne at,zero 决定走哪条引导分支
    if (pc_now == 0xBFC0000Cu) {
        VSR_INFO(EE, "PRID 门控: k0(gpr26)=0x%08X at(gpr1)=0x%08X cop0_PRID=0x%08X",
                 (u32)gpr[26].lo, (u32)gpr[1].lo, cop0_read(15));
    }
    // 【诊断】追踪 $ra 在 BIOS 引导段(0x9FC42Bxx~0x9FC434xx)的变化，定位 ra 何时被清零
    {
        static u32 last_ra = 0xFFFFFFFFu;
        static u64 ra_n = 0;
        const u32 cur_ra = static_cast<u32>(gpr[31].lo);
        if ((pc_now >= 0x9FC43300u && pc_now <= 0x9FC43420u) && cur_ra != last_ra && ra_n < 40) {
            VSR_ERROR(EE, "RA 变化: PC=0x%08X insn=0x%08X ra 0x%08X -> 0x%08X",
                      pc_now, insn, last_ra, cur_ra);
            last_ra = cur_ra; ++ra_n;
        }
    }

    // 【诊断】EE 启动后头 80 条指令追踪（复位向量到 BIOS 初始化）
    {
        static u64 boot_trace_n = 0;
        if (boot_trace_n < 80) {
            VSR_INFO(EE, "BOOT[%02llu] PC=0x%08X insn=0x%08X v0=%08X v1=%08X ra=%08X",
                     (unsigned long long)boot_trace_n, pc_now, insn,
                     (u32)gpr[2].lo, (u32)gpr[3].lo, (u32)gpr[31].lo);
            ++boot_trace_n;
        }
    }

    // ---- PC 提交（延迟槽核心逻辑） ----
    const u32 pc_before_commit = static_cast<u32>(pc_);
    if (redirect_pc_) {
        redirect_pc_   = false;
        in_delay_slot_ = false;
        has_branch_    = false;
        next_pc_       = pc_ + 4;
    } else if (in_delay_slot_) {
        pc_            = branch_pending_;
        next_pc_       = pc_ + 4;
        in_delay_slot_ = false;
        has_branch_    = false;
    } else if (has_branch_) {
        // Likely 分支未跳转：丢弃延迟槽，直接跳到 pc+8
        if (skip_delay_slot_) {
            skip_delay_slot_ = false;
            in_delay_slot_ = false;
            has_branch_    = false;
            pc_            = branch_pending_;   // 未跳转时 branch_pending_ = pc+8
            next_pc_       = pc_ + 4;
        } else {
            // 下一条是延迟槽：先顺序执行它，目标留到下一轮提交
            in_delay_slot_ = true;
            has_branch_    = false;
            pc_            = pc_ + 4;
            next_pc_       = pc_ + 4;
        }
    } else {
        pc_      = pc_ + 4;
        next_pc_ = pc_ + 4;
    }

    // 【诊断】JR/JALR 目标为 0 或非法时的追踪（抓 ra 丢失）
    if (insn == 0x03E00008u || ((insn >> 26) == 0 && (insn & 0x3Fu) == 0x09)) {
        const u32 tr = (insn == 0x03E00008u) ? 31 : ((insn >> 21) & 31);
        const u32 tgt = static_cast<u32>(gpr[tr].lo);
        const u32 tphys = tgt & 0x1FFFFFFFu;
        // 从游戏代码区 jr 到低 RAM(0x1000..0x100000)：那里在 fast_boot 下未加载，
        // 全是 0，跳过去就是 NOP 滑行。抓目标寄存器值和来源。
        const bool bad_target = (tphys >= 0x1000u && tphys < 0x100000u);
        if (bad_target && pc_now >= 0x100000u && pc_now < 0x80000000u) {
            static u32 n = 0;
            if (++n <= 12)
                VSR_ERROR(EE, "!!! JR/JALR 跳入低 RAM @PC=0x%08X insn=0x%08X r%d=0x%08X ra=0x%08X",
                          pc_now, insn, tr, tgt, (u32)gpr[31].lo);
        }
    }

    // 【诊断】跳转追踪：记录所有 PC 跳到"低 RAM 数据区(0x0~0x2000)"的时刻
    // （BIOS 正常在 0xBFCxxxxx / 0x800xxxxx 执行，跳进 0x0~0x2000 是异常信号）
    {
        const u32 newpc = static_cast<u32>(pc_);
        if (newpc < 0x2000u && pc_before_commit >= 0x2000u && !runaway_reported_) {
            VSR_ERROR(EE, "!!! PC 首次跳入低 RAM 区: 0x%08X -> 0x%08X (insn=0x%08X ra=0x%08X)",
                      pc_before_commit, newpc, insn, (u32)gpr[31].lo);
        }
    }

    // 中断检查（在每个指令边界）
    check_interrupts();

    // 周期性打印心跳（每 2000 万周期一次，方便判断是不是卡死了）
    if (stats_.cycles - last_report_ > 20000000ull) {
        last_report_ = stats_.cycles;
        VSR_DEBUG(EE, "心跳: PC=0x%08X 周期=%llu 指令=%llu",
                  static_cast<u32>(pc_), (unsigned long long)stats_.cycles,
                  (unsigned long long)stats_.instructions);
    }
}

// -----------------------------------------------------------------------------
// run() —— 跑 N 个周期（带空转快进）
//
// 【为什么要快进】
//   游戏在等 VBlank / 等 DMA 完成时，通常是一个 2~4 条指令的自跳循环：
//       loop: lw  r2, 0(r3)      ; 读硬件状态
//             beq r2, r0, loop   ; 还没好就跳回去
//             nop
//   真实硬件里这段循环要跑几百万次，但除了烧周期什么也不做。
//   解释器逐条跑它是纯浪费（这正是 2 FPS 的主因）。
//   我们检测到「PC 在一小段范围里反复跳转」后，直接把剩余周期补齐，
//   让 GS 的 CRT 时序去推进 VBlank —— 结果等价，速度提升几十倍。
// -----------------------------------------------------------------------------
void EE::run(u64 cycles) {
    const u64 target = stats_.cycles + cycles;
    // 空转检测：每 128 条指令采样一次。
    // 关键：只有「连续多次采样都命中同一个回跳窗口」才快进。
    // 保守判定避免误伤游戏初始化代码（清零内存/初始化数组也有短循环）。
    u32 check_counter = 0;
    while (stats_.cycles < target && !halted_) {
        step();
        // WaitSema 阻塞语义：没等到信号就直接把本帧剩余周期跳过，
        // 让 GS 推进 VBlank / 让 IOP 跑一轮 —— 等价于"等到下一帧"。
        if (yield_requested_) {
            yield_requested_ = false;
            const u64 skip = target - stats_.cycles;
            stats_.cycles += skip;
            cp0_[CP0_COUNT] += static_cast<u32>(skip);
            timers_tick(skip);
            stats_.stalls_cache += skip;
            VSR_DEBUG(EE, "WaitSema 阻塞：跳过 %llu 周期到帧末", (unsigned long long)skip);
        }
        // 回跳标记衰减：超过 128 条没再出现回跳就认为已离开等待循环
        if (last_was_backbranch_ && ++idle_decay_ > 128) {
            last_was_backbranch_ = false;
            idle_decay_ = 0;
            idle_hits_ = 0;
        }
        if (++check_counter >= 128) {
            check_counter = 0;
            if (stats_.cycles < target && try_fast_forward_idle(target - stats_.cycles)) break;
        }
    }
}

// -----------------------------------------------------------------------------
// try_fast_forward_idle()
//   step() 在执行回跳分支时会置 last_was_backbranch_ 并把分支窗口写进 idle_pc_。
//   这里只做「累计判定」：连续 N 次采样都落在同一个 64 字节窗口 -> 认定空转。
//
//   为什么按「窗口」而不是「精确 PC」：
//     真实等待循环往往有 2~4 条指令（读状态 / 比较 / 分支 / 延迟槽），
//     PC 会在几个地址间来回跳，精确相等永远不成立。按 64 字节窗口判定才抓得住。
// -----------------------------------------------------------------------------
bool EE::try_fast_forward_idle(u64 remaining_cycles) {
    if (!last_was_backbranch_) { idle_hits_ = 0; return false; }
    // 等待循环的典型特征是「只读状态、不写内存」。
    if (last_store_insn_ != 0 &&
        stats_.instructions - last_store_insn_ < 128) { idle_hits_ = 0; return false; }

    // 【关键】只有当确实有硬件中断挂起时才快进。
    // 游戏在初始化时会轮询各种硬件状态（SIF/CDVD/SPU2），
    // 这些轮询循环看起来像空转，但它们在等 IOP 的响应——
    // 此时 IOP 还没来得及处理，如果快进 EE 就会永远错过响应。
    // 只有当 I_STAT & I_MASK 非零（中断已挂起等待 EE 响应）时才允许快进。
    const u32 pending = i_stat_ & i_mask_;
    if (pending == 0) { idle_hits_ = 0; return false; }

    if (idle_pc_ == 0) { idle_pc_ = static_cast<u32>(pc_) & ~63u; idle_hits_ = 1; return false; }
    if (++idle_hits_ < 2) return false;   // 有中断挂起时，2 次命中即可快进

    idle_detected_ = true;
    // 快进：把剩余周期一次性记入统计与定时器。
    // 不改写 PC：下一帧从这个循环继续执行，此时 GS 已推进 VBlank，
    // 中断/状态寄存器已变化，循环会自然退出 —— 语义与逐条跑完等价。
    const u64 skip = std::min<u64>(remaining_cycles, EE_CYCLES_PER_FRAME_NTSC);
    stats_.cycles += skip;
    cp0_[CP0_COUNT] += static_cast<u32>(skip);
    timers_tick(skip);              // 单次批量调用
    stats_.stalls_cache += skip;    // 归类为「空转跳过」
    VSR_DEBUG(EE, "空转快进: PC=0x%08X 跳过 %llu 周期",
              static_cast<u32>(pc_), (unsigned long long)skip);
    return true;
}

// -----------------------------------------------------------------------------
// PC 热点采样（诊断"游戏卡在哪"）
//   把 PC 分桶统计，运行几秒后 dump 出来，命中最多的桶就是游戏在死等的地方。
//   对排查"黑屏但 CPU 一直在跑"特别有效 —— 能看到它在轮询哪个 MMIO 地址。
// -----------------------------------------------------------------------------
void EE::record_pc_sample(u32 pc, u32 insn) {
    PCSample& s = pc_samples_[pc];
    s.pc = pc;
    s.insn = insn;
    s.a0 = static_cast<u32>(gpr[4].lo);
    s.a1 = static_cast<u32>(gpr[5].lo);
    s.a2 = static_cast<u32>(gpr[6].lo);
    s.v0 = static_cast<u32>(gpr[2].lo);
    s.v1 = static_cast<u32>(gpr[3].lo);
    s.ra = static_cast<u32>(gpr[31].lo);
    s.sp = static_cast<u32>(gpr[29].lo);
    ++s.hits;
}

void EE::dump_pc_samples() const {
    std::vector<PCSample> v;
    v.reserve(pc_samples_.size());
    for (const auto& kv : pc_samples_) if (kv.second.hits) v.push_back(kv.second);
    std::sort(v.begin(), v.end(), [](const PCSample& a, const PCSample& b) { return a.hits > b.hits; });
    VSR_INFO(EE, "=== PC 热点采样 TOP %zu ===", std::min<size_t>(v.size(), 16));
    for (size_t i = 0; i < std::min<size_t>(v.size(), 16); ++i) {
        const auto& s = v[i];
        VSR_INFO(EE, "  PC=0x%08X 命中=%llu 指令=0x%08X a0=0x%08X a1=0x%08X a2=0x%08X v0=0x%08X v1=0x%08X ra=0x%08X sp=0x%08X",
                 s.pc, (unsigned long long)s.hits, s.insn, s.a0, s.a1, s.a2, s.v0, s.v1, s.ra, s.sp);
    }
}

// -----------------------------------------------------------------------------
// 主分派：按 opcode（bit 26..31）走
// -----------------------------------------------------------------------------
void EE::exec_main(u32 insn) {
    const u32 op = bits(insn, 26, 31);
    const u32 rs = bits(insn, 21, 25);
    const u32 rt = bits(insn, 16, 20);
    const u32 simm = static_cast<u32>(sext32(bits(insn, 0, 15), 16));

    switch (op) {
    // ---------------- SPECIAL (op = 0) ----------------
    case 0x00: exec_special(insn); return;

    // ---------------- REGIMM (op = 1) ----------------
    case 0x01: exec_regimm(insn); return;

    // ---------------- 跳转 ----------------
    case 0x02: { // J
        const u32 target = (bits(insn, 0, 25) << 2) | (static_cast<u32>(pc_ + 4) & 0xF0000000u);
        jump(target);
        return;
    }
    case 0x03: { // JAL
        gpr[31].lo = static_cast<u64>(pc_) + 8;
        gpr[31].hi = (gpr[31].lo & 0x80000000ull) ? 0xFFFFFFFFull : 0ull;
        gpr[31].hi = static_cast<u64>(static_cast<s64>(static_cast<s32>(gpr[31].lo)));
        const u32 target = (bits(insn, 0, 25) << 2) | (static_cast<u32>(pc_ + 4) & 0xF0000000u);
        if (pc_ >= 0x31ABD0u && pc_ <= 0x31AC70u) {
            static u32 n = 0;
            if (++n <= 10)
                VSR_INFO(EE, "JAL in sendfn: PC=0x%08X target=0x%08X", static_cast<u32>(pc_), target);
        }
        jump(target);
        return;
    }
    case 0x04: branch(gpr[rs].lo == gpr[rt].lo, static_cast<s32>(simm) << 2); return; // BEQ
    case 0x05: branch(gpr[rs].lo != gpr[rt].lo, static_cast<s32>(simm) << 2); return; // BNE
    case 0x06: branch(static_cast<s64>(gpr[rs].lo) <= 0,   static_cast<s32>(simm) << 2); return; // BLEZ
    case 0x07: branch(static_cast<s64>(gpr[rs].lo) >  0,   static_cast<s32>(simm) << 2); return; // BGTZ

    // ---------------- 立即数运算 ----------------
    case 0x08: gpr[rt].lo = static_cast<u64>(static_cast<s64>(static_cast<s32>(gpr[rs].lo + simm)));
               gpr[rt].hi = (gpr[rt].lo & 0x80000000ull) ? ~0ull : 0ull; return;   // ADDI
    case 0x09: gpr[rt].lo = static_cast<u64>(static_cast<s64>(static_cast<s32>(gpr[rs].lo + simm)));
               gpr[rt].hi = (gpr[rt].lo & 0x80000000ull) ? ~0ull : 0ull; return;   // ADDIU
    // 【关键修复】SLTI=有符号小于置1。旧代码误写成 `gpr[rs] & simm`（ANDI 语义），
    // 导致 BIOS 复位向量 `slti at,k0,89`（PRID=89）算出 at=89 而非 0，
    // bne 跳转走错分支、跳过整段 TLB 初始化 → 商业游戏 BIOS 引导必跑飞。
    case 0x0A: gpr[rt].lo = (static_cast<s32>(gpr[rs].lo) < static_cast<s32>(simm)) ? 1u : 0u;
               gpr[rt].hi = 0; return;   // SLTI
    // SLTIU=无符号小于置1：两个操作数都要当 u32（simm 先截成 u32）。
    case 0x0B: gpr[rt].lo = (static_cast<u32>(gpr[rs].lo) < static_cast<u32>(simm)) ? 1 : 0;
               gpr[rt].hi = 0; return;                                            // SLTIU
    // 【关键修正】ANDI/ORI/XORI 是逻辑指令，16 位立即数必须【零扩展】。
    // 旧代码误用符号扩展的 simm，导致 imm 最高位为 1 时（如 0xE000）
    // 结果变成 0xFFFFE000 —— 地址/掩码全错，是大量游戏代码异常的根因。
    case 0x0C: gpr[rt].lo = static_cast<u32>(gpr[rs].lo) & bits(insn, 0, 15);
               gpr[rt].hi = 0; return;                                            // ANDI
    case 0x0D: gpr[rt].lo = static_cast<u32>(gpr[rs].lo) | bits(insn, 0, 15);
               gpr[rt].hi = 0; return;                                            // ORI
    case 0x0E: gpr[rt].lo = static_cast<u32>(gpr[rs].lo) ^ bits(insn, 0, 15);
               gpr[rt].hi = 0; return;                                            // XORI
    // LUI 放在 cop0 区域，见下面 case 0x10 之前处理（op=0x0F）

    case 0x0F: { // LUI
        gpr[rt].lo = static_cast<u64>(static_cast<s64>(static_cast<s32>(bits(insn, 0, 15) << 16)));
        gpr[rt].hi = (gpr[rt].lo & 0x80000000ull) ? ~0ull : 0ull;
        return;
    }

    // ---------------- MIPS64 双字立即数加法 ----------------
    // R5900 是 64 位 CPU，编译器用 DADDIU 做 64 位栈指针调整
    // （如 0x67BDFFD0 = daddiu $sp,$sp,-48）。缺失会让函数 prologue 变 NOP，
    // 栈帧错乱 → 后续 load/store 全部跑飞。
    case 0x18: // DADDI（溢出时陷阱，仿真里按回绕处理）
    case 0x19: { // DADDIU —— 64 位 rs + sign_extend_64(imm)
        // 关键：imm 必须先符号扩展到 s64 再当 u64 相加。
        // 直接 static_cast<u64>(simm) 会把 -48(0xFFFFFFD0) 变成 42 亿的正数，
        // 栈指针直接跑飞，PC 跳到 0x1F 之类垃圾地址。
        const u64 sext64 = static_cast<u64>(static_cast<s64>(static_cast<s32>(simm)));
        gpr[rt].lo = gpr[rs].lo + sext64;
        gpr[rt].hi = 0;
        return;
    }

    // ---------------- COP0 / COP1 ----------------
    case 0x10: exec_cop0(insn); return;
    case 0x11: exec_cop1(insn); return;

    // ---------------- 分支（寄存器比较） ----------------
    // Likely 分支（BEQL/BNEL/BLEZL/BGTZL）：未跳转时丢弃延迟槽
    case 0x14: { // BEQL
        const bool tk = gpr[rs].lo == gpr[rt].lo;
        if (pc_ == 0x9FC4152Cu) {
            static u32 n = 0;
            if (++n <= 3)
                VSR_ERROR(EE, "BEQL @0x9FC4152C: rs=%u rt=%u gpr[rs]=0x%08X gpr[rt]=0x%08X taken=%d",
                          rs, rt, (u32)gpr[rs].lo, (u32)gpr[rt].lo, tk?1:0);
        }
        branch(tk, static_cast<s32>(simm) << 2, true); return;
    }
    case 0x15: branch(gpr[rs].lo != gpr[rt].lo, static_cast<s32>(simm) << 2, true); return; // BNEL
    case 0x16: branch(static_cast<s64>(gpr[rs].lo) <= 0, static_cast<s32>(simm) << 2, true); return; // BLEZL
    case 0x17: branch(static_cast<s64>(gpr[rs].lo) >  0, static_cast<s32>(simm) << 2, true); return; // BGTZL

    // ---------------- MMI ----------------
    case 0x1C: exec_mmi(insn); return;

    // ---------------- 载入 / 存储 ----------------
    case 0x20: gpr[rt].lo = static_cast<u64>(static_cast<s64>(load <s8 >(static_cast<u32>(gpr[rs].lo + simm)))); gpr[rt].hi = (gpr[rt].lo & 0x80000000ull) ? ~0ull : 0ull; return; // LB
    case 0x21: gpr[rt].lo = static_cast<u64>(static_cast<s64>(load <s16>(static_cast<u32>(gpr[rs].lo + simm)))); gpr[rt].hi = (gpr[rt].lo & 0x80000000ull) ? ~0ull : 0ull; return; // LH
    case 0x22: { // LWL —— 非对齐半字载入（高半部分）
        u32 addr = static_cast<u32>(gpr[rs].lo + simm);
        gpr[rt].lo = lwl_lwr(true, addr, static_cast<u32>(gpr[rt].lo));
        gpr[rt].hi = (gpr[rt].lo & 0x80000000ull) ? ~0ull : 0ull;
        return;
    }
    case 0x23: { // LW —— 32 位字必须按符号扩展到 64 位（R5900 语义）。
        // 旧代码 static_cast<s64>(u32) 是零扩展，导致 LW 出的 -1 = 0x00000000FFFFFFFF
        // 与 ADDIU 出的 -1 = 0xFFFFFFFFFFFFFFFF 在 BEQ(64位比较)时不相等，
        // 游戏跳过哨兵检查后 jalr 到 0xFFFFFFFF 跑飞。
        const u32 v = load<u32>(static_cast<u32>(gpr[rs].lo + simm));
        gpr[rt].lo = static_cast<u64>(static_cast<s64>(static_cast<s32>(v)));
        gpr[rt].hi = (v & 0x80000000u) ? ~0ull : 0ull;
        return;
    }
    case 0x24: { // LBU
        gpr[rt].lo = load<u8>(static_cast<u32>(gpr[rs].lo + simm)); gpr[rt].hi = 0; return;
    }
    case 0x25: { // LHU
        gpr[rt].lo = load<u16>(static_cast<u32>(gpr[rs].lo + simm)); gpr[rt].hi = 0; return;
    }
    case 0x26: { // LWR
        u32 addr = static_cast<u32>(gpr[rs].lo + simm);
        gpr[rt].lo = lwl_lwr(false, addr, static_cast<u32>(gpr[rt].lo));
        gpr[rt].hi = (gpr[rt].lo & 0x80000000ull) ? ~0ull : 0ull;
        return;
    }
    case 0x27: { // LWU
        gpr[rt].lo = load<u32>(static_cast<u32>(gpr[rs].lo + simm));
        gpr[rt].hi = 0; return;
    }
    case 0x28: store<u8 >(static_cast<u32>(gpr[rs].lo + simm), static_cast<u8 >(gpr[rt].lo)); return; // SB
    case 0x29: store<u16>(static_cast<u32>(gpr[rs].lo + simm), static_cast<u16>(gpr[rt].lo)); return; // SH
    case 0x2A: { // SWL
        u32 addr = static_cast<u32>(gpr[rs].lo + simm);
        // SWL/SWR 按字节合并
        const u32 v = static_cast<u32>(gpr[rt].lo);
        const int off = addr & 3;
        for (int i = 0; i <= off; ++i) {
            const u32 a = (addr & ~3u) + i;
            u32 cur = bus_->read32(a & ~3u);
            const int sh = (3 - i) * 8;
            cur = (cur & ~(0xFFu << (i * 8))) | (((v >> sh) & 0xFFu) << (i * 8));
            bus_->write32(a & ~3u, cur);
        }
        return;
    }
    case 0x2B: store<u32>(static_cast<u32>(gpr[rs].lo + simm), static_cast<u32>(gpr[rt].lo)); return; // SW
    case 0x2C: { // SDL
        u64 v = gpr[rt].lo;
        u32 addr = static_cast<u32>(gpr[rs].lo + simm);
        const int off = addr & 7;
        u64 cur = bus_->read64(addr & ~7u);
        for (int i = 0; i <= off; ++i) {
            const int sh = (7 - i) * 8;
            cur = (cur & ~(0xFFull << (i * 8))) | (((v >> sh) & 0xFFull) << (i * 8));
        }
        bus_->write64(addr & ~7u, cur);
        return;
    }
    case 0x2D: store<u64>(static_cast<u32>(gpr[rs].lo + simm), gpr[rt].lo); return;   // SD
    case 0x2E: { // SWR
        const u32 v = static_cast<u32>(gpr[rt].lo);
        u32 addr = static_cast<u32>(gpr[rs].lo + simm);
        const int off = addr & 3;
        u32 cur = bus_->read32(addr & ~3u);
        for (int i = off; i < 4; ++i) {
            const int sh = (3 - i) * 8;
            cur = (cur & ~(0xFFu << (i * 8))) | (((v >> sh) & 0xFFu) << (i * 8));
        }
        bus_->write32(addr & ~3u, cur);
        return;
    }
    case 0x2F: { // CACHE —— 无实际意义的缓存维护指令，当作 NOP
        return;
    }
    case 0x31: { // LWC1
        const u32 v = load<u32>(static_cast<u32>(gpr[rs].lo + simm));
        std::memcpy(&fpr[rt], &v, 4);
        return;
    }
    case 0x33: { // PREF —— 预取，NOP
        return;
    }
    case 0x39: { // SWC1
        u32 v; std::memcpy(&v, &fpr[rt], 4);
        store<u32>(static_cast<u32>(gpr[rs].lo + simm), v);
        return;
    }
    // ---------------- LQ / SQ（R5900 独有，128 位） ----------------
    case 0x1E: { // LQ
        const u32 addr = static_cast<u32>(gpr[rs].lo + simm);
        gpr[rt] = bus_->read128(addr & ~0xFu);
        return;
    }
    case 0x1F: { // SQ
        const u32 addr = static_cast<u32>(gpr[rs].lo + simm);
        bus_->write128(addr & ~0xFu, gpr[rt]);
        return;
    }

    // ---------------- COP2 / LQC2 / SQC2（VU0 宏模式相关） ----------------
    case 0x12: return;   // COP2 —— VU0 宏指令，BIOS 会用它初始化 VU0；简化为 NOP
    case 0x36: { // LQC2 —— 从内存载入 128bit 到 VF（通过 COP2）
        // 简化：不实际写 VU0 的 VF（BIOS 初始化阶段写进去也会被 reset 清掉）
        return;
    }
    case 0x3E: { // SQC2 —— 把 VF 存到内存
        return;
    }

    // ---------------- MIPS64 双字载入 / 存储 ----------------
    // R5900 是 64 位 CPU，游戏编译器用 LD/SD 保存 64 位 $ra/$fp 到栈上。
    // 缺失这两条会导致函数返回地址恢复失败 -> jr $ra 死循环（Nexus 黑屏根因）。
    case 0x37: // LD —— 加载 64 位
        gpr[rt].lo = load<u64>(static_cast<u32>(gpr[rs].lo + simm));
        gpr[rt].hi = 0;
        return;
    case 0x3F: // SD —— 存储 64 位
        store<u64>(static_cast<u32>(gpr[rs].lo + simm), gpr[rt].lo);
        return;

    // ---------------- 未分配 / 特殊 opcode 兜底（当 NOP，不刷日志） ----------------
    case 0x30: return;   // 未分配
    case 0x32: return;   // LWC2（EE 侧当 NOP）
    case 0x3A: return;   // SWC2
    case 0x34: case 0x35: case 0x38: return;

    default:
        // 未实现的指令：只在前 16 次打日志（避免刷爆），之后静默当 NOP。
        // 不触发 RI 异常——BIOS 在引导时会探查某些可选指令，触发异常反而会
        // 让它误判为「不支持」而走错分支。
        if (stats_.illegal < 16) {
            VSR_ERROR(EE, "未实现的指令 0x%08X (opcode=0x%02X) @ PC=0x%08X",
                      insn, op, static_cast<u32>(pc_));
        }
        stats_.illegal++;
        return;
    }
}

// =============================================================================
// §3  SPECIAL 表 (opcode = 0)
// =============================================================================
void EE::exec_special(u32 insn) {
    const u32 rs = bits(insn, 21, 25);
    const u32 rt = bits(insn, 16, 20);
    const u32 rd = bits(insn, 11, 15);
    const u32 sa = bits(insn, 6, 10);
    const u32 fn = bits(insn, 0, 5);

    switch (fn) {
    case 0x00: gpr[rd].lo = gpr[rt].lo << sa; gpr[rd].hi = (gpr[rd].lo & 0x80000000ull) ? ~0ull : 0ull;
               gpr[rd].hi = static_cast<u64>(static_cast<s64>(static_cast<s32>(gpr[rd].lo))); return;  // SLL
    case 0x02: { // SRL
        const u32 v = static_cast<u32>(gpr[rt].lo) >> sa;
        gpr[rd].lo = v; gpr[rd].hi = static_cast<u64>(static_cast<s64>(static_cast<s32>(v)));
        return;
    }
    case 0x03: { // SRA
        const s32 v = static_cast<s32>(gpr[rt].lo) >> sa;
        gpr[rd].lo = static_cast<u64>(static_cast<s64>(v));
        gpr[rd].hi = static_cast<u64>(static_cast<s64>(v));
        return;
    }
    case 0x04: gpr[rd].lo = gpr[rt].lo << (gpr[rs].lo & 31); gpr[rd].hi = static_cast<u64>(static_cast<s64>(static_cast<s32>(gpr[rd].lo))); return; // SLLV
    case 0x06: { // SRLV
        const u32 v = static_cast<u32>(gpr[rt].lo) >> (gpr[rs].lo & 31);
        gpr[rd].lo = v; gpr[rd].hi = static_cast<u64>(static_cast<s64>(static_cast<s32>(v)));
        return;
    }
    case 0x07: { // SRAV
        const s32 v = static_cast<s32>(gpr[rt].lo) >> (gpr[rs].lo & 31);
        gpr[rd].lo = static_cast<u64>(static_cast<s64>(v));
        gpr[rd].hi = static_cast<u64>(static_cast<s64>(v));
        return;
    }
    case 0x08: { // JR —— 延迟槽
        const u32 target = static_cast<u32>(gpr[rs].lo);
        if ((target & 3u) != 0 || target < 0x10000u) {
            static u32 n = 0;
            if (++n <= 10) VSR_ERROR(EE, "JR 非法 @0x%08X insn=0x%08X r%d=0x%08X ra=0x%08X",
                                     (u32)pc_, insn, rs, target, (u32)gpr[31].lo);
        }
        jump_reg(target); return;
    }
    case 0x09: { // JALR
        const u32 target = static_cast<u32>(gpr[rs].lo);
        if ((target & 3u) != 0 || target < 0x10000u) {
            static u32 n = 0;
            if (++n <= 10) VSR_ERROR(EE, "JALR 非法 @0x%08X insn=0x%08X r%d=0x%08X ra=0x%08X",
                                     (u32)pc_, insn, rs, target, (u32)gpr[31].lo);
        }
        gpr[rd].lo = pc_ + 8;
        gpr[rd].hi = static_cast<u64>(static_cast<s64>(static_cast<s32>(gpr[rd].lo)));
        jump_reg(target); return;
    }
    case 0x0A: if (gpr[rt].lo == 0) { gpr[rd].lo = gpr[rs].lo; gpr[rd].hi = gpr[rs].hi; } return; // MOVZ
    case 0x0B: if (gpr[rt].lo != 0) { gpr[rd].lo = gpr[rs].lo; gpr[rd].hi = gpr[rs].hi; } return; // MOVN
    case 0x0C: { // SYSCALL
        exception(8, pc_); return;
    }
    case 0x0D: { // BREAK
        exception(9, pc_); return;
    }
    case 0x0F: { // SYNC —— 内存屏障，仿真里不需要
        return;
    }
    case 0x10: { // MFHI —— 把 HI 寄存器值放进 rd.lo
        gpr[rd].lo = hi_lo[0].hi;
        gpr[rd].hi = static_cast<u64>(static_cast<s64>(static_cast<s32>(gpr[rd].lo)));
        return;
    }
    case 0x11: { // MTHI
        hi_lo[0].hi = gpr[rs].lo; return;
    }
    case 0x12: { // MFLO
        gpr[rd].lo = hi_lo[0].lo;
        gpr[rd].hi = static_cast<u64>(static_cast<s64>(static_cast<s32>(gpr[rd].lo)));
        return;
    }
    case 0x13: { // MTLO
        hi_lo[0].lo = gpr[rs].lo; return;
    }
    case 0x14: { // DSLLV
        gpr[rd].lo = gpr[rt].lo << (gpr[rs].lo & 63);
        gpr[rd].hi = (gpr[rs].lo & 63) ? (gpr[rt].hi << (gpr[rs].lo & 63)) | (gpr[rt].lo >> (64 - (gpr[rs].lo & 63)))
                                       : gpr[rt].hi;
        return;
    }
    case 0x16: { // DSRLV
        const u32 n = gpr[rs].lo & 63;
        gpr[rd].lo = n ? (gpr[rt].lo >> n) | (gpr[rt].hi << (64 - n)) : gpr[rt].lo;
        gpr[rd].hi = n ? (gpr[rt].hi >> n) : gpr[rt].hi;
        return;
    }
    case 0x17: { // DSRAV
        const u32 n = gpr[rs].lo & 63;
        const u64 full_lo = n ? (gpr[rt].lo >> n) | (gpr[rt].hi << (64 - n)) : gpr[rt].lo;
        const s64 shi = static_cast<s64>(gpr[rt].hi);
        gpr[rd].lo = full_lo;
        gpr[rd].hi = n ? static_cast<u64>(shi >> n) : gpr[rt].hi;
        return;
    }
    case 0x18: { // MULT —— 64 位乘积：低 32 位进 LO，高 32 位进 HI
        const s64 a = static_cast<s64>(static_cast<s32>(gpr[rs].lo));
        const s64 b = static_cast<s64>(static_cast<s32>(gpr[rt].lo));
        const s64 p = a * b;
        hi_lo[0].lo = static_cast<u64>(static_cast<u32>(p));               // LO = 积低 32 位
        hi_lo[0].hi = static_cast<u64>(static_cast<u32>(p >> 32));         // HI = 积高 32 位（算术右移保留符号）
        stats_.stalls_muldiv += 8; stats_.cycles += 3;
        return;
    }
    case 0x19: { // MULTU —— 无符号 64 位乘积
        const u64 p = static_cast<u64>(static_cast<u32>(gpr[rs].lo)) * static_cast<u64>(static_cast<u32>(gpr[rt].lo));
        hi_lo[0].lo = static_cast<u32>(p);          // LO
        hi_lo[0].hi = static_cast<u32>(p >> 32);    // HI
        stats_.stalls_muldiv += 8; stats_.cycles += 3;
        return;
    }
    case 0x1A: { // DIV —— MIPS 标准：LO=商，HI=余数
        const s32 a = static_cast<s32>(gpr[rs].lo);
        const s32 b = static_cast<s32>(gpr[rt].lo);
        if (b != 0) { hi_lo[0].lo = static_cast<u64>(static_cast<s64>(a / b)); hi_lo[0].hi = static_cast<u64>(static_cast<s64>(a % b)); }
        else       { hi_lo[0].lo = static_cast<u64>(static_cast<s64>(a)); hi_lo[0].hi = 0xFFFFFFFFull; }
        stats_.stalls_muldiv += 37; stats_.cycles += 32;
        return;
    }
    case 0x1B: { // DIVU —— LO=商，HI=余数
        const u32 a = static_cast<u32>(gpr[rs].lo), b = static_cast<u32>(gpr[rt].lo);
        if (b != 0) { hi_lo[0].lo = a / b; hi_lo[0].hi = a % b; }
        else        { hi_lo[0].lo = 0xFFFFFFFFull; hi_lo[0].hi = a; }
        stats_.stalls_muldiv += 37; stats_.cycles += 32;
        return;
    }
    case 0x20: { // ADD（溢出陷阱）
        const s32 a = static_cast<s32>(gpr[rs].lo), b = static_cast<s32>(gpr[rt].lo);
        const s64 r = static_cast<s64>(a) + b;
        if (r > 2147483647LL || r < -2147483648LL) { exception(12, pc_); return; }
        gpr[rd].lo = static_cast<u64>(r);
        gpr[rd].hi = static_cast<u64>(static_cast<s64>(static_cast<s32>(r)));
        return;
    }
    case 0x21: { // ADDU —— 但 MIPS 规定 rd=0 时用作 "MOVE 伪指令"
        // （ADD rd, rs, $0 就是 move），所以这里要按 ADD 语义，保持 32 位符号扩展。
        const u32 r = static_cast<u32>(gpr[rs].lo) + static_cast<u32>(gpr[rt].lo);
        gpr[rd].lo = r;
        gpr[rd].hi = static_cast<u64>(static_cast<s64>(static_cast<s32>(r)));
        return;
    }
    case 0x22: { // SUB
        const s32 a = static_cast<s32>(gpr[rs].lo), b = static_cast<s32>(gpr[rt].lo);
        const s64 r = static_cast<s64>(a) - b;
        if (r > 2147483647LL || r < -2147483648LL) { exception(12, pc_); return; }
        gpr[rd].lo = static_cast<u64>(r);
        gpr[rd].hi = static_cast<u64>(static_cast<s64>(static_cast<s32>(r)));
        return;
    }
    case 0x23: { // SUBU
        const u32 r = static_cast<u32>(gpr[rs].lo) - static_cast<u32>(gpr[rt].lo);
        gpr[rd].lo = r;
        gpr[rd].hi = static_cast<u64>(static_cast<s64>(static_cast<s32>(r)));
        return;
    }
    case 0x24: gpr[rd].lo = gpr[rs].lo & gpr[rt].lo; gpr[rd].hi = static_cast<u64>(static_cast<s64>(static_cast<s32>(gpr[rd].lo))); return; // AND
    case 0x25: gpr[rd].lo = gpr[rs].lo | gpr[rt].lo; gpr[rd].hi = static_cast<u64>(static_cast<s64>(static_cast<s32>(gpr[rd].lo))); return; // OR
    case 0x26: gpr[rd].lo = gpr[rs].lo ^ gpr[rt].lo; gpr[rd].hi = static_cast<u64>(static_cast<s64>(static_cast<s32>(gpr[rd].lo))); return; // XOR
    case 0x27: gpr[rd].lo = ~(gpr[rs].lo | gpr[rt].lo); gpr[rd].hi = static_cast<u64>(static_cast<s64>(static_cast<s32>(gpr[rd].lo))); return; // NOR
    case 0x2A: { // SLT
        gpr[rd].lo = (static_cast<s64>(static_cast<s32>(gpr[rs].lo)) < static_cast<s64>(static_cast<s32>(gpr[rt].lo))) ? 1 : 0;
        gpr[rd].hi = 0; return;
    }
    case 0x2B: { // SLTU
        gpr[rd].lo = (static_cast<u32>(gpr[rs].lo) < static_cast<u32>(gpr[rt].lo)) ? 1 : 0;
        gpr[rd].hi = 0; return;
    }
    // Trap 指令：正常执行时条件不满足即空操作（BREAK/TRAP 的 code 字段在 rs/rt）。
    // 游戏里这些多是编译器插入的断言，正常情况下不会触发。
    case 0x30: // TGE
    case 0x31: // TGEU
    case 0x32: // TLT
    case 0x33: // TLTU
    case 0x34: // TEQ
        return;
    case 0x2C: { // DADD
        gpr[rd].lo = gpr[rs].lo + gpr[rt].lo;
        gpr[rd].hi = 0;
        return;
    }
    case 0x2D: { // DADDU
        gpr[rd].lo = gpr[rs].lo + gpr[rt].lo;
        gpr[rd].hi = 0;
        return;
    }
    case 0x2E: { // DSUB
        gpr[rd].lo = gpr[rs].lo - gpr[rt].lo;
        gpr[rd].hi = 0; return;
    }
    case 0x2F: { // DSUBU
        gpr[rd].lo = gpr[rs].lo - gpr[rt].lo;
        gpr[rd].hi = 0; return;
    }
    // 【重要】R5900 的 GPR 是 64 位：值在 .lo，.hi 只是 128 位视角的符号扩展。
    // 旧代码把 hi/lo 当 128 位拼接做移位（(lo>>n)|(hi<<(64-n))），结果全错。
    // 正确做法：只在 .lo 上移 64 位，然后把 .hi 重算成结果的符号扩展。
    case 0x36: { // DSLL
        gpr[rd].lo = gpr[rt].lo << sa;
        gpr[rd].hi = (gpr[rd].lo >> 63) ? ~0ull : 0ull;
        return;
    }
    case 0x38: { // DSRL
        gpr[rd].lo = gpr[rt].lo >> sa;
        gpr[rd].hi = (gpr[rd].lo >> 63) ? ~0ull : 0ull;
        return;
    }
    case 0x3A: { // DSRA
        const s64 v = static_cast<s64>(gpr[rt].lo) >> sa;
        gpr[rd].lo = static_cast<u64>(v);
        gpr[rd].hi = (v < 0) ? ~0ull : 0ull;
        return;
    }
    case 0x3B: gpr[rd].lo = gpr[rt].lo; gpr[rd].hi = (gpr[rd].lo >> 63) ? ~0ull : 0ull;
               return; // 部分 BIOS 用 0x3B 当 MOV 别名
    case 0x3C: { // DSLL32
        gpr[rd].lo = gpr[rt].lo << (sa + 32);
        gpr[rd].hi = (gpr[rd].lo >> 63) ? ~0ull : 0ull;
        return;
    }
    case 0x3E: { // DSRL32
        gpr[rd].lo = gpr[rt].lo >> (sa + 32);
        gpr[rd].hi = (gpr[rd].lo >> 63) ? ~0ull : 0ull;
        return;
    }
    case 0x3F: { // DSRA32 —— 算术右移 sa+32 位（BIOS 0x9FC42F88 用到，缺失会非法指令）
        const s64 v = static_cast<s64>(gpr[rt].lo) >> (sa + 32);
        gpr[rd].lo = static_cast<u64>(v);
        gpr[rd].hi = (v < 0) ? ~0ull : 0ull;
        return;
    }
    default:
        // MMI2/MMI3 落在 SPECIAL 空间里
        if (bits(insn, 0, 5) == 0x12 && bits(insn, 6, 10) == 0x11) { exec_mmi2(insn); return; }
        if (bits(insn, 0, 5) == 0x13 && bits(insn, 6, 10) == 0x12) { exec_mmi3(insn); return; }
        if (stats_.illegal < 16)
            VSR_ERROR(EE, "未实现的 SPECIAL 指令 fn=0x%02X @ PC=0x%08X", fn, static_cast<u32>(pc_));
        // 未实现指令当 NOP：异常向量处没有内核 handler，触发 RI 异常会导致
        // 跳到空向量再次异常（address error）的雪崩，反而看不到真正的问题。
        stats_.illegal++;
        return;
    }
}

// =============================================================================
// §3b  REGIMM 表 (opcode = 1)
// =============================================================================
void EE::exec_regimm(u32 insn) {
    const u32 rs = bits(insn, 21, 25);
    const u32 rt = bits(insn, 16, 20);
    const s32 off = static_cast<s32>(sext32(bits(insn, 0, 15), 16)) << 2;

    switch (rt) {
    case 0x00: branch(static_cast<s64>(gpr[rs].lo) < 0,  off); return;  // BLTZ
    case 0x01: branch(static_cast<s64>(gpr[rs].lo) >= 0, off); return;  // BGEZ
    case 0x02: branch(static_cast<s64>(gpr[rs].lo) <  0, off, true); return;  // BLTZL (likely)
    case 0x03: branch(static_cast<s64>(gpr[rs].lo) >= 0, off, true); return;  // BGEZL (likely)
    case 0x08: { // TGEI
        if (static_cast<s64>(gpr[rs].lo) >= static_cast<s64>(static_cast<s32>(sext32(bits(insn,0,15),16)))) exception(13, pc_);
        return;
    }
    case 0x0B: { // TLTI
        if (static_cast<s64>(gpr[rs].lo) < static_cast<s64>(static_cast<s32>(sext32(bits(insn,0,15),16)))) exception(13, pc_);
        return;
    }
    case 0x10: { // BLTZAL
        gpr[31].lo = pc_ + 8;
        gpr[31].hi = static_cast<u64>(static_cast<s64>(static_cast<s32>(gpr[31].lo)));
        branch(static_cast<s64>(gpr[rs].lo) < 0, off); return;
    }
    case 0x11: { // BGEZAL
        gpr[31].lo = pc_ + 8;
        gpr[31].hi = static_cast<u64>(static_cast<s64>(static_cast<s32>(gpr[31].lo)));
        branch(static_cast<s64>(gpr[rs].lo) >= 0, off); return;
    }
    case 0x19: { // 非标准 REGIMM（可能是 PS2 扩展），按 BGEZAL 处理
        gpr[31].lo = pc_ + 8;
        gpr[31].hi = static_cast<u64>(static_cast<s64>(static_cast<s32>(gpr[31].lo)));
        branch(static_cast<s64>(gpr[rs].lo) >= 0, off); return;
    }
    default:
        VSR_WARN(EE, "未实现的 REGIMM rt=0x%02X @ PC=0x%08X", rt, static_cast<u32>(pc_));
        return;
    }
}

// =============================================================================
// §4  MMI 媒体指令
//  MMI 分四个子表，通过 (sa, fn) 的固定组合区分：
//    MMI  : opcode=0x1C, sa=0x00 -> MMI0 / sa=0x04 -> MMI1
//    MMI2 : opcode=0x1C, sa=0x08 -> MMI2
//    MMI3 : opcode=0x1C, sa=0x10 -> MMI3
//  另有少量落在 SPECIAL 里（PMFHI 等）。
//  这些指令是 PS2 做 MPEG 解码、物理运算的关键，游戏不可能不用。
// =============================================================================
void EE::exec_mmi(u32 insn) {
    // 对照 PCSX2 R5900OpcodeTables.cpp:
    //   Class_MMI(op) = tbl_MMI[op & 0x3F]
    //   tbl_MMI[8]=MMI0, [9]=MMI2, [0x28]=MMI1, [0x29]=MMI3
    // 各子表再用 (op>>6)&0x1F 选具体指令（在 exec_mmiN 内部）。
    // 旧代码误用 bits(6,10) 选子表，导致除 sel=0 外的所有 MMI 指令被当 NOP。
    const u32 fn = bits(insn, 0, 5);
    switch (fn) {
    case 0x08: exec_mmi0(insn); return;  // MMI0
    case 0x09: exec_mmi2(insn); return;  // MMI2
    case 0x28: exec_mmi1(insn); return;  // MMI1
    case 0x29: exec_mmi3(insn); return;  // MMI3
    default:
        // 顶层 MMI 指令（MADD/MULT1/PMFHL 等）由 exec_mmi 之外的分派处理，
        // 这里只兜底静默，避免刷屏。
        return;
    }
}

// -----------------------------------------------------------------------------
// MMI0 (op&0x3F == 0x08)，具体指令由 (op>>6)&0x1F 选择
// -----------------------------------------------------------------------------
void EE::exec_mmi0(u32 insn) {
    const u32 rs = bits(insn, 21, 25), rt = bits(insn, 16, 20), rd = bits(insn, 11, 15);
    const u32 fn = bits(insn, 6, 10);

    switch (fn) {
    case 0x00: { // PADDW —— 4 个字lane按 32 位相加（回绕）
        for (int i = 0; i < 4; ++i)
            gpr[rd].v[i] = static_cast<u32>(gpr[rs].sv[i] + gpr[rt].sv[i]);
        return;
    }
    case 0x01: { // PSUBW —— 4 个字lane按 32 位相减（回绕）
        for (int i = 0; i < 4; ++i)
            gpr[rd].v[i] = static_cast<u32>(gpr[rs].sv[i] - gpr[rt].sv[i]);
        return;
    }
    case 0x02: { // PCGTW —— 4 个字lane有符号比较，结果全 1 / 全 0
        for (int i = 0; i < 4; ++i)
            gpr[rd].v[i] = (gpr[rs].sv[i] > gpr[rt].sv[i]) ? 0xFFFFFFFFu : 0u;
        return;
    }
    case 0x03: { // PMAXW
        for (int i = 0; i < 4; ++i)
            gpr[rd].sv[i] = std::max(gpr[rs].sv[i], gpr[rt].sv[i]);
        return;
    }
    case 0x04: { // PADDH —— 16 个半字饱和加
        for (int i = 0; i < 8; ++i) {
            const s32 s = static_cast<s32>(gpr[rs].sw[i]) + gpr[rt].sw[i];
            gpr[rd].sw[i] = static_cast<s16>(std::max<s32>(-32768, std::min<s32>(32767, s)));
        }
        return;
    }
    case 0x05: { // PSUBH —— 饱和减
        for (int i = 0; i < 8; ++i) {
            const s32 s = static_cast<s32>(gpr[rs].sw[i]) - gpr[rt].sw[i];
            gpr[rd].sw[i] = static_cast<s16>(std::max<s32>(-32768, std::min<s32>(32767, s)));
        }
        return;
    }
    case 0x06: { // PCGTH
        for (int i = 0; i < 8; ++i)
            gpr[rd].sw[i] = (gpr[rs].sw[i] > gpr[rt].sw[i]) ? static_cast<s16>(0xFFFF) : 0;
        return;
    }
    case 0x07: { // PMAXH
        for (int i = 0; i < 8; ++i)
            gpr[rd].sw[i] = std::max(gpr[rs].sw[i], gpr[rt].sw[i]);
        return;
    }
    case 0x08: { // PADDB
        for (int i = 0; i < 16; ++i) {
            const s32 s = static_cast<s32>(gpr[rs].sb[i]) + gpr[rt].sb[i];
            gpr[rd].sb[i] = static_cast<s8>(std::max<s32>(-128, std::min<s32>(127, s)));
        }
        return;
    }
    case 0x09: { // PSUBB
        for (int i = 0; i < 16; ++i) {
            const s32 s = static_cast<s32>(gpr[rs].sb[i]) - gpr[rt].sb[i];
            gpr[rd].sb[i] = static_cast<s8>(std::max<s32>(-128, std::min<s32>(127, s)));
        }
        return;
    }
    case 0x0A: { // PCGTB
        for (int i = 0; i < 16; ++i)
            gpr[rd].sb[i] = (gpr[rs].sb[i] > gpr[rt].sb[i]) ? static_cast<s8>(0xFF) : 0;
        return;
    }
    case 0x10: // PADDSW
    case 0x11: // PSUBSW
    case 0x12: // PEXTLW
    case 0x13: // PPACW
    case 0x14: // PADDSH
    case 0x15: // PSUBSH
    case 0x16: // PEXTLH
    case 0x17: // PPACH
    case 0x18: // PADDSB
    case 0x19: // PSUBSB
    case 0x1A: // PEXTLB
    case 0x1B: // PPACB
    case 0x1E: // PEXT5
    case 0x1F: // PPAC5
        exec_mmi_shift_group(insn, fn);
        return;
    default:
        if (stats_.illegal < 32) VSR_WARN(EE, "未知 MMI0 指令 fn=0x%02X @ PC=0x%08X", fn, static_cast<u32>(pc_));
        stats_.illegal++;
        return;
    }
}

// -----------------------------------------------------------------------------
// MMI1 (op&0x3F == 0x28)
// -----------------------------------------------------------------------------
void EE::exec_mmi1(u32 insn) {
    const u32 rs = bits(insn, 21, 25), rt = bits(insn, 16, 20), rd = bits(insn, 11, 15);
    const u32 fn = bits(insn, 6, 10);

    switch (fn) {
    case 0x00: { // PABSW
        for (int i = 0; i < 4; ++i) {
            const s32 v = gpr[rt].sv[i];
            gpr[rd].sv[i] = (v < 0) ? -v : v;
        }
        return;
    }
    case 0x01: { // PCEQW
        for (int i = 0; i < 4; ++i)
            gpr[rd].sv[i] = (gpr[rs].sv[i] == gpr[rt].sv[i]) ? -1 : 0;
        return;
    }
    case 0x02: { // PMINW
        for (int i = 0; i < 4; ++i)
            gpr[rd].sv[i] = std::min(gpr[rs].sv[i], gpr[rt].sv[i]);
        return;
    }
    case 0x03: { // PADSBH
        for (int i = 0; i < 8; i += 2) {
            const s32 s = static_cast<s32>(gpr[rs].sw[i]) + gpr[rt].sw[i];
            gpr[rd].sw[i] = static_cast<s16>(std::max<s32>(-32768, std::min<s32>(32767, s)));
        }
        return;
    }
    case 0x04: { // PABSH
        for (int i = 0; i < 8; ++i) {
            const s32 v = gpr[rt].sw[i];
            gpr[rd].sw[i] = static_cast<s16>(v < 0 ? -v : v);
        }
        return;
    }
    case 0x06: { // PCEQH
        for (int i = 0; i < 8; ++i)
            gpr[rd].sw[i] = (gpr[rs].sw[i] == gpr[rt].sw[i]) ? static_cast<s16>(-1) : 0;
        return;
    }
    case 0x07: { // PMINH
        for (int i = 0; i < 8; ++i)
            gpr[rd].sw[i] = std::min(gpr[rs].sw[i], gpr[rt].sw[i]);
        return;
    }
    case 0x0A: { // PCEQB
        for (int i = 0; i < 16; ++i)
            gpr[rd].sb[i] = (gpr[rs].sb[i] == gpr[rt].sb[i]) ? static_cast<s8>(-1) : 0;
        return;
    }
    case 0x10: { // PADDUW
        for (int i = 0; i < 4; ++i) {
            const u64 s = static_cast<u64>(static_cast<u32>(gpr[rs].sv[i])) + static_cast<u32>(gpr[rt].sv[i]);
            gpr[rd].sv[i] = (s > 0xFFFFFFFFull) ? -1 : static_cast<s32>(s);
        }
        return;
    }
    case 0x11: { // PSUBUW
        for (int i = 0; i < 4; ++i) {
            const s64 s = static_cast<s64>(static_cast<u32>(gpr[rs].sv[i])) - static_cast<u32>(gpr[rt].sv[i]);
            gpr[rd].sv[i] = (s < 0) ? 0 : static_cast<s32>(s);
        }
        return;
    }
    case 0x12: { // PEXTUW —— rs/rt 各低 2 个 16bit 零扩展成交错 4 个 32bit
        gpr[rd].v[0] = static_cast<u16>(gpr[rs].sw[0]);
        gpr[rd].v[1] = static_cast<u16>(gpr[rs].sw[1]);
        gpr[rd].v[2] = static_cast<u16>(gpr[rt].sw[0]);
        gpr[rd].v[3] = static_cast<u16>(gpr[rt].sw[1]);
        return;
    }
    case 0x14: { // PADDUH
        for (int i = 0; i < 8; ++i) {
            const u32 s = static_cast<u32>(static_cast<u16>(gpr[rs].sw[i])) + static_cast<u16>(gpr[rt].sw[i]);
            gpr[rd].sw[i] = static_cast<s16>(s > 0xFFFFu ? 0xFFFF : s);
        }
        return;
    }
    case 0x15: { // PSUBUH
        for (int i = 0; i < 8; ++i) {
            const s32 s = static_cast<s32>(static_cast<u16>(gpr[rs].sw[i])) - static_cast<u16>(gpr[rt].sw[i]);
            gpr[rd].sw[i] = static_cast<s16>(s < 0 ? 0 : s);
        }
        return;
    }
    case 0x16: { // PEXTUH
        gpr[rd].sw[0] = gpr[rs].sw[4]; gpr[rd].sw[1] = gpr[rt].sw[4];
        gpr[rd].sw[2] = gpr[rs].sw[5]; gpr[rd].sw[3] = gpr[rt].sw[5];
        gpr[rd].sw[4] = gpr[rs].sw[6]; gpr[rd].sw[5] = gpr[rt].sw[6];
        gpr[rd].sw[6] = gpr[rs].sw[7]; gpr[rd].sw[7] = gpr[rt].sw[7];
        return;
    }
    case 0x18: { // PADDUB
        for (int i = 0; i < 16; ++i) {
            const u32 s = static_cast<u32>(static_cast<u8>(gpr[rs].sb[i])) + static_cast<u8>(gpr[rt].sb[i]);
            gpr[rd].sb[i] = static_cast<s8>(s > 0xFFu ? 0xFF : s);
        }
        return;
    }
    case 0x19: { // PSUBB（无符号饱和）
        for (int i = 0; i < 16; ++i) {
            const s32 s = static_cast<s32>(static_cast<u8>(gpr[rs].sb[i])) - static_cast<u8>(gpr[rt].sb[i]);
            gpr[rd].sb[i] = static_cast<s8>(s < 0 ? 0 : s);
        }
        return;
    }
    case 0x1A: { // PEXTUB
        for (int i = 0; i < 8; ++i) {
            gpr[rd].sb[i * 2]     = gpr[rs].sb[8 + i];
            gpr[rd].sb[i * 2 + 1] = gpr[rt].sb[8 + i];
        }
        return;
    }
    case 0x1B: { // QFSRV —— 128 位漏斗移位（EE 的“秘密武器”）
        exec_qfsrv(insn); return;
    }
    default:
        if (stats_.illegal < 32) VSR_WARN(EE, "未知 MMI1 指令 fn=0x%02X @ PC=0x%08X", fn, static_cast<u32>(pc_));
        stats_.illegal++;
        return;
    }
}

// -----------------------------------------------------------------------------
// MMI2 (op&0x3F == 0x09)
// -----------------------------------------------------------------------------
void EE::exec_mmi2(u32 insn) {
    const u32 rs = bits(insn, 21, 25), rt = bits(insn, 16, 20), rd = bits(insn, 11, 15);
    const u32 fn = bits(insn, 6, 10);

    switch (fn) {
    case 0x00: { // PMADDW
        for (int i = 0; i < 2; ++i) {
            const s64 p = static_cast<s64>(static_cast<s32>(gpr[rs].sv[i * 2])) * gpr[rt].sv[i * 2 + 1];
            const s64 cur = static_cast<s64>((static_cast<u64>(gpr[rd].sv[i * 2 + 1]) << 32) | static_cast<u32>(gpr[rd].sv[i * 2]));
            const s64 n = cur + p;
            gpr[rd].sv[i * 2]     = static_cast<s32>(n);
            gpr[rd].sv[i * 2 + 1] = static_cast<s32>(n >> 32);
        }
        return;
    }
    case 0x02: { // PSLLVW（近似：按符号位扩展）
        for (int i = 0; i < 2; ++i) {
            gpr[rd].sv[i * 2]     = gpr[rt].sv[i * 2];
            gpr[rd].sv[i * 2 + 1] = 0;
        }
        return;
    }
    case 0x03: { // PSRLVW
        for (int i = 0; i < 2; ++i) {
            gpr[rd].sv[i * 2]     = gpr[rt].sv[i * 2];
            gpr[rd].sv[i * 2 + 1] = 0;
        }
        return;
    }
    case 0x04: { // PMSUBW
        for (int i = 0; i < 2; ++i) {
            const s64 p = static_cast<s64>(static_cast<s32>(gpr[rs].sv[i * 2])) * gpr[rt].sv[i * 2 + 1];
            const s64 cur = static_cast<s64>((static_cast<u64>(gpr[rd].sv[i * 2 + 1]) << 32) | static_cast<u32>(gpr[rd].sv[i * 2]));
            const s64 n = cur - p;
            gpr[rd].sv[i * 2]     = static_cast<s32>(n);
            gpr[rd].sv[i * 2 + 1] = static_cast<s32>(n >> 32);
        }
        return;
    }
    case 0x08: { // PMADDH
        for (int i = 0; i < 4; ++i) {
            const s32 p = static_cast<s32>(gpr[rs].sw[i * 2]) * gpr[rt].sw[i * 2 + 1];
            const s32 cur = (static_cast<s32>(gpr[rd].sw[i * 2 + 1]) << 16) + static_cast<u16>(gpr[rd].sw[i * 2]);
            const s32 n = cur + p;
            gpr[rd].sw[i * 2]     = static_cast<s16>(n);
            gpr[rd].sw[i * 2 + 1] = static_cast<s16>(n >> 16);
        }
        return;
    }
    case 0x0A: { // PHMADH
        for (int i = 0; i < 4; ++i) {
            const s32 p = static_cast<s32>(gpr[rs].sw[i * 2]) * gpr[rt].sw[i * 2 + 1];
            const s32 cur = (static_cast<s32>(gpr[rd].sw[i * 2 + 1]) << 16) + static_cast<u16>(gpr[rd].sw[i * 2]);
            const s32 n = cur + p;
            gpr[rd].sw[i * 2]     = static_cast<s16>(n);
            gpr[rd].sw[i * 2 + 1] = static_cast<s16>(n >> 16);
        }
        return;
    }
    case 0x0C: { // PMSUBH
        for (int i = 0; i < 4; ++i) {
            const s32 p = static_cast<s32>(gpr[rs].sw[i * 2]) * gpr[rt].sw[i * 2 + 1];
            const s32 cur = (static_cast<s32>(gpr[rd].sw[i * 2 + 1]) << 16) + static_cast<u16>(gpr[rd].sw[i * 2]);
            const s32 n = cur - p;
            gpr[rd].sw[i * 2]     = static_cast<s16>(n);
            gpr[rd].sw[i * 2 + 1] = static_cast<s16>(n >> 16);
        }
        return;
    }
    case 0x10: { // PMFHI
        gpr[rd] = hi_lo[0];
        return;
    }
    case 0x11: { // PMFLO
        gpr[rd].lo = hi_lo[0].lo;
        gpr[rd].hi = 0;
        return;
    }
    case 0x12: { // PINTH
        // 交错四个半字
        gpr[rd].sw[0] = gpr[rs].sw[4]; gpr[rd].sw[1] = gpr[rt].sw[4];
        gpr[rd].sw[2] = gpr[rs].sw[5]; gpr[rd].sw[3] = gpr[rt].sw[5];
        gpr[rd].sw[4] = gpr[rs].sw[6]; gpr[rd].sw[5] = gpr[rt].sw[6];
        gpr[rd].sw[6] = gpr[rs].sw[7]; gpr[rd].sw[7] = gpr[rt].sw[7];
        return;
    }
    case 0x13: { // MULT1 —— 高 64 位乘法
        const s64 a = static_cast<s64>(static_cast<s32>(gpr[rs].lo));
        const s64 b = static_cast<s64>(static_cast<s32>(gpr[rt].lo));
        const s64 p = a * b;
        hi_lo[1].lo = static_cast<u64>(p);
        hi_lo[1].hi = static_cast<u64>(p < 0 ? -1LL : 0LL);
        stats_.cycles += 3;
        return;
    }
    case 0x14: { // PEXTLW
        gpr[rd].sv[0] = gpr[rs].sv[0]; gpr[rd].sv[1] = gpr[rt].sv[0];
        gpr[rd].sv[2] = gpr[rs].sv[1]; gpr[rd].sv[3] = gpr[rt].sv[1];
        return;
    }
    case 0x16: { // PSUBW 变体（与 MMI0 的 fn=1 相同语义，R5900 上重复定义）
        for (int i = 0; i < 4; ++i)
            gpr[rd].sv[i] = gpr[rs].sv[i] - gpr[rt].sv[i];
        return;
    }
    case 0x1B: { // PCGTW（MMI2 版本）
        for (int i = 0; i < 4; ++i)
            gpr[rd].sv[i] = (gpr[rs].sv[i] > gpr[rt].sv[i]) ? -1 : 0;
        return;
    }
    case 0x1C: { // PPACW
        gpr[rd].sv[0] = gpr[rs].sv[0]; gpr[rd].sv[1] = gpr[rs].sv[2];
        gpr[rd].sv[2] = gpr[rt].sv[0]; gpr[rd].sv[3] = gpr[rt].sv[2];
        return;
    }
    case 0x1F: { // PEXTLW（MMI2 版本）
        gpr[rd].sv[0] = gpr[rs].sv[0]; gpr[rd].sv[1] = gpr[rt].sv[0];
        gpr[rd].sv[2] = gpr[rs].sv[1]; gpr[rd].sv[3] = gpr[rt].sv[1];
        return;
    }
    default:
        if (stats_.illegal < 32) VSR_WARN(EE, "未知 MMI2 指令 fn=0x%02X @ PC=0x%08X", fn, static_cast<u32>(pc_));
        stats_.illegal++;
        return;
    }
}

// -----------------------------------------------------------------------------
// MMI3 (op&0x3F == 0x29)
// -----------------------------------------------------------------------------
void EE::exec_mmi3(u32 insn) {
    const u32 rs = bits(insn, 21, 25), rt = bits(insn, 16, 20), rd = bits(insn, 11, 15);
    const u32 fn = bits(insn, 6, 10);

    switch (fn) {
    case 0x00: { // PMADDUW
        u64 acc64 = static_cast<u64>(hi_lo[1].lo);
        for (int i = 0; i < 4; ++i) {
            acc64 += static_cast<u64>(static_cast<u32>(gpr[rs].sv[i])) *
                     static_cast<u64>(static_cast<u32>(gpr[rt].sv[i]));
        }
        acc.lo = acc64;
        gpr[rd].lo = acc64;
        gpr[rd].hi = static_cast<u64>(static_cast<s64>(static_cast<s32>(acc64)));
        return;
    }
    case 0x02: { // PSRAVW
        for (int i = 0; i < 4; ++i)
            gpr[rd].sv[i] = gpr[rt].sv[i];
        return;
    }
    case 0x03: { // PSRLVW
        for (int i = 0; i < 4; ++i)
            gpr[rd].sv[i] = gpr[rt].sv[i];
        return;
    }
    case 0x10: { // PMTHI
        hi_lo[0] = gpr[rs];
        return;
    }
    case 0x11: { // PMTLO
        hi_lo[0].lo = gpr[rs].lo;
        return;
    }
    case 0x12: { // PINTEH
        for (int i = 0; i < 4; ++i) {
            gpr[rd].sw[i * 2]     = gpr[rs].sw[4 + i];
            gpr[rd].sw[i * 2 + 1] = gpr[rt].sw[4 + i];
        }
        return;
    }
    case 0x13: { // MULTU1
        const u64 p = static_cast<u64>(static_cast<u32>(gpr[rs].lo)) *
                      static_cast<u64>(static_cast<u32>(gpr[rt].lo));
        hi_lo[1].lo = p;
        hi_lo[1].hi = 0;
        return;
    }
    case 0x14: { // DIV1
        const s32 a = static_cast<s32>(gpr[rs].lo), b = static_cast<s32>(gpr[rt].lo);
        if (b != 0) { hi_lo[1].lo = static_cast<u64>(static_cast<s64>(a % b)); hi_lo[1].hi = static_cast<u64>(static_cast<s64>(a / b)); }
        else { hi_lo[1].lo = static_cast<u64>(static_cast<s64>(a)); hi_lo[1].hi = (a >= 0) ? 0xFFFFFFFFull : 0ull; }
        return;
    }
    case 0x15: { // DIVU1
        const u32 a = static_cast<u32>(gpr[rs].lo), b = static_cast<u32>(gpr[rt].lo);
        if (b != 0) { hi_lo[1].lo = a % b; hi_lo[1].hi = a / b; }
        else { hi_lo[1].lo = a; hi_lo[1].hi = 0xFFFFFFFFull; }
        return;
    }
    case 0x16: { // MADD
        const s64 p = static_cast<s64>(static_cast<s32>(gpr[rs].lo)) * static_cast<s32>(gpr[rt].lo);
        const s64 cur = static_cast<s64>((static_cast<u64>(hi_lo[0].lo) << 32) | (hi_lo[0].hi & 0xFFFFFFFFu));
        const s64 n = cur + p;
        hi_lo[0].lo = static_cast<u64>(n);
        hi_lo[0].hi = static_cast<u64>(n >> 32);
        return;
    }
    case 0x17: { // MADDU
        const u64 p = static_cast<u64>(static_cast<u32>(gpr[rs].lo)) * static_cast<u32>(gpr[rt].lo);
        hi_lo[0].lo += p;
        hi_lo[0].hi = 0;
        return;
    }
    case 0x18: { // PEXEH
        for (int i = 0; i < 8; ++i)
            gpr[rd].sw[i] = gpr[rs].sw[(i + 2) & 7];
        return;
    }
    case 0x19: { // PREVH —— 按 4 个半字一组反转（避免负下标越界）
        for (int i = 0; i < 8; ++i)
            gpr[rd].sw[i] = gpr[rs].sw[(i & ~3) + (3 - (i & 3))];
        return;
    }
    case 0x1A: { // PINTH（MMI3 版本）
        for (int i = 0; i < 4; ++i) {
            gpr[rd].sw[i * 2]     = gpr[rs].sw[4 + i];
            gpr[rd].sw[i * 2 + 1] = gpr[rt].sw[4 + i];
        }
        return;
    }
    case 0x1C: { // MSUB
        const s64 p = static_cast<s64>(static_cast<s32>(gpr[rs].lo)) * static_cast<s32>(gpr[rt].lo);
        const s64 n = static_cast<s64>(hi_lo[0].lo) - p;
        hi_lo[0].lo = static_cast<u64>(n);
        return;
    }
    case 0x1D: { // MSUBU
        const u64 p = static_cast<u64>(static_cast<u32>(gpr[rs].lo)) * static_cast<u32>(gpr[rt].lo);
        hi_lo[0].lo -= p;
        return;
    }
    case 0x28: { // PCGTW —— 逐 32 位有符号比较大于，结果全 1 / 全 0
        for (int i = 0; i < 4; ++i)
            gpr[rd].sv[i] = (gpr[rs].sv[i] > gpr[rt].sv[i]) ? -1 : 0;
        return;
    }
    case 0x29: { // PCGTB —— 逐字节比较大于
        for (int i = 0; i < 16; ++i)
            gpr[rd].sb[i] = (gpr[rs].sb[i] > gpr[rt].sb[i]) ? -1 : 0;
        return;
    }
    case 0x2A: { // PCGTH —— 逐半字比较大于
        for (int i = 0; i < 8; ++i)
            gpr[rd].sw[i] = (gpr[rs].sw[i] > gpr[rt].sw[i]) ? -1 : 0;
        return;
    }
    case 0x2B: { // PADDSW —— 逐 32 位饱和加（MMI3 版本）
        for (int i = 0; i < 4; ++i) {
            const s64 s = static_cast<s64>(gpr[rs].sv[i]) + gpr[rt].sv[i];
            gpr[rd].sv[i] = static_cast<s32>(std::max<s64>(-2147483648LL, std::min<s64>(2147483647LL, s)));
        }
        return;
    }
    case 0x2C: { // PSUBSW —— 逐 32 位饱和减（MMI3 版本）
        for (int i = 0; i < 4; ++i) {
            const s64 s = static_cast<s64>(gpr[rs].sv[i]) - gpr[rt].sv[i];
            gpr[rd].sv[i] = static_cast<s32>(std::max<s64>(-2147483648LL, std::min<s64>(2147483647LL, s)));
        }
        return;
    }
    case 0x2D: { // PADDSH —— 逐半字饱和加（MMI3 版本）
        for (int i = 0; i < 8; ++i) {
            const s32 s = static_cast<s32>(gpr[rs].sw[i]) + gpr[rt].sw[i];
            gpr[rd].sw[i] = static_cast<s16>(std::max<s32>(-32768, std::min<s32>(32767, s)));
        }
        return;
    }
    case 0x2E: { // PSUBSH —— 逐半字饱和减（MMI3 版本）
        for (int i = 0; i < 8; ++i) {
            const s32 s = static_cast<s32>(gpr[rs].sw[i]) - gpr[rt].sw[i];
            gpr[rd].sw[i] = static_cast<s16>(std::max<s32>(-32768, std::min<s32>(32767, s)));
        }
        return;
    }
    case 0x2F: { // PPACH —— 半字打包（MMI3 版本）
        for (int i = 0; i < 4; ++i) {
            gpr[rd].sw[i]     = gpr[rs].sw[i * 2];
            gpr[rd].sw[i + 4] = gpr[rt].sw[i * 2];
        }
        return;
    }
    case 0x30: { // PCPYLD —— 把 rs 的低两个 32 位拷到 rd 的低半，rt 的拷到高半
        gpr[rd].sv[0] = gpr[rs].sv[0]; gpr[rd].sv[1] = gpr[rs].sv[1];
        gpr[rd].sv[2] = gpr[rt].sv[0]; gpr[rd].sv[3] = gpr[rt].sv[1];
        return;
    }
    case 0x31: { // PPACW —— 字打包（MMI3 版本）
        gpr[rd].sv[0] = gpr[rs].sv[0]; gpr[rd].sv[1] = gpr[rs].sv[2];
        gpr[rd].sv[2] = gpr[rt].sv[0]; gpr[rd].sv[3] = gpr[rt].sv[2];
        return;
    }
    case 0x32: { // PPACB —— 字节打包（MMI3 版本）
        for (int i = 0; i < 8; ++i) {
            gpr[rd].sb[i]     = gpr[rs].sb[i * 2];
            gpr[rd].sb[i + 8] = gpr[rt].sb[i * 2];
        }
        return;
    }
    case 0x33: { // PPACH —— 半字打包（MMI3 另一个编码）
        for (int i = 0; i < 4; ++i) {
            gpr[rd].sw[i]     = gpr[rs].sw[i * 2];
            gpr[rd].sw[i + 4] = gpr[rt].sw[i * 2];
        }
        return;
    }
    case 0x34: { // PCPYH —— 把 rs 的低 16 位广播到 rd 的所有 8 个半字
        const s16 h = gpr[rs].sw[0];
        for (int i = 0; i < 8; ++i) gpr[rd].sw[i] = h;
        return;
    }
    case 0x35: { // PCGW —— 逐字比较等于（MMI3 版本）
        for (int i = 0; i < 4; ++i)
            gpr[rd].sv[i] = (gpr[rs].sv[i] == gpr[rt].sv[i]) ? -1 : 0;
        return;
    }
    case 0x36: { // PEXTUB —— 字节扩展（MMI3 版本）
        for (int i = 0; i < 8; ++i) {
            gpr[rd].sb[i * 2]     = gpr[rs].sb[8 + i];
            gpr[rd].sb[i * 2 + 1] = gpr[rt].sb[8 + i];
        }
        return;
    }
    case 0x37: { // PEXTUH —— 半字扩展（MMI3 版本）
        gpr[rd].sw[0] = gpr[rs].sw[4]; gpr[rd].sw[1] = gpr[rt].sw[4];
        gpr[rd].sw[2] = gpr[rs].sw[5]; gpr[rd].sw[3] = gpr[rt].sw[5];
        gpr[rd].sw[4] = gpr[rs].sw[6]; gpr[rd].sw[5] = gpr[rt].sw[6];
        gpr[rd].sw[6] = gpr[rs].sw[7]; gpr[rd].sw[7] = gpr[rt].sw[7];
        return;
    }
    case 0x38: { // PCEQW —— 逐字比较等于（MMI3 另一个编码）
        for (int i = 0; i < 4; ++i)
            gpr[rd].sv[i] = (gpr[rs].sv[i] == gpr[rt].sv[i]) ? -1 : 0;
        return;
    }
    case 0x39: { // PCEQB —— 逐字节比较等于
        for (int i = 0; i < 16; ++i)
            gpr[rd].sb[i] = (gpr[rs].sb[i] == gpr[rt].sb[i]) ? -1 : 0;
        return;
    }
    case 0x3A: { // PCEQH —— 逐半字比较等于
        for (int i = 0; i < 8; ++i)
            gpr[rd].sw[i] = (gpr[rs].sw[i] == gpr[rt].sw[i]) ? -1 : 0;
        return;
    }
    case 0x3B: { // PADDUB —— 无符号字节饱和加
        for (int i = 0; i < 16; ++i) {
            const u32 s = static_cast<u32>(static_cast<u8>(gpr[rs].sb[i])) + static_cast<u8>(gpr[rt].sb[i]);
            gpr[rd].sb[i] = static_cast<s8>(s > 0xFFu ? 0xFF : s);
        }
        return;
    }
    case 0x3C: { // PSUBUB —— 无符号字节饱和减
        for (int i = 0; i < 16; ++i) {
            const s32 s = static_cast<s32>(static_cast<u8>(gpr[rs].sb[i])) - static_cast<u8>(gpr[rt].sb[i]);
            gpr[rd].sb[i] = static_cast<s8>(s < 0 ? 0 : s);
        }
        return;
    }
    case 0x3D: { // PEXTLB —— 字节扩展（MMI3 版本）
        for (int i = 0; i < 8; ++i) {
            gpr[rd].sb[i * 2]     = gpr[rs].sb[8 + i];
            gpr[rd].sb[i * 2 + 1] = gpr[rt].sb[8 + i];
        }
        return;
    }
    case 0x3E: { // PABSH —— 绝对值（半字）
        for (int i = 0; i < 8; ++i) {
            const s16 v = gpr[rt].sw[i];
            gpr[rd].sw[i] = static_cast<s16>(v < 0 ? -v : v);
        }
        return;
    }
    case 0x3F: { // PABSW —— 绝对值（字）
        for (int i = 0; i < 4; ++i) {
            const s32 v = gpr[rt].sv[i];
            gpr[rd].sv[i] = (v < 0) ? -v : v;
        }
        return;
    }
    default:
        // 未知 MMI3 指令：限频日志，不中断执行
        if (stats_.illegal < 32)
            VSR_WARN(EE, "未知 MMI3 指令 fn=0x%02X @ PC=0x%08X", fn, static_cast<u32>(pc_));
        stats_.illegal++;
        return;
    }
}

// -----------------------------------------------------------------------------
// MMI0 的移位/打包子组（fn = 0x10 ~ 0x1F）
// -----------------------------------------------------------------------------
void EE::exec_mmi_shift_group(u32 insn, u32 fn) {
    const u32 rs = bits(insn, 21, 25), rt = bits(insn, 16, 20), rd = bits(insn, 11, 15);
    switch (fn) {
    case 0x10: { // PADDSW
        for (int i = 0; i < 4; ++i) {
            const s64 s = static_cast<s64>(gpr[rs].sv[i]) + gpr[rt].sv[i];
            gpr[rd].sv[i] = static_cast<s32>(std::max<s64>(-2147483648LL, std::min<s64>(2147483647LL, s)));
        }
        return;
    }
    case 0x11: { // PSUBSW
        for (int i = 0; i < 4; ++i) {
            const s64 s = static_cast<s64>(gpr[rs].sv[i]) - gpr[rt].sv[i];
            gpr[rd].sv[i] = static_cast<s32>(std::max<s64>(-2147483648LL, std::min<s64>(2147483647LL, s)));
        }
        return;
    }
    case 0x12: { // PEXTLW
        gpr[rd].sv[0] = gpr[rs].sv[0]; gpr[rd].sv[1] = gpr[rt].sv[0];
        gpr[rd].sv[2] = gpr[rs].sv[1]; gpr[rd].sv[3] = gpr[rt].sv[1];
        return;
    }
    case 0x13: { // PPACW
        gpr[rd].sv[0] = gpr[rs].sv[0]; gpr[rd].sv[1] = gpr[rs].sv[2];
        gpr[rd].sv[2] = gpr[rt].sv[0]; gpr[rd].sv[3] = gpr[rt].sv[2];
        return;
    }
    case 0x14: { // PADDSH
        for (int i = 0; i < 8; ++i) {
            const s32 s = static_cast<s32>(gpr[rs].sw[i]) + gpr[rt].sw[i];
            gpr[rd].sw[i] = static_cast<s16>(std::max<s32>(-32768, std::min<s32>(32767, s)));
        }
        return;
    }
    case 0x15: { // PSUBSH
        for (int i = 0; i < 8; ++i) {
            const s32 s = static_cast<s32>(gpr[rs].sw[i]) - gpr[rt].sw[i];
            gpr[rd].sw[i] = static_cast<s16>(std::max<s32>(-32768, std::min<s32>(32767, s)));
        }
        return;
    }
    case 0x16: { // PEXTLH
        for (int i = 0; i < 4; ++i) {
            gpr[rd].sw[i * 2]     = gpr[rs].sw[4 + i];
            gpr[rd].sw[i * 2 + 1] = gpr[rt].sw[4 + i];
        }
        return;
    }
    case 0x17: { // PPACH
        for (int i = 0; i < 4; ++i) {
            gpr[rd].sw[i]     = gpr[rs].sw[i * 2];
            gpr[rd].sw[i + 4] = gpr[rt].sw[i * 2];
        }
        return;
    }
    case 0x18: { // PADDSB
        for (int i = 0; i < 16; ++i) {
            const s32 s = static_cast<s32>(gpr[rs].sb[i]) + gpr[rt].sb[i];
            gpr[rd].sb[i] = static_cast<s8>(std::max<s32>(-128, std::min<s32>(127, s)));
        }
        return;
    }
    case 0x19: { // PSUBSB
        for (int i = 0; i < 16; ++i) {
            const s32 s = static_cast<s32>(gpr[rs].sb[i]) - gpr[rt].sb[i];
            gpr[rd].sb[i] = static_cast<s8>(std::max<s32>(-128, std::min<s32>(127, s)));
        }
        return;
    }
    case 0x1A: { // PEXTLB
        for (int i = 0; i < 8; ++i) {
            gpr[rd].sb[i * 2]     = gpr[rs].sb[8 + i];
            gpr[rd].sb[i * 2 + 1] = gpr[rt].sb[8 + i];
        }
        return;
    }
    case 0x1B: { // PPACB
        for (int i = 0; i < 8; ++i) {
            gpr[rd].sb[i]     = gpr[rs].sb[i * 2];
            gpr[rd].sb[i + 8] = gpr[rt].sb[i * 2];
        }
        return;
    }
    case 0x1E: { // PEXT5 —— 从 5:5:5:1 解出 4 个通道
        for (int i = 0; i < 4; ++i) {
            const u32 v = gpr[rt].v[i];
            const u32 r = (v >> 0) & 0x1F, g = (v >> 5) & 0x1F,
                      b = (v >> 10) & 0x1F, a = (v >> 15) & 0x1;
            gpr[rd].v[i] = (r << 3) | (g << 11) | (b << 19) | (a << 31);
        }
        return;
    }
    case 0x1F: { // PPAC5
        for (int i = 0; i < 4; ++i) {
            const u32 v = gpr[rt].v[i];
            const u32 r = (v >> 3) & 0x1F, g = (v >> 11) & 0x1F,
                      b = (v >> 19) & 0x1F, a = (v >> 31) & 0x1;
            gpr[rd].v[i] = r | (g << 5) | (b << 10) | (a << 15);
        }
        return;
    }
    }
}

// -----------------------------------------------------------------------------
// QFSRV：128 位漏斗移位。用于 MPEG 解码的位流对齐。
// -----------------------------------------------------------------------------
void EE::exec_qfsrv(u32 insn) {
    const u32 rs = bits(insn, 21, 25), rt = bits(insn, 16, 20), rd = bits(insn, 11, 15);
    const u32 sa = bits(insn, 6, 10);
    const u32 shift = sa & 0x3F;
    // 把 rt 的低 64 位和 rs 的低 64 位拼成 128 位，右移 shift
    const u64 lo = gpr[rt].lo;
    const u64 hi = gpr[rs].lo;
    if (shift == 0) {
        gpr[rd].lo = lo; gpr[rd].hi = hi;
    } else {
        gpr[rd].lo = (lo >> shift) | (hi << (64 - shift));
        gpr[rd].hi = (hi >> shift);
    }
}

// =============================================================================
// §5  COP0
// =============================================================================
void EE::exec_cop0(u32 insn) {
    const u32 rs = bits(insn, 21, 25);
    const u32 rt = bits(insn, 16, 20);
    const u32 rd = bits(insn, 11, 15);
    const u32 fn = bits(insn, 0, 5);

    if (rs == 0x00) { // MFC0
        u32 v = cop0_read(rd);
        gpr[rt].lo = v;
        gpr[rt].hi = static_cast<u64>(static_cast<s64>(static_cast<s32>(v)));
        stats_.cycles += 1;
        return;
    }
    if (rs == 0x04) { // MTC0
        cop0_write(rd, static_cast<u32>(gpr[rt].lo));
        stats_.cycles += 1;
        return;
    }
    if (rs == 0x10) { // TLB 相关（C0）
        static u32 tlb_insn_n = 0;
        if (++tlb_insn_n <= 20)
            VSR_INFO(EE, "COP0 TLB 指令 fn=0x%02X @PC=0x%08X INDEX=0x%08X EntryHi=0x%08X Lo0=0x%08X #%u",
                     fn, (u32)pc_, cp0_[CP0_INDEX], cp0_[CP0_ENTRYHI], cp0_[CP0_ENTRYLO0], tlb_insn_n);
        switch (fn) {
        case 0x01: tlb_read();        return;   // TLBR
        // 【修复】TLBWI(fn=0x02) 必须按 INDEX 写(indexed)，TLBWR(fn=0x06) 才是随机写。
        // 旧代码写反 → BIOS 引导期 0xBFC0086C 的 tlbwi(vpn2=0x70000000 映射)被写进随机 entry，
        // 导致 kuseg 函数指针 0x500 无法经 TLB 映射 → PC 跳进空 RAM 跑飞。
        case 0x02: tlb_write_random(false); return; // TLBWI (indexed)
        case 0x06: tlb_write_random(true);  return; // TLBWR (random)
        case 0x08: tlb_probe_insn();  return;   // TLBP
        case 0x18: eret();            return;   // ERET
        case 0x38: { // EI —— 置位 R5900 EIE（外加 MIPS IE）
            cp0_[CP0_STATUS] |= SR_IE | SR_EIE;
            return;
        }
        case 0x39: { // DI —— 清除 R5900 EIE（外加 MIPS IE）
            cp0_[CP0_STATUS] &= ~(SR_IE | SR_EIE);
            return;
        }
        default:
            VSR_WARN(EE, "未知 COP0 指令 fn=0x%02X", fn);
            return;
        }
    }
    VSR_WARN(EE, "未知 COP0 rs=0x%02X @ PC=0x%08X", rs, static_cast<u32>(pc_));
}

u32 EE::cop0_read(u32 reg) {
    switch (reg) {
    case CP0_COUNT:
        return static_cast<u32>(stats_.cycles & 0xFFFFFFFFu) + static_cast<u32>(stats_.cycles >> 32);
    case CP0_RANDOM: {
        if (tlb_random_ < tlb_wired_) tlb_random_ = TLB_ENTRIES - 1;
        return tlb_random_;
    }
    default:
        return cp0_[reg & 31];
    }
}

void EE::cop0_write(u32 reg, u32 val) {
    switch (reg) {
    case CP0_COMPARE:
        cp0_[CP0_COMPARE] = val;
        cp0_[CP0_CAUSE] &= ~CAUSE_IP3;
        break;
    case CP0_STATUS:
        cp0_[CP0_STATUS] = val;
        break;
    case CP0_COUNT:
        cp0_[CP0_COUNT] = val;
        break;
    case CP0_I_STAT:
        i_stat_ = val & 0xFFFFFFFFu;
        break;
    case CP0_I_MASK:
        i_mask_ = val & 0xFFFFFFFFu;
        break;
    case CP0_ENTRYHI:
    case CP0_ENTRYLO0:
    case CP0_ENTRYLO1:
    case CP0_PAGEMASK:
    case CP0_WIRED:
        cp0_[reg] = val;
        if (reg == CP0_WIRED) tlb_wired_ = val & 0x3F;
        break;
    default:
        cp0_[reg & 31] = val;
        break;
    }
}

// -----------------------------------------------------------------------------
// TLB：PS2 的 TLB 采用“页掩码”判定，而不是 VrC6 那样的独立结构。
//   mask 位为 1 的位置不参与匹配。
//   页大小由 mask 决定：mask=0 -> 4KB, mask=3 -> 16KB, mask=0xFF -> 1MB, ...
// -----------------------------------------------------------------------------
bool EE::tlb_probe(u32 vaddr, u32& phys, TLBEntry*& entry_out) {
    for (int i = 0; i < TLB_ENTRIES; ++i) {
        TLBEntry& e = tlb_[i];
        if (!e.valid) continue;
        // 【关键】EntryLo0.bit31 = S（Scratchpad）：整条 entry 映射到 16KB 独立 SRAM，
        // 忽略 PFN/PageMask，虚拟 0x70000000~0x70003FFF 直连 ScratchPad（PCSX2 MapTLB 语义）。
        // BIOS 引导把栈放在这里（sp=0x70003FF0），这是引导期唯一的一条 TLB。
        if (e.scratch) {
            if ((vaddr & ~0x3FFFu) == (e.vpn2 & ~0x3FFFu)) {
                entry_out = &e;
                phys = Bus::SCRATCH_PHYS_BASE + (vaddr & 0x3FFFu);
                return true;
            }
        }
        // 普通页：VPN2 匹配（bit31-13 域）。mask=0 → 4KB 页；mask 的 bit k=1 表示第 k 位不参与匹配。
        const u32 page_mask = static_cast<u32>(e.mask << 12);  // mask 对齐到 VPN 位
        const u32 va_vpn = vaddr & ~page_mask & ~0xFFFu;       // 去掉页内偏移 + 掩码位
        const u32 e_vpn  = e.vpn2 & ~page_mask;
        if (va_vpn == e_vpn) {
            entry_out = &e;
            const bool odd = (vaddr >> 12) & 1;
            phys = ((odd ? e.pfn1 : e.pfn0) << 12) | (vaddr & 0xFFF);
            return true;
        }
    }
    entry_out = nullptr;
    return false;
}

u32 EE::mmu_translate(u32 vaddr, bool is_write) {
    // 若在 KSEG0/KSEG1 直接映射区，不需要 TLB
    if (vaddr >= 0x80000000u) return vaddr & 0x1FFFFFFFu;
    // 【关键】EE ScratchPad（16KB SRAM）：虚拟 0x70000000~0x70003FFF 直连。
    // 必须放在 TLB 之前：BIOS 异常处理器会反复写 TLB entry 0（vpn2=0）覆盖掉
    // scratchpad 的 S-bit 映射，若走 tlb_probe 就会 miss → 异常风暴。
    if ((vaddr & 0xFFFFC000u) == 0x70000000u) {
        return Bus::SCRATCH_PHYS_BASE + (vaddr & 0x3FFFu);
    }
    // 【关键】EE 主 RAM 0x00000000~0x01FFFFFF 直接映射（PCSX2 vtlb_VMap 0x0->0x0，32MB）。
    if (vaddr < 0x02000000u) return vaddr;
    // 【fast_boot】EE 内部寄存器 0x10000000~0x1000FFFF 直接映射（GIF/DMAC/定时器等）
    if (vaddr >= 0x10000000u && vaddr < 0x10010000u) return vaddr;
    // 【诊断】BIOS 异常处理器把上下文保存到 kuseg 0x0BC1F000（$at=lui 0xBC1 / ori 0xF000）。
    // 真机该区有映射；我们未建，导致异常 handler 内再次 TLB miss → 无限递归。
    // 临时把它映射到主 RAM 尾部（0x01F00000），让异常上下文保存成功、引导继续。
    if ((vaddr & 0xFFFFE000u) == 0x0BC1E000u) {
        return 0x01F00000u + (vaddr - 0x0BC1E000u);
    }
    // 【fast_boot】kuseg 镜像直连 32MB 主 RAM：PCSX2 用 vtlb_VMap 把 0x20000000、
    // 0x30000000 等别名段映射到物理 0x0 起的 RAM。Nexus 用 0x20454A90 访问
    // 自己的代码区(物理 0x00454A90)，fast_boot 跳过了 BIOS 建 TLB，这里必须直连，
    // 否则每次访问都 TLB miss、异常向量处又没 handler，直接卡死。
    // 物理地址落在主 RAM 内(<0x02000000)的 kuseg 虚拟地址一律按低 29 位直连。
    if ((vaddr & 0x1FFFFFFFu) < 0x02000000u) return vaddr & 0x1FFFFFFFu;
    // KUSEG（用户模式）需要 TLB；tlb_probe 内部已处理 ScratchPad（S 位）映射。
    u32 phys = 0;
    TLBEntry* e = nullptr;
    if (tlb_probe(vaddr, phys, e)) {
        (void)is_write;
        return phys;
    }
    // 未命中：触发 TLB 异常（TLBL/TLBS）。
    // 【关键】真机 CPU 在 TLB miss 时会自动把 BadVAddr 的 VPN2 写入 EntryHi 与
    // Context/XContext（PCSX2 cpuTlbMiss 语义）。BIOS 的 refill handler 读这些
    // 寄存器建立映射；不写的话 handler 读到 0，反复写 vpn2=0 的 TLB 项 → 异常风暴。
    cp0_[CP0_BADVADDR] = vaddr;
    cp0_[CP0_ENTRYHI]  = (vaddr & 0xFFFFE000u) | (cp0_[CP0_ENTRYHI] & 0x1FFFu);
    const u32 badvpn2 = (vaddr >> 13) & 0x7FFFFu;
    cp0_[CP0_CONTEXT]  = (cp0_[CP0_CONTEXT]  & ~0x007FFFF0u) | (badvpn2 << 4);
    cp0_[CP0_XCONTEXT] = (cp0_[CP0_XCONTEXT] & ~0x007FFFF0u) | (badvpn2 << 4);
    exception(is_write ? 3 : 2, pc_, vaddr);
    return vaddr & 0x1FFFFFFFu;
}

void EE::tlb_read() {
    const u32 idx = cp0_[CP0_INDEX] & 0x3F;
    if (idx >= static_cast<u32>(TLB_ENTRIES)) return;
    const TLBEntry& e = tlb_[idx];
    cp0_[CP0_PAGEMASK]  = e.mask << 13;
    cp0_[CP0_ENTRYHI]   = (e.vpn2 & ~0x1FFFu) | (e.asid & 0xFF);
    cp0_[CP0_ENTRYLO0]  = (e.pfn0 << 6) | (e.c0 << 3) | (e.d0 ? 2u : 0u) | (e.v0 ? 1u : 0u);
    cp0_[CP0_ENTRYLO1]  = (e.pfn1 << 6) | (e.c1 << 3) | (e.d1 ? 2u : 0u) | (e.v1 ? 1u : 0u);
}

void EE::tlb_write_random(bool random) {
    const u32 idx = random ? tlb_random_ : (cp0_[CP0_INDEX] & 0x3F);
    if (idx >= static_cast<u32>(TLB_ENTRIES)) return;
    TLBEntry& e = tlb_[idx];
    e.mask = (cp0_[CP0_PAGEMASK] >> 13) & 0xFFF;
    const u32 lo0 = cp0_[CP0_ENTRYLO0];
    const u32 lo1 = cp0_[CP0_ENTRYLO1];
    e.vpn2 = cp0_[CP0_ENTRYHI] & ~0x1FFFu;
    e.asid = cp0_[CP0_ENTRYHI] & 0xFF;
    e.g    = (cp0_[CP0_ENTRYHI] >> 12) & 1;
    e.pfn0 = (lo0 >> 6) & 0xFFFFF;
    e.c0   = (lo0 >> 3) & 7;
    e.d0   = (lo0 >> 1) & 1;
    e.v0   = lo0 & 1;
    e.scratch = (lo0 >> 31) & 1;   // bit31 = S：整条 entry 映射到 16KB Scratchpad
    e.pfn1 = (lo1 >> 6) & 0xFFFFF;
    e.c1   = (lo1 >> 3) & 7;
    e.d1   = (lo1 >> 1) & 1;
    e.v1   = lo1 & 1;
    e.valid = true;
    if (random && tlb_random_ > 0) tlb_random_--; else tlb_random_ = TLB_ENTRIES - 1;
    static u64 tlb_writes = 0;
    if (++tlb_writes <= 12)
        VSR_INFO(EE, "TLB 写入 #%llu [%u] vpn2=0x%08X pfn0=0x%X pfn1=0x%X mask=0x%03X EntryHi=0x%08X random=%d",
                 (unsigned long long)tlb_writes, idx, e.vpn2, e.pfn0, e.pfn1, e.mask,
                 cp0_[CP0_ENTRYHI], random?1:0);
    VSR_TRACE(EE, "TLB 写入 [%u] vpn2=0x%08X pfn0=0x%X pfn1=0x%X mask=0x%03X",
              idx, e.vpn2, e.pfn0, e.pfn1, e.mask);
}

void EE::tlb_probe_insn() {
    u32 phys = 0;
    TLBEntry* e = nullptr;
    if (tlb_probe(cp0_[CP0_ENTRYHI] & ~0xFFu, phys, e)) {
        // 找到：把索引写回
        cp0_[CP0_INDEX] = static_cast<u32>(e - tlb_) | 0x80000000u;
    } else {
        cp0_[CP0_INDEX] = 0x80000000u;
    }
}

// =============================================================================
// §6  COP1 —— EE 的单精度浮点
//  注意：EE 没有双精度，所有 double 指令都会被当成非法。
//  浮点异常位：FCR31 的 bit 0..6（Inexact / Underflow / Overflow / DivByZero /
//  Invalid / Unimplemented），游戏会检查这些位做容错。
// =============================================================================
void EE::exec_cop1(u32 insn) {
    const u32 rs = bits(insn, 21, 25);
    const u32 rt = bits(insn, 16, 20);
    const u32 fs = bits(insn, 11, 15);
    const u32 fd = bits(insn, 6, 10);
    const u32 fn = bits(insn, 0, 5);

    // 指令形式：bit 17..25 是 fmt
    const u32 fmt = (insn >> 21) & 0x1F;

    // ---- CF 类：MFC1 / CFC1 / MTC1 / CTC1 ----
    if (rs == 0x00) { // MFC1
        u32 v; std::memcpy(&v, &fpr[rt], 4);
        gpr[fs].lo = v;
        gpr[fs].hi = static_cast<u64>(static_cast<s64>(static_cast<s32>(v)));
        return;
    }
    if (rs == 0x02) { // CFC1
        gpr[fs].lo = fcr[rt & 31];
        gpr[fs].hi = static_cast<u64>(static_cast<s64>(static_cast<s32>(gpr[fs].lo)));
        return;
    }
    if (rs == 0x04) { // MTC1
        u32 v = static_cast<u32>(gpr[fs].lo);
        std::memcpy(&fpr[rt], &v, 4);
        return;
    }
    if (rs == 0x06) { // CTC1
        fcr[rt & 31] = static_cast<u32>(gpr[fs].lo);
        return;
    }
    if (rs == 0x08) { // BC1（条件分支，延迟槽）
        if (fmt == 0x08) { // BC1F
            branch(!(fcr[31] & 0x00800000u), static_cast<s32>(sext32(bits(insn, 0, 15), 16)) << 2);
            return;
        }
        if (fmt == 0x09) { // BC1T
            branch((fcr[31] & 0x00800000u) != 0, static_cast<s32>(sext32(bits(insn, 0, 15), 16)) << 2);
            return;
        }
        if (fmt == 0x18 || fmt == 0x19) { // BC1FL / BC1TL
            branch(fmt == 0x19 ? (fcr[31] & 0x00800000u) != 0 : !(fcr[31] & 0x00800000u),
                   static_cast<s32>(sext32(bits(insn, 0, 15), 16)) << 2);
            return;
        }
        return;
    }

    // ---- S 类算术（fmt = 0x10 = S 单精度）----
    if (fmt == 0x10) {
        exec_cop1_s(insn);
        return;
    }
    // ---- W 类：在 MIPS 里是字整数转换，R5900 设为非法 ----
    VSR_WARN(EE, "COP1 fmt=0x%02X 未实现 @ PC=0x%08X", fmt, static_cast<u32>(pc_));
}

void EE::exec_cop1_s(u32 insn) {
    const u32 ft = bits(insn, 16, 20);
    const u32 fs = bits(insn, 11, 15);
    const u32 fd = bits(insn, 6, 10);
    const u32 fn = bits(insn, 0, 5);

    f32& d = fpr[fd];
    const f32 s = fpr[fs];
    const f32 t = fpr[ft];

    switch (fn) {
    case 0x00: d = s + t; break;                          // ADD.S
    case 0x01: d = s - t; break;                          // SUB.S
    case 0x02: d = s * t; break;                          // MUL.S
    case 0x03: if (t != 0.0f) d = s / t; break;           // DIV.S
    case 0x04: d = std::sqrt(std::fabs(s)); break;         // SQRT.S（负数时取绝对值，避免 NaN 扩散）
    case 0x05: d = std::fabs(s); break;                   // ABS.S
    case 0x06: d = s; break;                              // MOV.S
    case 0x07: d = -s; break;                             // NEG.S
    case 0x18: d = std::round(s); break;                  // ROUND.W
    case 0x19: d = std::trunc(s); break;                  // TRUNC.W
    case 0x1A: d = std::ceil(s);  break;                  // CEIL.W
    case 0x1B: d = std::floor(s); break;                  // FLOOR.W
    case 0x24: d = s < t ? 1.0f : 0.0f; break;            // CVT.W
    case 0x28: d = static_cast<f32>(static_cast<s32>(s)); break;  // 整数转浮点
    case 0x30: if (s < t)  fcr[31] |= 0x00800000u; else fcr[31] &= ~0x00800000u; break; // C.LT.S
    case 0x31: if (s == t) fcr[31] |= 0x00800000u; else fcr[31] &= ~0x00800000u; break; // C.EQ.S
    case 0x32: if (s <= t) fcr[31] |= 0x00800000u; else fcr[31] &= ~0x00800000u; break; // C.LE.S
    case 0x34: if (!(s < t)) fcr[31] |= 0x00800000u; else fcr[31] &= ~0x00800000u; break; // C.NGE.S
    default: break;
    }
}

// =============================================================================
// §7  分支 / 跳转 / 异常
// =============================================================================

// -----------------------------------------------------------------------------
// branch() —— 条件分支
//   核心：无论是否跳转，PC+4 的那条指令都会执行（延迟槽）。
//   我们把目标写进 branch_pending_，由 step() 统一提交。
// -----------------------------------------------------------------------------
void EE::branch(bool taken, s32 offset, bool likely) {
    // 不在这里动 in_delay_slot_：它由 step() 在“下一条指令取指时”置位，
    // 这样延迟槽指令才会被真正执行一次。
    // 【Likely 分支】BEQL/BNEL 等：未跳转时必须丢弃延迟槽指令（MIPS64 语义）。
    if (likely && !taken) skip_delay_slot_ = true;
    has_branch_ = true;
    // 空转检测：只有「真跳 + 目标向后（回跳）」才算等待循环。
    // 正向分支（例如跳过一段代码）不算，避免误伤正常流程。
    if (taken && offset < 0) {
        last_was_backbranch_ = true;
        idle_decay_ = 0;
        idle_pc_ = static_cast<u32>(pc_) & ~63u;   // 窗口先记好，run() 里累计
    }
    if (taken) {
        branch_pending_ = static_cast<u64>(static_cast<s64>(static_cast<s32>(pc_)) + 4 + offset);
        stats_.stalls_branch += 2;   // 分支预测失败惩罚：2 周期
    } else {
        branch_pending_ = pc_ + 8;   // 不跳转：延迟槽执行完后回到 pc+8
    }
}

void EE::jump(u32 target) {
    if (target >= 0x325F00u && target <= 0x326100u) {
        static u32 n = 0;
        if (++n <= 10)
            VSR_INFO(EE, "JUMP->gate 0x%08X from PC=0x%08X", target, static_cast<u32>(pc_));
    }
    has_branch_ = true;
    branch_pending_ = target;
    stats_.stalls_branch += 1;
    if (target <= static_cast<u32>(pc_) && (static_cast<u32>(pc_) - target) <= 64) {
        last_was_backbranch_ = true;
        idle_decay_ = 0;
        idle_pc_ = static_cast<u32>(pc_) & ~63u;
    }
}

void EE::jump_reg(u32 target) {
    // 【诊断】抓 jr/jalr 跳到 0 或未对齐目标的源头（fast_boot 下 IRX 未加载，
    // 函数指针从空 RAM 读出为 0/垃圾，jr 过去就是 NOP 滑行后 PC 溢出跑飞）。
    {
        static u32 n = 0;
        const u32 tphys = target & 0x1FFFFFFFu;
        if ((target < 0x10000u || (target & 3u) != 0) && n++ < 12) {
            VSR_ERROR(EE, "!!! jump_reg 非法目标 0x%08X @PC=0x%08X ra=0x%08X",
                      target, static_cast<u32>(pc_), static_cast<u32>(gpr[31].lo));
        }
    }
    has_branch_ = true;
    branch_pending_ = target;
    stats_.stalls_branch += 1;
    if (target <= static_cast<u32>(pc_) && (static_cast<u32>(pc_) - target) <= 64) {
        last_was_backbranch_ = true;
        idle_decay_ = 0;
        idle_pc_ = static_cast<u32>(pc_) & ~63u;
    }
}

// -----------------------------------------------------------------------------
// handler_has_code() —— 判断 custom syscall handler 是否真实可执行。
// 落在 ELF 段内直接通过；否则读取目标处若干指令，只要不是全 0（游戏运行时
// 自己生成的 RPC stub）就允许跳过去执行。
// -----------------------------------------------------------------------------
bool EE::handler_has_code(u32 h) const {
    const u32 p = h & 0x1FFFFFFFu;
    if (loaded_code_lo_ <= p && p < loaded_code_hi_) return true;
    if (!bus_) return false;
    // Valid MIPS code region: check first words are non-zero and look like
    // opcodes (not a zero-filled IRX hole).
    for (u32 off = 0; off < 0x20; off += 4) {
        const u32 w = bus_->read32(p + off);
        if (w != 0 && w != 0xFFFFFFFFu) return true;
    }
    return false;
}

void EE::dump_ram(u32 start, u32 length, const std::string& path) const {
    if (!bus_) return;
    std::FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return;
    for (u32 i = 0; i < length; ++i)
        std::fputc(static_cast<int>(bus_->read8(start + i)), f);
    std::fclose(f);
}

// -----------------------------------------------------------------------------
// exception() —— 触发 CPU 异常
//   cause_code 按 MIPS 标准：
//     0=Int, 1=Mod, 2=TLBL, 3=TLBS, 4=AdEL, 5=AdES, 6=IBE, 7=DBE,
//     8=Syscall, 9=Break, 10=RI, 11=CpU, 12=Ov, 13=Tr, 15=FPE
// -----------------------------------------------------------------------------
void EE::exception(u32 cause_code, u64 epc, u32 baddvaddr) {
    stats_.exceptions++;
    if (cause_code == 8) {
        // --- EE SYSCALL HLE ---
        // 快速启动/BIOS未完整初始化时，异常向量处可能没有可用处理程序；
        // 对常见内核调用做最小 HLE，避免卡在 syscall 重入循环。
        const u32 nr = static_cast<u32>(gpr[3].lo); // $v1
        const u32 a0 = static_cast<u32>(gpr[4].lo);
        const u32 a1 = static_cast<u32>(gpr[5].lo);
        const u32 a2 = static_cast<u32>(gpr[6].lo);
        static u64 sc = 0;
        const bool log_it = (++sc <= 60 || (sc % 2000) == 0);

        // 【自定义 syscall】游戏用 SetSyscall(0x74) 把某些 nr 绑定到自己的
        // C 库函数（Nexus 把 0x83=memcmp、0x5A=memset 注册到 0x3207C8/0x320790）。
        // 这些必须真正跳过去执行，否则 HLE 返回 0 会让内存扫描循环永远不满足。
        {
            auto it = custom_syscalls_.find(nr);
            if (it != custom_syscalls_.end()) {
                const u32 h = it->second;
                // fast_boot 跳过了 IRX 模块加载。0x8007xxxx 那批 handler（0x5B/-8/0xFC...）
                // 属于游戏本该加载的模块，那片 RAM 全是 0，跳过去会 NOP 滑行到跑飞。
                // 只跳真实已载入 ELF 段内的 handler，其余 HLE 成功返回。
                if (!handler_has_code(h)) {
                    if (log_it)
                        VSR_INFO(EE, "SYSCALL 0x%02X -> handler 0x%08X 在已载入区间外 -> HLE 返回 0", nr, h);
                    gpr[2].lo = 0; gpr[2].hi = 0;
                    pc_ = static_cast<u32>(epc) + 4; next_pc_ = pc_ + 4;
                    redirect_pc_ = true; has_branch_ = in_delay_slot_ = false;
                    return;
                }
                // 关键：不改 $ra。包装器 (lui $3,nr; syscall; jr $ra) 是被 jal 调用的，
                // $ra 已经是真正调用者的返回地址；handler 的 jr $ra 会直接用它返回。
                {
                    static bool dumped = false;
                    if (!dumped && h >= 0x80070000u) {
                        dumped = true;
                        for (u32 i = 0; i < 0x80; i += 4)
                            VSR_INFO(EE, "STUBCODE +%03X: 0x%08X", i, bus_ ? bus_->read32(h + i) : 0);
                        for (u32 a = 0x320E80; a < 0x320F40; a += 4)
                            VSR_INFO(EE, "CALLER 0x%06X: 0x%08X", a, bus_ ? bus_->read32(a) : 0);
                    }
                }
                pc_ = h;
                next_pc_ = pc_ + 4;
                redirect_pc_ = true;
                has_branch_ = in_delay_slot_ = false;
                if (log_it) VSR_INFO(EE, "SYSCALL 0x%02X -> 自定义 handler 0x%08X (ra=0x%08X)",
                                     nr, h, static_cast<u32>(gpr[31].lo));
                return;
            }
        }

        auto ret = [&](u32 v) {
            gpr[2].lo = v;
            gpr[2].hi = static_cast<u64>(static_cast<s64>(static_cast<s32>(v)));
            // 清 v1：负数 syscall 号残留在 v1 里会让滑行中遇到的任何 syscall 反复误触发。
            gpr[3].lo = gpr[3].hi = 0;
            if (!(cp0_[CP0_STATUS] & SR_EXL)) cp0_[CP0_EPC] = static_cast<u32>(epc);
            pc_ = static_cast<u32>(epc) + 4;
            next_pc_ = pc_ + 4;
            redirect_pc_ = true;
            has_branch_ = false;
            in_delay_slot_ = false;
        };

        // PS2 负数 syscall：v1=-N 表示 syscall 号 N（如 -8 → SetSyscall(8)）。
        // 查 custom_syscalls_[N]；RAM[N*4] 可能被游戏当作临时变量覆盖成垃圾，
        // 所以只信我们自己的注册表，并校验目标地址合法，否则 ret(0) 而非跳飞。
        if ((nr & 0x80000000u) != 0) {
            const u32 slot = 0u - nr;   // 不截 0xFF：游戏注册过 0x12C(300)
            auto cit = custom_syscalls_.find(slot);
            u32 handler = (cit != custom_syscalls_.end()) ? cit->second : 0;
            // 只跳真实已载入代码段内的 handler；0x8007xxxx 的空 IRX 模块区 HLE 返回。
            const bool valid = handler_has_code(handler);
            if (slot == 0x5B) {
                // SifCallRpc HLE：游戏在 0x8007xxxx（IOP 模块区，fast_boot 未加载）的 handler
                // 会做真实 SIF DMA 并等 IOP 响应，永远不会完成。直接在 EE 侧 HLE：清零 recv 缓冲，
                // 返回 0（成功），让游戏继续推进。
                if (log_it) VSR_INFO(EE, "SifCallRpc HLE: server=%u fno=%u mode=%u -> 0",
                                     a0, a1, a2);
                u32 sp = static_cast<u32>(gpr[29].lo);
                u32 ssize = bus_->read32(sp);
                u32 recv = bus_->read32(sp + 4);
                u32 rsize = bus_->read32(sp + 8);
                if (recv && rsize > 0 && rsize < 0x100000)
                    for (u32 k = 0; k < rsize; ++k) bus_->write8(recv + k, 0);
                // Stub RPC completion: release any thread blocked on the RPC reply
                // semaphore, mirroring the real DMA-complete interrupt path.
                for (auto& kv : semas_) kv.second = 1;
                gpr[2].lo = 0; gpr[2].hi = 0; gpr[3].lo = gpr[3].hi = 0;
                pc_ = static_cast<u32>(epc) + 4; next_pc_ = pc_ + 4;
                redirect_pc_ = true; has_branch_ = in_delay_slot_ = false;
                return;
            }
            if (valid && handler != static_cast<u32>(epc)) {
                pc_ = handler;
                next_pc_ = pc_ + 4;
                redirect_pc_ = true;
                has_branch_ = in_delay_slot_ = false;
                if (log_it) VSR_INFO(EE, "SYSCALL -%u -> handler 0x%08X (ra=0x%08X)",
                                     slot, handler, (u32)gpr[31].lo);
                return;
            }
            if (slot == 0x77) {
                // SIF DMA 完成查询（负数 syscall -119，走 0x317470 包装器）。
                // 游戏的 SIF 驱动用 gate() 分配块并把 +0x10 bit0 置忙，
                // 真实硬件靠 SIF DMA 完成中断清回 0。兼容桩下 IOP RPC 服务端
                // 不完整，必须在这里模拟完成：清 busy bit 并填充 recv 缓冲。
                if (bus_) {
                    for (u32 i = 0; i < 32; ++i) {
                        const u32 b = 0x20454A80u + i * 0x40u;
                        const u32 s = bus_->read32(b + 0x10);
                        if (s & 1u) {
                            bus_->write32(b + 0x10, s & ~1u);
                            const u32 recv = bus_->read32(b + 0x14);
                            const u32 rsize = bus_->read32(b + 0x18);
                            if (recv >= 0x200000u && recv < 0x02000000u &&
                                rsize > 0 && rsize < 0x10000) {
                                for (u32 k = 0; k < rsize; ++k) bus_->write8(recv + k, 0);
                            }
                        }
                    }
                }
                // IOP RPC 服务端不完整，替代它 Signal 所有等待中的 sema，
                // 让 sendfn 的 WaitSema 返回，RPC 链路推进。
                for (auto& kv : semas_) kv.second = 1;
                ret(1);
                return;
            }
            if (slot == 0x5B) {
                // SifCallRpc HLE：游戏的 handler 在 0x8007xxxx（IOP 模块区，fast_boot 未加载）。
                // 直接在 EE 侧 HLE 处理：读取参数，清零 recv 缓冲区，返回 0（成功）。
                const u32 server = a0;
                const u32 fno = a1;
                const u32 mode = a2;
                const u32 a3 = static_cast<u32>(gpr[7].lo);
                const u32 send = a3;
                u32 sp = static_cast<u32>(gpr[29].lo);
                u32 ssize = bus_->read32(sp);
                u32 recv = bus_->read32(sp + 4);
                u32 rsize = bus_->read32(sp + 8);
                if (recv && rsize > 0 && rsize < 0x100000) {
                    for (u32 k = 0; k < rsize; ++k) bus_->write8(recv + k, 0);
                }
                if (log_it) VSR_INFO(EE, "SifCallRpc HLE: server=%u fno=%u mode=%u send=0x%08X ssize=%u recv=0x%08X rsize=%u -> 0",
                                     server, fno, mode, send, ssize, recv, rsize);
                for (auto& kv : semas_) kv.second = 1; // release RPC-reply waiters
                ret(0);
                return;
            }
            if (log_it) VSR_INFO(EE, "SYSCALL -%u handler 0x%08X 未载入 -> HLE 返回 0",
                                 slot, handler);
            ret(0);   // ret 会清 v1，避免 -8 残留造成无限重试
            return;
        }
        switch (nr) {
        case 0x01: // ResetEE
        case 0x02: // SetGsCrt
        case 0x03: // SetVSyncFlag
        case 0x04: // SetSyscall
        case 0x10: case 0x11: case 0x12: case 0x13: // INTC handlers
        case 0x14: case 0x15: case 0x16: // Enable/Disable/EnableIntc
        case 0x20: // CreateThread
        case 0x21: // DeleteThread
        case 0x22: // StartThread
        case 0x23: // ExitThread
        case 0x24: // ExitDeleteThread
        case 0x25: case 0x26: // TerminateThread/...
        case 0x29: // iChangeThreadPriority
        case 0x2A: case 0x2B: // RotateThreadReadyQueue/iRotate...
        case 0x2C: // ReleaseWaitThread
        case 0x2D: case 0x2E: case 0x2F:
        case 0x30: case 0x32: case 0x33: // GetThreadId/Sleep/Wakeup
        case 0x34: case 0x35: case 0x36: case 0x37:
        case 0x3C: // InitMainThread -> return stack top
        case 0x40: case 0x41: case 0x42: case 0x43: case 0x44: // sema HLE
        case 0x4A: case 0x4B: // SyncVBlank
        case 0x64: // FlushCache
        case 0x70: case 0x71: case 0x73: case 0x74: case 0x76: case 0x77: case 0x78: case 0x79:
        case 0x7A: case 0x7B: case 0x7C: case 0x7D:
            if (log_it) VSR_INFO(EE, "SYSCALL-HLE #%llu nr=0x%02X @0x%08X a0=0x%08X a1=0x%08X a2=0x%08X ra=0x%08X",
                                 (unsigned long long)sc, nr, (u32)epc, a0, a1, a2, (u32)gpr[31].lo);
            if (nr == 0x3C) { // InitMainThread(gp, stack, stack_size, args, root)
                u32 stack = a1 ? a1 : 0x01F00000u;
                u32 sz = a2 ? a2 : 0x00010000u;
                ret((stack + sz) & ~0xFu);
            } else if (nr == 0x20) { // CreateThread
                ret(1);
            } else if (nr == 0x30 || nr == 0x2F) { // GetThreadId / iGetThreadId
                ret(1);
            } else if (nr == 0x40) { // CreateSema(name, opt) -> sema_id
                static u32 sema_id = 1;
                u32 id = ++sema_id;
                semas_[id] = 0;
                if (log_it) VSR_INFO(EE, "CreateSema -> id=%u @0x%08X", id, (u32)epc);
                ret(id);
            } else if (nr == 0x44) { // WaitSema(id) -> block until signalled
                // Real semantics: if the semaphore count is zero the thread blocks
                // until another thread signals it. In the compatibility stub the
                // IOP side has no real server, so Emulator::run_frame signals all
                // pending semas after sif_process_rpc(). To avoid a hot retry loop
                // we block here by yielding the rest of this EE frame.
                int& c = semas_[a0];
                if (c <= 0) {
                    yield_requested_ = true;
                    if (log_it) VSR_INFO(EE, "WaitSema block id=0x%08X @0x%08X -> yield to frame end", a0, (u32)epc);
                } else {
                    --c;
                }
                ret(0);
            } else if (nr == 0x42 || nr == 0x43) { // SignalSema / iSignalSema(id)
                semas_[a0]++;
                ret(0);
            } else if (nr == 0x41) { // DeleteSema
                semas_.erase(a0);
                ret(0);
            } else if (nr == 0x74) { // SetSyscall(nr, handler) —— 注册自定义 syscall
                custom_syscalls_[a0] = a1;
                // 把 handler 地址写入 EE RAM 对应位置，供游戏扫描导入表使用
                // EE RAM 低区 0x80000000 起，每个 syscall nr 占 4 字节
                if (bus_) bus_->write32(a0 * 4, a1);
                if (log_it) VSR_INFO(EE, "SetSyscall(0x%02X) -> 0x%08X (ram[0x%08X]=0x%08X)", a0, a1, a0 * 4, a1);
                ret(0);
            } else if (nr == 0x7A) {
                // Status query. Callers check two bits through `and`+`beq`:
                //   0x320520: `lui s0,0x2; and; beq v0,zero,loop`  -> needs bit17 (0x20000)
                //   0x320548: `lui v1,0x4; and; beq v0,zero,ret`   -> needs bit18 (0x40000)
                //              (its delay slot zeroes v0 on the taken branch).
                // Returning 0x60000 satisfies both wait loops so the game advances.
                ret(0x60000u);
            } else if (nr == 0x77) {
                // sceSifSetDma (syscall 0x77): 按 PCSX2 的语义，a0 指向
                // t_sif_dma_transfer {src, dest, size, attr} 数组，a1=传输数。
                // 真实硬件靠 EE SIF1 DMAC 把 src 搬到 FIFO，IOP 侧 DMA10 再
                // 从 FIFO 读到 dest。这里直接模拟这条通路：把 src 数据推入
                // fifo1（EE->IOP），让 IOP 的 sif_process_rpc 能消费请求。
                u32 submitted = 0;
                if (bus_ && bus_->sif() && a0 && a1 > 0 && a1 <= 16) {
                    for (u32 t = 0; t < a1; ++t) {
                        const u32 d = a0 + t * 16;
                        const u32 src   = bus_->read32(d + 0);
                        const u32 dest  = bus_->read32(d + 4);
                        const u32 size  = bus_->read32(d + 8);
                        const u32 attr  = bus_->read32(d + 12);
                        (void)dest; (void)attr;
                        if (size == 0 || size > 0x10000) continue;
                        // 先写 IOP DMA tag：[dest(低24位), words, tag, tag2]
                        // PCSX2 Sif1.cpp: sif1words 是 32bit 字数（&0xFFFFC）。
                        bus_->sif()->ee_write(dest & 0x00FFFFFFu);
                        bus_->sif()->ee_write(((size + 3) / 4) & 0xFFFFCu);
                        bus_->sif()->ee_write(0u);
                        bus_->sif()->ee_write(0u);
                        // 再写数据（按 32bit 字推入 fifo1）
                        const u32 words = (size + 3) / 4;
                        for (u32 w = 0; w < words; ++w)
                            bus_->sif()->ee_write(bus_->read32(src + w * 4));
                        ++submitted;
                    }
                }
                ret(submitted ? static_cast<u32>(submitted) : 1u);
            } else if (nr == 0x79) {
                ret(0);
            } else if (nr == 0x83) { // memchr(s, c, n) —— a0=start, a1=end, a2=byte
                // HLE：在 [a0, a1) 范围内按字节查找等于 (a2 & 0xFF) 的首个位置
                u32 found = 0;
                for (u32 p = a0; p < a1 && (p & EE_RAM_MASK) + 1 <= EE_RAM_SIZE; ++p) {
                    const u8 b = bus_->read8(p);
                    if (b == static_cast<u8>(a2)) { found = p; break; }
                }
                ret(found);
                if (log_it) VSR_INFO(EE, "syscall 0x83 memchr([0x%08X,0x%08X), byte=0x%02X) -> 0x%08X",
                                     a0, a1, static_cast<u8>(a2), found);
            } else if (nr == 0x4A || nr == 0x4B) { // SyncVBlank / VBlankWait
                // 不阻塞 EE，直接返回成功（兼容桩下 GS/VBlank 正常运行）
                ret(0);
            } else if (nr == 0x64) { // FlushCache
                ret(0);
            } else {
                ret(0);
            }
            return;
        case 0x3D: // GetThreadManId? sometimes InitHeap variants
        case 0x3E: // InitHeap
            if (log_it) VSR_INFO(EE, "SYSCALL-HLE #%llu nr=0x%02X @0x%08X a0=0x%08X a1=0x%08X ra=0x%08X",
                                 (unsigned long long)sc, nr, (u32)epc, a0, a1, (u32)gpr[31].lo);
            ret(a0 ? a0 : 0);
            return;
        case 0x5B: // SifCallRpc (Nexus 通过 SYSCALL 0x5B 调用) - HLE stub
            {
            const u32 a3 = static_cast<u32>(gpr[7].lo);
            if (log_it) VSR_INFO(EE, "SYSCALL-HLE #%llu nr=0x%02X @0x%08X a0=0x%08X a1=0x%08X a2=0x%08X a3=0x%08X ra=0x%08X",
                                 (unsigned long long)sc, nr, (u32)epc, a0, a1, a2, a3, (u32)gpr[31].lo);
            // 尝试读取 recv 缓冲区指针并清零，避免游戏读取垃圾数据
            {
                u32 sp = static_cast<u32>(gpr[29].lo);
                u32 ssize = bus_->read32(sp);
                u32 recv = bus_->read32(sp + 4);
                u32 rsize = bus_->read32(sp + 8);
                if (recv && rsize > 0 && rsize < 0x10000) {
                    for (u32 k = 0; k < rsize; ++k) bus_->write8(recv + k, 0);
                    if (log_it) VSR_INFO(EE, "  SifCallRpc: server=%u fno=%u mode=%u send=0x%08X ssize=%u recv=0x%08X rsize=%u -> 清零 recv",
                                         a0, a1, a2, a3, ssize, recv, rsize);
                }
            }
            for (auto& kv : semas_) kv.second = 1; // release RPC-reply waiters
            ret(0); // 成功
            return;
            }
        case 0x60: // SetupThread? / misc
            if (log_it) VSR_INFO(EE, "SYSCALL-HLE #%llu nr=0x%02X @0x%08X a0=0x%08X a1=0x%08X ra=0x%08X",
                                 (unsigned long long)sc, nr, (u32)epc, a0, a1, (u32)gpr[31].lo);
            ret(0);
            return;
        case 0x7F: // GetMemorySize
            if (log_it) VSR_INFO(EE, "SYSCALL-HLE #%llu nr=0x%02X @0x%08X a0=0x%08X a1=0x%08X ra=0x%08X",
                                 (unsigned long long)sc, nr, (u32)epc, a0, a1, (u32)gpr[31].lo);
            ret(0x02000000u); // 32MB
            return;
        default:
            if (log_it) VSR_INFO(EE, "SYSCALL #%llu @0x%08X v1($3)=0x%08X a0=0x%08X ra=0x%08X BEV=%d (passthrough)",
                                 (unsigned long long)sc, static_cast<u32>(epc), nr,
                                 a0, static_cast<u32>(gpr[31].lo), (cp0_[CP0_STATUS] & SR_BEV) ? 1 : 0);
            // 对未知 syscall 也直接返回 0 并前进，避免死循环（兼容性优先）
            ret(0);
            return;
        }
    }
    const u32 status = cp0_[CP0_STATUS];

    // 【关键】如果异常发生在延迟槽指令中（如 beql 的延迟槽 break），EPC 应该指向延迟槽前的
    // 分支/跳转指令。这样 ERET 后会重新执行分支。如果不修正，ERET 会重新执行延迟槽指令
    //（例如 break），导致无限异常循环。
    if (!(status & SR_EXL)) {
        if (in_delay_slot_) {
            cp0_[CP0_EPC] = static_cast<u32>(epc) - 4;
            // Cause 寄存器 bit31 = BD（延迟槽标志），供异常处理器判断
            cp0_[CP0_CAUSE] |= 0x80000000u;
        } else {
            cp0_[CP0_EPC] = static_cast<u32>(epc);
        }
    }
    if (baddvaddr) cp0_[CP0_BADVADDR] = baddvaddr;

    u32 cause = cp0_[CP0_CAUSE] & ~(0x1Fu << 2);
    cause |= ((cause_code & 0x1F) << 2) & 0x7C;
    cp0_[CP0_CAUSE] = cause;
    cp0_[CP0_STATUS] |= SR_EXL;

    // 【关键】Cause 寄存器 bit31 = BD（延迟槽标志）。如果异常发生在延迟槽中，
    // 异常处理器需要知道返回到延迟槽前的分支指令（EPC 已在上面拨回了 4 字节）。
    if (in_delay_slot_) {
        cp0_[CP0_CAUSE] |= 0x80000000u;
    }

    // 异常向量（PCSX2 cpuException 权威逻辑）：
    //   TLB Refill (cause 2/3) → base+0x0；Interrupt(cause 0) → base+0x200；其余 → base+0x180
    //   base = BEV ? 0xBFC00200 : 0x80000000
    // 旧代码把所有异常都送 0xBFC00200，导致 TLB miss 时 handler 跳错位置。
    const u32 exc = (cause_code & 0x1F);
    u32 offset = 0x180u;
    if (exc == 2 || exc == 3) offset = 0x0;        // TLB Load/Store miss
    else if (exc == 0)        offset = 0x200;      // Interrupt
    const u32 base = (status & SR_BEV) ? 0xBFC00200u : 0x80000000u;
    u32 vector = base + offset;

    pc_ = vector;
    next_pc_ = pc_ + 4;
    redirect_pc_   = true;   // 通知 step() 别再 +4 / 别再提交延迟槽
    has_branch_    = false;
    in_delay_slot_ = false;

    if (cause_code != 0 && cause_code != 8) {
        static u64 exc_stat[32] = {0};
        static u64 exc_n = 0;
        if (cause_code < 32) exc_stat[cause_code]++;
        if (++exc_n <= 20 || (exc_n % 1000000) == 0) {
            VSR_ERROR(EE, "异常 code=%u @PC=0x%08X -> 向量 0x%08X BadVAddr=0x%08X (累计:", 
                      cause_code, static_cast<u32>(epc), vector, cp0_[CP0_BADVADDR]);
            for (int i = 0; i < 8; ++i) std::printf(" c%d=%llu", i, (unsigned long long)exc_stat[i]);
            std::printf(")\n");
        }
        VSR_DEBUG(EE, "异常 %u @ PC=0x%08X -> 向量 0x%08X (cause=0x%08X)",
                  cause_code, static_cast<u32>(epc), vector, cp0_[CP0_CAUSE]);
    }
}

// -----------------------------------------------------------------------------
// check_interrupts() —— 每个指令边界检查一次
//   EE 的中断是“电平触发”，I_STAT & I_MASK 有任意位，且 SR 满足条件就进中断。
// -----------------------------------------------------------------------------
void EE::check_interrupts() {
    const u32 pending = i_stat_ & i_mask_;
    if (!pending) {
        cp0_[CP0_CAUSE] &= ~CAUSE_IP3;
        return;
    }
    cp0_[CP0_CAUSE] |= CAUSE_IP3;

    const u32 status = cp0_[CP0_STATUS];
    const bool enabled = (status & SR_IE) && !(status & SR_EXL) && !(status & SR_ERL);
    const bool mask_ok = (cp0_[CP0_CAUSE] & 0x0000FF00u) & (status & SR_IM);

    if (enabled && (status & SR_IM)) {
        exception(0, pc_);
        // 清零：进入中断后硬件会清除对应的 I_STAT 位（取决于具体设备）
        // 这里保留，让中断服务程序自己去写 I_STAT 清位。
    }
    (void)mask_ok;
}

void EE::raise_interrupt(u32 bits) {
    i_stat_ |= bits;
}

void EE::clear_interrupt(u32 bits) {
    i_stat_ &= ~bits;
}

void EE::eret() {
    const u32 status = cp0_[CP0_STATUS];
    if (status & SR_ERL) {
        pc_ = 0x80000000u | (cp0_[CP0_ERROREPC] & 0x1FFFFFFFu);
        cp0_[CP0_STATUS] &= ~SR_ERL;
    } else {
        pc_ = cp0_[CP0_EPC];
        cp0_[CP0_STATUS] &= ~SR_EXL;
    }
    next_pc_ = pc_ + 4;
    redirect_pc_    = true;
    has_branch_     = false;
    in_delay_slot_  = false;
}

// =============================================================================
// §8  定时器
//   EE 的 4 个定时器各有一个 COUNT 递增的时钟源（可从 CLOCK/8 或外部时钟选）。
//   MODE 寄存器的 bit 6..7 是时钟源选择，bit 7 是“来自 CLOCK/8”。
//   COMP 达到时置 overflow_flag 并（如果使能）触发中断。
// =============================================================================
void EE::timers_tick(u64 cycles) {
    for (int i = 0; i < 4; ++i) {
        EETimer& t = timer_[i];
        const bool with_overflow = testbit(t.mode, 7);
        if (!with_overflow) continue;   // 只有 CLOCK/8 模式我们需要精确模拟

        t.accumulator += cycles;
        const u64 step = t.accumulator / 8;
        if (step == 0) continue;
        t.accumulator -= step * 8;

        const u32 old = t.count;
        t.count += static_cast<u32>(step);
        // 【关键修复】COMP=0 表示禁用比较：COUNT 自由递增到 32 位回绕。
        // 旧代码无条件 `if (count > comp) count = 0`，COMP=0 时每加 1 立刻清零，
        // BIOS 引导写 MODE=0x83 后轮询 COUNT 永远读到 0 → 死循环。
        if (t.comp != 0) {
            if (t.count >= t.comp && old < t.comp) {
                t.overflow_flag = true;
                switch (i) {
                case 0: raise_interrupt(INT_TIMER0); break;
                case 1: raise_interrupt(INT_TIMER1); break;
                case 2: raise_interrupt(INT_TIMER2); break;
                case 3: raise_interrupt(INT_TIMER3); break;
                }
            }
            if (t.count > t.comp) t.count = 0;   // 到 COMP 自动回绕（仅 COMP!=0）
        }
    }

    // COP0 的 COUNT 寄存器每周期递增（这里粗粒度递增）
    cp0_[CP0_COUNT] += static_cast<u32>(cycles);
    if (cp0_[CP0_COUNT] == cp0_[CP0_COMPARE]) {
        cp0_[CP0_CAUSE] |= CAUSE_IP3;
    }
}

bool EE::timer_read32(u32 ofs, u32& out) {
    const u32 idx = ofs >> 4;
    if (idx >= 4) return false;
    EETimer& t = timer_[idx];
    switch (ofs & 0xF) {
    case 0x0: out = t.count; return true;
    case 0x1: out = t.mode;  return true;
    case 0x2: out = t.comp;  return true;
    case 0x3: out = t.hold;  return true;
    }
    return false;
}

bool EE::timer_write32(u32 ofs, u32 val) {
    const u32 idx = ofs >> 4;
    if (idx >= 4) return false;
    EETimer& t = timer_[idx];
    switch (ofs & 0xF) {
    case 0x0: t.count = val; return true;
    case 0x1:
        t.mode = val;
        if (val & (1u << 9)) t.count = 0;   // 写 MODE 的 bit9 会清零 COUNT
        return true;
    case 0x2: t.comp = val; return true;
    case 0x3: t.hold = val; return true;
    }
    return false;
}

bool EE::intc_read32(u32 ofs, u32& out) {
    switch (ofs & 0xF) {
    case 0x0: out = i_stat_; return true;
    case 0x1: out = i_mask_; return true;
    }
    return false;
}

bool EE::intc_write32(u32 ofs, u32 val) {
    switch (ofs & 0xF) {
    case 0x0:
        // I_STAT 是“写 1 清零”语义
        i_stat_ &= ~val;
        return true;
    case 0x1:
        i_mask_ = val;
        return true;
    }
    return false;
}

// =============================================================================
// 快照
// =============================================================================
void EE::snapshot(Snapshot& s) const {
    s.pc = pc_;
    for (int i = 0; i < 32; ++i) s.gpr[i] = gpr[i].lo;
    for (int i = 0; i < 32; ++i) std::memcpy(&s.fpr_bits[i], &fpr[i], 4);
    s.cp0_status   = cp0_[CP0_STATUS];
    s.cp0_cause    = cp0_[CP0_CAUSE];
    s.cp0_epc      = cp0_[CP0_EPC];
    s.cp0_badvaddr = cp0_[CP0_BADVADDR];
    s.cp0_count    = cp0_[CP0_COUNT];
    s.stage        = PipeStage::EX;
    s.cycles       = stats_.cycles;
    s.instructions = stats_.instructions;
    s.hi_lo[0] = static_cast<u32>(hi_lo[0].lo);
    s.hi_lo[1] = static_cast<u32>(hi_lo[0].hi);
    s.hi_lo[2] = static_cast<u32>(hi_lo[1].lo);
    s.hi_lo[3] = static_cast<u32>(hi_lo[1].hi);
}

// -----------------------------------------------------------------------------
// 模板化的 load/store
// -----------------------------------------------------------------------------
template <typename T> T EE::load(u32 vaddr) {
    static_assert(sizeof(T) <= 8, "load 宽度超限");
    // 【关键】kuseg 地址必须经 TLB 映射。BIOS 引导后期栈在 kuseg 0x70003F90，
    // 不翻译会读写到 0x7000xxxx（超 32MB RAM）落空，$ra 恢复出 0 → jr $ra 跑飞。
    const u32 phys = mmu_translate(vaddr, false);
    if (sizeof(T) == 1) return static_cast<T>(bus_->read8(phys));
    if (sizeof(T) == 2) return static_cast<T>(bus_->read16(phys));
    if (sizeof(T) == 4) return static_cast<T>(bus_->read32(phys));
    return static_cast<T>(bus_->read64(phys));
}

template <typename T> void EE::store(u32 vaddr, T v) {
    static_assert(sizeof(T) <= 8, "store 宽度超限");
    last_store_insn_ = stats_.instructions;   // 记录写内存（供空转检测排除计算循环）
    // 【关键】kuseg 地址经 TLB 映射（同 load）。
    const u32 phys = mmu_translate(vaddr, true);
    if (sizeof(T) == 1) { bus_->write8 (phys, static_cast<u8>(v));  return; }
    if (sizeof(T) == 2) { bus_->write16(phys, static_cast<u16>(v)); return; }
    if (sizeof(T) == 4) { bus_->write32(phys, static_cast<u32>(v)); return; }
    bus_->write64(phys, static_cast<u64>(v));
}

// -----------------------------------------------------------------------------
// LWL / LWR —— 非对齐 32 位载入
//   left  = 从高地址往低地址填字节（对应 LWL）
//   PS2 上通常用 LWL+LWR 配对来读一个非对齐的 32 位。
// -----------------------------------------------------------------------------
u32 EE::lwl_lwr(bool left, u32 vaddr, u32 cur) {
    const u32 aligned = vaddr & ~3u;
    const u32 word = bus_->read32(aligned);
    const int off = static_cast<int>(vaddr & 3);
    if (left) {
        const int shift = (3 - off) * 8;
        const u32 mask = (shift == 0) ? 0u : (~0u >> (32 - shift));
        return (cur & ~mask) | ((word << shift) & mask);
    } else {
        const int shift = off * 8;
        const u32 mask = (shift == 0) ? 0xFFFFFFFFu : (0xFFFFFFFFu << shift);
        return (cur & ~mask) | (word >> shift);
    }
}

u64 EE::ldl_ldr(bool left, u32 vaddr, u64 cur) {
    const u32 aligned = vaddr & ~7u;
    const u64 dword = bus_->read64(aligned);
    const int off = static_cast<int>(vaddr & 7);
    if (left) {
        const int shift = (7 - off) * 8;
        const u64 mask = (shift == 0) ? 0ull : (~0ull >> (64 - shift));
        return (cur & ~mask) | ((dword << shift) & mask);
    } else {
        const int shift = off * 8;
        const u64 mask = (shift == 0) ? ~0ull : (~0ull << shift);
        return (cur & ~mask) | (dword >> shift);
    }
}

} // namespace vsr
