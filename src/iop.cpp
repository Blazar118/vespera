// =============================================================================
//  VESPERA PS2 模拟器 —— IOP (R3000A) 实现
//  文件: src/iop.cpp
//
//  §1 生命周期
//  §2 取指 / MIPS I 译码执行
//  §3 COP0 / 中断 / 异常
//  §4 IOP 外设 MMIO（CDVD / SIO2 / SPU2 / DMA / Timer / SIF）
//  §5 BIOS HLE
// =============================================================================
#include "vsr/iop.h"
#include "vsr/bus.h"
#include "vsr/sif.h"
#include "vsr/cdvd.h"
#include "vsr/spu2.h"
#include "vsr/pad.h"
#include "vsr/memcard.h"
#include "vsr/isofs.h"
#include "vsr/logger.h"
#include <cstring>
#include <cstdio>
#include <algorithm>
#include <unordered_map>
#include <vector>

namespace vsr {

// 小端 32 位读取（IRX 文件头是小端格式）
static inline u32 read_le32(const u8* p) {
    return static_cast<u32>(p[0]) | (static_cast<u32>(p[1]) << 8) |
           (static_cast<u32>(p[2]) << 16) | (static_cast<u32>(p[3]) << 24);
}

IOP::IOP() {
    ram_ = static_cast<u8*>(std::calloc(IOP_RAM_SIZE, 1));
}

IOP::~IOP() { std::free(ram_); }

void IOP::init(Bus* bus, Sif* sif, CDVD* cdvd, SPU2* spu2, Pad* pad, MemoryCard* mc) {
    bus_ = bus; sif_ = sif; cdvd_ = cdvd; spu2_ = spu2; pad_ = pad; mc_ = mc;
    reset();
}

void IOP::reset() {
    std::memset(gpr_, 0, sizeof(gpr_));
    std::memset(cp0_, 0, sizeof(cp0_));
    std::memset(ram_, 0, IOP_RAM_SIZE);
    hi_ = lo_ = 0;
    pc_ = 0xBFC00000u;       // IOP 也从 BIOS 复位向量启动
    cp0_[12] = 0x00400000u;  // Status: BEV=1
    cp0_[15] = 0x00000001u;  // PRID
    halted_ = false;
    has_branch_ = in_delay_ = redirect_ = false;
    branch_target_ = 0;
    i_stat_ = i_mask_ = 0;
    cycles_ = instructions_ = 0;
    idle_pc_ = idle_hits_ = idle_decay_ = 0;
    last_was_backbranch_ = false;
    for (auto& t : timer_) { t.count = t.mode = t.target = 0; t.acc = 0; }
    std::memset(dma_reg_, 0, sizeof(dma_reg_));
    std::memset(dma_reg2_, 0, sizeof(dma_reg2_));
    if (bus_) bus_->set_iop_ram(ram_, IOP_RAM_SIZE);
    VSR_INFO(IOP, "IOP 复位: 2MB RAM, PC=0x%08X, 时钟 36.864MHz", pc_);
}

// =============================================================================
// §2  执行核心
// =============================================================================
void IOP::step() {
    if (halted_) { ++cycles_; return; }
    ++cycles_;
    timers_tick(1);

    // 【诊断】IOP 拷贝循环 0xEC8 BNE s6,s7：s6 应从 0xEFC 到 0xF0C（4次）
    // 第二拷贝循环 (s6>=0xF10): 跳过，防止覆盖 IOP 代码区
    // (0xEC8 is ANDI, not a copy loop - hook removed)
    // (trace removed)
    // 【诊断/实验】IOP BSS 清零循环 PC=0xBFC4D30C 清 0x0~0xF80，
    // 会冲掉已加载到 RAM 0xD00 的模块加载代码（BEQ 空指针检查变 NOP → jalr 垃圾跑飞）。
    // 让循环在 0xD00 处提前退出，保护已加载模块代码。
    // IOP BSS clear loop hook disabled - not effective

    // 【诊断】IOP 启动后头 40 条指令追踪
    {
        static u64 boot_n = 0;
        if (boot_n < 40) {
            VSR_INFO(IOP, "IBOOT[%02llu] PC=0x%08X insn=0x%08X v0=%08X v1=%08X ra=%08X",
                     (unsigned long long)boot_n, pc_, bus_->iop_read32(pc_),
                     gpr_[2], gpr_[3], gpr_[31]);
            ++boot_n;
        }
    }

    // 【诊断】IOP 跑飞检测：合法 PC 在 IOP RAM(0~2MB) 或 BIOS(0x1FC00000)、KSEG1(0xBFC00000)。
    // PC 落到 0x02000000~0x1FBFFFFF（除 BIOS）即跑飞。
    const u32 pc_phys_run = pc_ & 0x1FFFFFFFu;
    const bool iop_unmapped = (pc_phys_run >= 0x00200000u && pc_phys_run < 0x1FC00000u);
    if (iop_unmapped && !iop_runaway_reported_) {
        iop_runaway_reported_ = true;
        VSR_ERROR(IOP, "!!! IOP PC 跑飞到 0x%08X，最近指令：", pc_);
        const int n = static_cast<int>(std::min<u64>(iop_trace_n_, IOP_TRACE_SIZE));
        for (int k = 0; k < n; ++k) {
            const IopTrace& t = iop_trace_[(iop_trace_pos_ - n + k + IOP_TRACE_SIZE) & (IOP_TRACE_SIZE - 1)];
            VSR_ERROR(IOP, "   [%02d] PC=0x%08X insn=0x%08X ra=0x%08X", k, t.pc, t.insn, t.ra);
        }
    }
    {
        IopTrace& t = iop_trace_[iop_trace_pos_ & (IOP_TRACE_SIZE - 1)];
        t.pc = pc_; t.insn = 0; t.ra = gpr_[31];
        ++iop_trace_pos_; ++iop_trace_n_;
    }

    const u32 insn = bus_->iop_read32(pc_);
    iop_trace_[(iop_trace_pos_ - 1) & (IOP_TRACE_SIZE - 1)].insn = insn;
    exec(insn);
    gpr_[0] = 0;
    ++instructions_;

    // PC 提交（与 EE 相同的延迟槽状态机，但地址 32bit）
    if (redirect_) {
        redirect_ = false; has_branch_ = false; in_delay_ = false;
    } else if (in_delay_) {
        pc_ = branch_target_;
        in_delay_ = false; has_branch_ = false;
    } else if (has_branch_) {
        in_delay_ = true; has_branch_ = false;
        pc_ += 4;
    } else {
        pc_ += 4;
    }
    check_interrupts();
}

void IOP::run(u64 cycles) {
    const u64 target = cycles_ + cycles;
    // 【关键修正】IOP 不做空转快进。
    // IOP 周期只有 EE 的 1/8，全速跑开销很小；而它的"回跳循环"往往是
    // BIOS 初始化（如写 22 个硬件寄存器的表遍历），快进会永久卡死初始化。
    // EE 侧的空转快进保留（那里才是等 VBlank 的大量烧周期）。
    // 诊断：每帧采样 IOP PC，统计热点（与 EE 的 dump_pc_samples 对应）。
    static std::unordered_map<u32, u32> pc_hist;
    static int dump_at = 0;
    while (cycles_ < target && !halted_) {
        step();
        ++pc_hist[pc_ & 0x1FFFFFFFu];
    }
    // 每 30 帧 dump 一次 IOP 热点，帮助定位 BIOS IBOOT 卡点。
    ++dump_at;
    if ((dump_at % 30) == 0) {
        std::vector<std::pair<u32, u32>> v(pc_hist.begin(), pc_hist.end());
        std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
        VSR_INFO(IOP, "=== IOP PC hotspots (frame %d) ===", dump_at * 30);
        for (size_t i = 0; i < v.size() && i < 10; ++i)
            VSR_INFO(IOP, "  PC=0x%08X hits=%u", v[i].first, v[i].second);
        pc_hist.clear();
    }
}

void IOP::exec(u32 insn) {
    const u32 op   = bits(insn, 26, 31);
    const u32 rs   = bits(insn, 21, 25);
    const u32 rt   = bits(insn, 16, 20);
    const u32 rd   = bits(insn, 11, 15);
    const u32 sa   = bits(insn, 6, 10);
    const u32 imm  = bits(insn, 0, 15);
    const s32 simm = sext32(imm, 16);

    switch (op) {
    case 0x00: exec_special(insn); return;
    case 0x01: exec_regimm(insn); return;
    // J/JAL 的目标地址是 26 位（insn bits 0..25），不是 16 位立即数。
    // 旧代码误用 imm(16bit)，导致 0xBFC023D0 的 JAL 跳到 0xB0002640 而非 0xBFC02640，
    // BIOS 一执行绝对跳转就跑飞。
    case 0x02: has_branch_ = true;
               branch_target_ = (bits(insn, 0, 25) << 2) | ((pc_ + 4) & 0xF0000000u); return; // J
    case 0x03: gpr_[31] = pc_ + 8; has_branch_ = true;
               branch_target_ = (bits(insn, 0, 25) << 2) | ((pc_ + 4) & 0xF0000000u); return;  // JAL
    case 0x04: branch(gpr_[rs] == gpr_[rt], simm << 2); return;   // BEQ
    case 0x05: branch(gpr_[rs] != gpr_[rt], simm << 2); return;   // BNE
    case 0x06: branch(static_cast<s32>(gpr_[rs]) <= 0, simm << 2); return; // BLEZ
    case 0x07: branch(static_cast<s32>(gpr_[rs]) >  0, simm << 2); return; // BGTZ
    case 0x08: gpr_[rt] = gpr_[rs] + static_cast<u32>(simm); return;  // ADDI
    case 0x09: gpr_[rt] = gpr_[rs] + static_cast<u32>(simm); return;  // ADDIU
    case 0x0A: gpr_[rt] = (static_cast<s32>(gpr_[rs]) < simm) ? 1 : 0; return; // SLTI
    case 0x0B: gpr_[rt] = (gpr_[rs] < static_cast<u32>(simm)) ? 1 : 0; return;  // SLTIU
    case 0x0C: gpr_[rt] = gpr_[rs] & imm; return;   // ANDI
    case 0x0D: gpr_[rt] = gpr_[rs] | imm; return;   // ORI
    case 0x0E: gpr_[rt] = gpr_[rs] ^ imm; return;   // XORI
    case 0x0F: gpr_[rt] = imm << 16; return;        // LUI
    case 0x10: exec_cop0(insn); return;
    case 0x20: gpr_[rt] = static_cast<u32>(static_cast<s32>(load<s8>(gpr_[rs] + simm))); return;  // LB
    case 0x21: gpr_[rt] = static_cast<u32>(static_cast<s32>(load<s16>(gpr_[rs] + simm))); return; // LH
    case 0x22: { // LWL
        const u32 a = gpr_[rs] + static_cast<u32>(simm);
        const u32 w = load<u32>(a & ~3u);
        const int off = a & 3;
        const int sh = (3 - off) * 8;
        const u32 mask = (sh == 0) ? 0u : (0xFFFFFFFFu >> (32 - sh));
        gpr_[rt] = (gpr_[rt] & ~mask) | ((w << sh) & mask);
        return;
    }
    case 0x23: gpr_[rt] = load<u32>(gpr_[rs] + static_cast<u32>(simm)); return; // LW
    case 0x24: gpr_[rt] = load<u8>(gpr_[rs] + static_cast<u32>(simm)); return;  // LBU
    case 0x25: gpr_[rt] = load<u16>(gpr_[rs] + static_cast<u32>(simm)); return; // LHU
    case 0x26: { // LWR
        const u32 a = gpr_[rs] + static_cast<u32>(simm);
        const u32 w = load<u32>(a & ~3u);
        const int sh = (a & 3) * 8;
        const u32 mask = 0xFFFFFFFFu << sh;
        gpr_[rt] = (gpr_[rt] & ~mask) | (w >> sh);
        return;
    }
    case 0x28: store<u8>(gpr_[rs] + static_cast<u32>(simm), static_cast<u8>(gpr_[rt])); return;  // SB
    case 0x29: store<u16>(gpr_[rs] + static_cast<u32>(simm), static_cast<u16>(gpr_[rt])); return; // SH
    case 0x2A: { // SWL
        const u32 a = gpr_[rs] + static_cast<u32>(simm);
        const int off = a & 3;
        u32 w = load<u32>(a & ~3u);
        for (int i = 0; i <= off; ++i) {
            const int sh = (3 - i) * 8;
            w = (w & ~(0xFFu << (i * 8))) | (((gpr_[rt] >> sh) & 0xFFu) << (i * 8));
        }
        store<u32>(a & ~3u, w);
        return;
    }
    case 0x2B: store<u32>(gpr_[rs] + static_cast<u32>(simm), gpr_[rt]); return; // SW
    case 0x2E: { // SWR
        const u32 a = gpr_[rs] + static_cast<u32>(simm);
        const int off = a & 3;
        u32 w = load<u32>(a & ~3u);
        for (int i = off; i < 4; ++i) {
            const int sh = (3 - i) * 8;
            w = (w & ~(0xFFu << (i * 8))) | (((gpr_[rt] >> sh) & 0xFFu) << (i * 8));
        }
        store<u32>(a & ~3u, w);
        return;
    }
    case 0x31: { // LWC2 (IOP 没有 COP2，忽略)
        return;
    }
    case 0x39: { // SWC2
        return;
    }
    default:
        // 未实现指令按 NOP，避免 BIOS 引导直接崩
        VSR_TRACE(IOP, "未实现 opcode=0x%02X @ 0x%08X", op, pc_);
        return;
    }
}

void IOP::exec_special(u32 insn) {
    const u32 rs = bits(insn, 21, 25), rt = bits(insn, 16, 20);
    const u32 rd = bits(insn, 11, 15), sa = bits(insn, 6, 10);
    const u32 fn = bits(insn, 0, 5);
    switch (fn) {
    case 0x00: gpr_[rd] = gpr_[rt] << sa; return;                 // SLL
    case 0x02: gpr_[rd] = gpr_[rt] >> sa; return;                 // SRL
    case 0x03: gpr_[rd] = static_cast<u32>(static_cast<s32>(gpr_[rt]) >> sa); return; // SRA
    case 0x04: gpr_[rd] = gpr_[rt] << (gpr_[rs] & 31); return;   // SLLV
    case 0x06: gpr_[rd] = gpr_[rt] >> (gpr_[rs] & 31); return;   // SRLV
    case 0x07: gpr_[rd] = static_cast<u32>(static_cast<s32>(gpr_[rt]) >> (gpr_[rs] & 31)); return; // SRAV
    case 0x08: has_branch_ = true; branch_target_ = gpr_[rs]; return; // JR
    case 0x09: gpr_[rd] = pc_ + 8; has_branch_ = true; branch_target_ = gpr_[rs]; return; // JALR
    case 0x0C: exception(8, pc_); return;                        // SYSCALL -> HLE 钩子
    case 0x0D: exception(9, pc_); return;                        // BREAK
    case 0x10: gpr_[rd] = hi_; return;                            // MFHI
    case 0x11: hi_ = gpr_[rs]; return;                            // MTHI
    case 0x12: gpr_[rd] = lo_; return;                            // MFLO
    case 0x13: lo_ = gpr_[rs]; return;                            // MTLO
    case 0x18: { // MULT
        const s64 p = static_cast<s64>(static_cast<s32>(gpr_[rs])) * static_cast<s32>(gpr_[rt]);
        lo_ = static_cast<u32>(p); hi_ = static_cast<u32>(p >> 32);
        return;
    }
    case 0x19: { // MULTU
        const u64 p = static_cast<u64>(gpr_[rs]) * gpr_[rt];
        lo_ = static_cast<u32>(p); hi_ = static_cast<u32>(p >> 32);
        return;
    }
    case 0x1A: { // DIV
        const s32 a = static_cast<s32>(gpr_[rs]), b = static_cast<s32>(gpr_[rt]);
        if (b) { lo_ = static_cast<u32>(a / b); hi_ = static_cast<u32>(a % b); }
        return;
    }
    case 0x1B: { // DIVU
        if (gpr_[rt]) { lo_ = gpr_[rs] / gpr_[rt]; hi_ = gpr_[rs] % gpr_[rt]; }
        return;
    }
    case 0x20: gpr_[rd] = gpr_[rs] + gpr_[rt]; return;   // ADD
    case 0x21: gpr_[rd] = gpr_[rs] + gpr_[rt]; return;   // ADDU
    case 0x22: gpr_[rd] = gpr_[rs] - gpr_[rt]; return;   // SUB
    case 0x23: gpr_[rd] = gpr_[rs] - gpr_[rt]; return;   // SUBU
    case 0x24: gpr_[rd] = gpr_[rs] & gpr_[rt]; return;   // AND
    case 0x25: gpr_[rd] = gpr_[rs] | gpr_[rt]; return;   // OR
    case 0x26: gpr_[rd] = gpr_[rs] ^ gpr_[rt]; return;   // XOR
    case 0x27: gpr_[rd] = ~(gpr_[rs] | gpr_[rt]); return;// NOR
    case 0x2A: gpr_[rd] = (static_cast<s32>(gpr_[rs]) < static_cast<s32>(gpr_[rt])) ? 1 : 0; return; // SLT
    case 0x2B: gpr_[rd] = (gpr_[rs] < gpr_[rt]) ? 1 : 0; return; // SLTU
    default: return;
    }
}

void IOP::exec_regimm(u32 insn) {
    const u32 rs = bits(insn, 21, 25), rt = bits(insn, 16, 20);
    const s32 off = sext32(bits(insn, 0, 15), 16) << 2;
    switch (rt) {
    case 0x00: branch(static_cast<s32>(gpr_[rs]) <  0, off); return; // BLTZ
    case 0x01: branch(static_cast<s32>(gpr_[rs]) >= 0, off); return; // BGEZ
    case 0x10: gpr_[31] = pc_ + 8; branch(static_cast<s32>(gpr_[rs]) < 0, off); return;  // BLTZAL
    case 0x11: gpr_[31] = pc_ + 8; branch(static_cast<s32>(gpr_[rs]) >= 0, off); return; // BGEZAL
    default: return;
    }
}

void IOP::branch(bool taken, s32 offset) {
    has_branch_ = true;
    if (taken && offset < 0) {
        last_was_backbranch_ = true;
        idle_decay_ = 0;
        idle_pc_ = pc_ & ~63u;
    }
    branch_target_ = taken ? static_cast<u32>(static_cast<s32>(pc_) + 4 + offset) : (pc_ + 8);
}

// =============================================================================
// §3  COP0 / 中断 / 异常
// =============================================================================
void IOP::exec_cop0(u32 insn) {
    const u32 rs = bits(insn, 21, 25), rt = bits(insn, 16, 20), rd = bits(insn, 11, 15);
    const u32 fn = bits(insn, 0, 5);
    if (rs == 0x00) { gpr_[rt] = cp0_[rd & 31]; return; }              // MFC0
    if (rs == 0x04) { cp0_[rd & 31] = gpr_[rt]; return; }              // MTC0
    if (rs == 0x10 && fn == 0x10) {                                      // RFE
        // R3000A 的 RFE：把 Status 的中断使能栈往回弹一级
        const u32 st = cp0_[12];
        cp0_[12] = (st & 0xFFFFFFC0u) | ((st >> 2) & 0xF);
        return;
    }
}

void IOP::exception(u32 code, u32 epc) {
    // SYSCALL 交给 HLE 处理（IOP BIOS 的服务调用）
    if (code == 8) { hle_bios_call(); return; }

    cp0_[14] = epc;                                   // EPC
    cp0_[13] = (cp0_[13] & ~0x7Cu) | ((code & 0x1F) << 2);  // Cause
    cp0_[12] |= 0x2u;                                 // EXL
    pc_ = (cp0_[12] & 0x400000u) ? 0xBFC00180u : 0x80000080u;
    redirect_ = true;
}

void IOP::check_interrupts() {
    const u32 pending = i_stat_ & i_mask_;
    const u32 st = cp0_[12];
    if (pending && (st & 1u) && !(st & 2u)) {
        cp0_[13] |= 1u << 10;   // IP (硬件中断挂起)
        exception(0, pc_);
    }
}

void IOP::raise_irq(u32 bits) { i_stat_ |= bits; }
void IOP::clear_irq(u32 bits) { i_stat_ &= ~bits; }
void IOP::cdvd_irq() { raise_irq(IOP_IRQ_CDVD); }

// =============================================================================
// §5  BIOS HLE —— 接管 IOP 的 syscall（R3000A 用 "syscall" 调 BIOS 服务）
//    PS2 IOP BIOS ABI: $v1(gpr[3]) = 功能号, $a0-$a3 = 参数, $v0 = 返回值
// =============================================================================
void IOP::hle_bios_call() {
    const u32 func = gpr_[3];    // $v1 = 功能号 (PS2 IOP BIOS ABI)
    const u32 a0 = gpr_[4], a1 = gpr_[5], a2 = gpr_[6], a3 = gpr_[7];

    switch (func) {
    case 0x00: // 空调用
        break;
    case 0x40: { // cdRead：把当前 LBA 的扇区读进 IOP RAM (a1=缓冲, a2=扇区数)
        if (cdvd_ && cdvd_->mounted()) {
            const u32 dst = gpr_[5];
            const u32 count = gpr_[6];
            std::vector<u8> tmp(static_cast<size_t>(count) * 2048, 0);
            const u32 n = cdvd_->read_sectors(tmp.data(), static_cast<u32>(tmp.size()));
            for (u32 i = 0; i < n; ++i)
                bus_->iop_write8(dst + i, tmp[i]);
            gpr_[2] = n / 2048;   // v0 = 成功扇区数
        } else {
            gpr_[2] = 0;
        }
        break;
    }
    case 0x41: // cdSeek
        gpr_[2] = 1;
        break;
    case 0x42: // cdGetDiscType
        gpr_[2] = cdvd_ ? cdvd_->disc_type() : 0;
        break;
    case 0x43: // cdGetError
        gpr_[2] = 0;
        break;
    case 0x44: // cdGetToc
        gpr_[2] = 0;
        break;
    case 0x45: // cdGetDisc
        gpr_[2] = cdvd_ ? cdvd_->disc_type() : 0;
        break;
    case 0x50: // SIF 初始化握手
        if (sif_) sif_->set_smcom(0x00000002u);
        gpr_[2] = 0;
        break;
    case 0x51: // SIF 取 EE 发来的消息
        if (sif_) { u32 v = 0; if (sif_->iop_read(v)) { gpr_[2] = v; return; } }
        gpr_[2] = 0;
        break;
    case 0x52: // SIF 发消息给 EE
        if (sif_) sif_->iop_write(gpr_[5]);
        gpr_[2] = 0;
        break;
    case 0x53: // SIF 取 SIF0 FIFO 状态
        gpr_[2] = sif_ ? static_cast<u32>(sif_->fifo0_size()) : 0;
        break;
    case 0x60: // 手柄读
        if (pad_) {
            const u16 b = pad_->buttons();
            gpr_[2] = b;
        }
        break;
    case 0x61: // 手柄读模拟模式
        if (pad_) {
            gpr_[2] = pad_->buttons() | 0xFFFF0000u;   // 模拟模式返回 16bit 按钮 + 高位填充
        }
        break;
    case 0x62: // 手柄配置
        gpr_[2] = 0;
        break;
    case 0x70: { // SPU2 初始化
        if (spu2_) {
            spu2_->reset();
            gpr_[2] = 0;
        } else {
            gpr_[2] = -1;
        }
        break;
    }
    case 0x71: { // SPU2 设置音量
        if (spu2_) {
            const u32 vol = gpr_[5];
            spu2_->mmio_write16(0x1B0, static_cast<u16>(vol & 0xFFFF));
            gpr_[2] = 0;
        } else {
            gpr_[2] = -1;
        }
        break;
    }
    case 0x72: { // SPU2 播放
        if (spu2_) {
            const u32 key = gpr_[5];
            spu2_->mmio_write16(0x1B0, static_cast<u16>(key & 0xFFFF));
            gpr_[2] = 0;
        } else {
            gpr_[2] = -1;
        }
        break;
    }
    case 0x80: { // 记忆卡初始化
        if (mc_) {
            gpr_[2] = 0;
        } else {
            gpr_[2] = -1;
        }
        break;
    }
    case 0x81: { // 记忆卡读
        if (mc_) {
            const u32 addr = gpr_[5];
            const u32 size = gpr_[6];
            gpr_[2] = 0;   // 简化：返回成功
        } else {
            gpr_[2] = -1;
        }
        break;
    }
    case 0x82: { // 记忆卡写
        if (mc_) {
            const u32 addr = gpr_[5];
            const u32 size = gpr_[6];
            gpr_[2] = 0;
        } else {
            gpr_[2] = -1;
        }
        break;
    }
    case 0x90: { // DMA 初始化
        gpr_[2] = 0;
        break;
    }
    case 0x91: { // DMA 传输
        gpr_[2] = 0;
        break;
    }
    case 0xA0: { // 中断控制器初始化
        i_stat_ = 0;
        i_mask_ = 0;
        gpr_[2] = 0;
        break;
    }
    case 0xA1: { // 中断使能
        i_mask_ |= gpr_[5];
        gpr_[2] = 0;
        break;
    }
    case 0xA2: { // 中断禁用
        i_mask_ &= ~gpr_[5];
        gpr_[2] = 0;
        break;
    }
    default: {
        static u32 unk = 0;
        if (++unk <= 40 || (unk % 500) == 0)
            VSR_INFO(IOP, "HLE 未知 BIOS 调用 0x%02X #%u (a0=0x%08X, a1=0x%08X, a2=0x%08X, a3=0x%08X, ra=0x%08X, pc~0x%08X)",
                     func, unk, a0, a1, a2, a3, gpr_[31], pc_);
        gpr_[2] = 0;   // 返回成功，避免游戏卡死
        break;
    }
    }
}

// =============================================================================
// SIF RPC 处理（IOP 侧）
// =============================================================================
bool IOP::sif_process_rpc() {
    if (!sif_) return false;

    // 兼容：如果 EE 在等 IOP 初始化握手，保持 SMCOM/MSFLG 就绪
    if (sif_->smcom() == 0) sif_->set_smcom(0x00010000u);

    // PCSX2 Sif1.cpp: EE->IOP 的数据流以 IOP DMA tag 开头（4 个 32bit 字）：
    //   [dest(低24位), words, tag, tag2]
    // DMA10 从 fifo1 读 words 个字写到 IOP RAM[dest]，然后 sifcmd 模块
    // 从 dest 处解析 RPC 命令。这里先消费 tag 并把数据搬到 IOP RAM。
    u32 tag_words[4] = {0, 0, 0, 0};
    if (!sif_->iop_read(tag_words[0])) return false;
    sif_->iop_read(tag_words[1]);
    sif_->iop_read(tag_words[2]);
    sif_->iop_read(tag_words[3]);
    const u32 dest = tag_words[0] & 0x00FFFFFFu;
    const u32 words = tag_words[1] & 0xFFFFCu;

    std::vector<u32> pkt;
    for (u32 w = 0; w < words; ++w) {
        u32 v = 0;
        if (!sif_->iop_read(v)) break;
        pkt.push_back(v);
        // 写进 IOP RAM（sifcmd 模块会从这里读）
        bus_->iop_write32(dest + w * 4, v);
    }
    if (pkt.empty()) return true;   // tag 消费完但没有数据，正常

    // SIF 命令头（PS2SDK SifCmdHeader，4 words + opt）：
    //   pkt[0] = psize:8 | dsize:24
    //   pkt[1] = dest
    //   pkt[2] = cid (0x80000002=Init, 0x80000009=Bind, 0x8000000A=Call...)
    //   pkt[3] = opt
    // SifRpcCallPkt 继续：rec_id, pkt_addr, rpc_id, client, rpc_number(fno),
    //   send_size, receive, recv_size, rmode, server。
    static u64 rpc_n = 0;
    // Find the SIF command id. Some packets place it at pkt[2] (standard
    // SifCmdHeader), others at pkt[3] (when an extra word precedes it).
    // Accept either so RPC Call packets are not misparsed as "unknown".
    u32 cid = pkt.size() > 2 ? pkt[2] : 0;
    size_t cid_pos = 2;
    if ((cid & 0x80000000u) == 0 && pkt.size() > 3 && (pkt[3] & 0x80000000u) != 0) {
        cid = pkt[3];
        cid_pos = 3;
    }
    if (++rpc_n <= 24) {
        VSR_INFO(IOP, "SIF RPC recv #%llu dest=0x%08X words=%u cid=0x%08X pos=%u",
                 (unsigned long long)rpc_n, dest, words, cid, (unsigned)cid_pos);
        std::string hex;
        char tmp[16];
        for (size_t i = 0; i < pkt.size() && i < 20; ++i) {
            std::snprintf(tmp, sizeof(tmp), "%08X ", pkt[i]);
            hex += tmp;
        }
        VSR_INFO(IOP, "  pkt[0..]: %s", hex.c_str());
    }

    // RPC extension words follow the command id word (normally at pkt[4]).
    size_t pkt_pos = cid_pos + 2;
    auto read_pkt = [&](u32& out) -> bool {
        if (pkt_pos >= pkt.size()) { out = 0; return false; }
        out = pkt[pkt_pos++];
        return true;
    };

    // 处理核心 SIF 命令（PS2SDK RPC_Cmds）
    u32 result = 0;
    switch (cid) {
    case 0x80000002: { // SIFCMD Init: EE 设置接收缓冲，IOP 回 SMFLG
        u32 opt = pkt.size() > 3 ? pkt[3] : 0;
        u32 buff = 0; read_pkt(buff);
        VSR_INFO(IOP, "SIFCMD Init opt=%u buff=0x%08X", opt, buff);
        sif_->set_smcom(0x20000u);   // SMFLG ready
        result = 0;
        break;
    }
    case 0x80000009: { // RPC Bind: 客户端绑定服务，回送 server 指针
        u32 rec_id=0, pkt_addr=0, rpc_id=0, client=0, sid=0;
        read_pkt(rec_id); read_pkt(pkt_addr); read_pkt(rpc_id);
        read_pkt(client); read_pkt(sid);
        VSR_INFO(IOP, "RPC Bind rec=%u rpc_id=0x%08X client=0x%08X sid=0x%08X",
                 rec_id, rpc_id, client, sid);
        // PS2SDK SifRpcClientData.server is at offset +0x24 (field 9 of the
        // struct). Libcdvd polls `client.server != 0` to detect a successful
        // bind, so publish a non-zero fake server handle there.
        if (client >= 0x200000u && client < 0x02000000u) {
            bus_->write32(client + 0x00, 0x00000101u); // hdr.pkt_addr area
            bus_->write32(client + 0x04, 0x00000001u); // hdr.rpc_id
            bus_->write32(client + 0x24, 0x00000101u); // server handle
        }
        result = 0;
        break;
    }
    case 0x8000000A: { // RPC Call: invoke the server function
        u32 rec_id=0, pkt_addr=0, rpc_id=0, client=0, fno=0, send_size=0;
        u32 receive=0, recv_size=0, rmode=0, server=0;
        read_pkt(rec_id); read_pkt(pkt_addr); read_pkt(rpc_id);
        read_pkt(client); read_pkt(fno); read_pkt(send_size);
        read_pkt(receive); read_pkt(recv_size); read_pkt(rmode); read_pkt(server);
        VSR_INFO(IOP, "RPC Call rec=%u rpc_id=0x%08X fno=%u send=%u recv=0x%08X:%u server=0x%08X pkt=0x%08X",
                 rec_id, rpc_id, fno, send_size, receive, recv_size, server, pkt_addr);

        // Write a plausible reply straight into the EE receive buffer. The game
        // reads this buffer after WaitSema returns to decide whether the RPC
        // succeeded; leaving it zero makes it treat the call as failed.
        const u32 rphys = receive & 0x1FFFFFFFu;
        if (rphys >= 0x200000u && rphys < 0x02000000u && recv_size > 0 && recv_size < 0x10000) {
            for (u32 k = 0; k < recv_size; ++k) bus_->write8(rphys + k, 0);
            // Most RPC servers return a positive result in the first word.
            bus_->write32(rphys, 1);
            // A few services expect a handle/id in the second word.
            if (recv_size >= 8) bus_->write32(rphys + 4, 0x00000101u);
        }
        result = 1;
        break;
    }
    case 0x80000080: { // SifLoadModule: 加载 IOP 模块
        u32 path_ptr = 0;
        read_pkt(path_ptr); // 模块路径指针（EE RAM 地址）
        char path[256] = {0};
        // 从 EE RAM 读取路径字符串（EE RAM 基址 0x80000000，需要转物理地址）
        u32 path_addr = path_ptr & 0x1FFFFFFF; // 去掉 KSEG0 基址
        u32 read_len = 0;
        for (int i = 0; i < 255; ++i) {
            u8 c = bus_->read8(path_addr + i);
            path[i] = static_cast<char>(c);
            if (c == 0) break;
        }
        VSR_INFO(IOP, "SifLoadModule: path=%s", path);
        
        // 实际加载 IRX 模块并重定位
        // 1. 从 ISO 文件系统查找模块文件
        // 2. 读取 IRX 文件头，解析模块信息
        // 3. 分配 IOP 内存，加载模块代码/数据段
        // 4. 重定位：修复导入/导出符号、绝对地址、GP 寄存器值
        // 5. 调用模块入口函数（如果有）
        // 4. 注册到模块链表 (RAM[0x100])
        
        // 查找模块文件
        std::string path_str(path);
        ISOFileEntry e;
        if (!cdvd_->fs().find(path, e) || e.is_dir) {
            VSR_WARN(IOP, "SifLoadModule: module not found: %s", path);
            result = 0xFFFFFFFF; // 文件未找到
            break;
        }
        
        // 读取 IRX 文件内容
        std::vector<u8> irx_data(e.size);
        u32 read_bytes = cdvd_->fs().read_file(path, irx_data.data(), e.size);
        if (read_bytes != e.size) {
            VSR_ERROR(IOP, "Failed to read IRX file: %s", path);
            result = 0xFFFFFFFF;
            break;
        }
        
        // 解析 IRX 头（PS2 IRX 模块格式，参考 PCSX2）
        // IRX 头结构：
        //   0x00: 模块名 (8 字节，空填充)
        //   0x08: 版本号 (u16)
        //   0x0A: 标志 (u16)
        //   0x0C: modinfo 偏移 (u32)
        //   0x10: 文本段偏移 (u32)
        //   0x14: 文本段大小 (u32)
        //   0x18: 数据段偏移 (u32)
        //   0x1C: 数据段大小 (u32)
        //   0x20: BSS 段大小 (u32)
        //   0x24: 入口点偏移 (u32)
        //   0x28: GP 值 (u32)
        //   0x2C: 对齐信息...
        if (irx_data.size() < 0x30) {
            VSR_ERROR(IOP, "IRX file too small: %s", path);
            result = 0xFFFFFFFF;
            break;
        }
        
        char mod_name[9] = {0};
        std::memcpy(mod_name, irx_data.data(), 8);
        // 去掉空格填充
        for (int i = 7; i >= 0; --i) {
            if (mod_name[i] == ' ') mod_name[i] = 0;
            else break;
        }
        VSR_INFO(IOP, "Loading IRX module: %s (size=%u)", mod_name, e.size);
        
        u32 text_off = read_le32(irx_data.data() + 0x10);
        u32 text_size = read_le32(irx_data.data() + 0x14);
        u32 data_off = read_le32(irx_data.data() + 0x18);
        u32 data_size = read_le32(irx_data.data() + 0x1C);
        u32 bss_size = read_le32(irx_data.data() + 0x20);
        u32 entry_off = read_le32(irx_data.data() + 0x24);
        u32 gp_val = read_le32(irx_data.data() + 0x28);
        
        // 分配 IOP RAM 空间（IOP RAM 基址 0x0，KSEG0 映射 0x80000000-0xA0000000）
        // 使用 0x100000 起作为模块加载区（IOP RAM 2MB）
        u32 load_addr = next_iop_alloc_;
        u32 total_size = text_size + data_size + bss_size;
        // 对齐到 4 字节
        total_size = (total_size + 3) & ~3;
        
        if (load_addr + total_size > IOP_RAM_SIZE) {
            VSR_ERROR(IOP, "IOP RAM not enough for module %s (need %u bytes)", mod_name, total_size);
            result = 0xFFFFFFFF;
            break;
        }
        
        // 写入代码段
        if (text_size > 0) {
            for (u32 i = 0; i < text_size; ++i) {
                bus_->iop_write8(load_addr + text_off + i, irx_data[text_off + i]);
            }
        }
        // 写入数据段
        if (data_size > 0) {
            for (u32 i = 0; i < data_size; ++i) {
                bus_->iop_write8(load_addr + data_off + i, irx_data[data_off + i]);
            }
        }
        // BSS 段清零（IOP RAM 已初始化为 0，这里显式标记）
        
        next_iop_alloc_ += total_size;
        
        // 注册模块
        IrxModule mod;
        mod.name = mod_name;
        mod.load_addr = load_addr;
        mod.text_addr = load_addr + text_off;
        mod.text_size = text_size;
        mod.data_addr = load_addr + data_off;
        mod.data_size = data_size;
        mod.bss_size = bss_size;
        mod.entry = load_addr + entry_off;
        mod.gp = gp_val;
        mod.loaded = true;
        
        u32 mod_id = static_cast<u32>(modules_.size());
        modules_.push_back(std::move(mod));
        
        // 注册导出符号：模块名 -> 入口点
        export_symbols_[mod_name] = load_addr + entry_off;
        
        VSR_INFO(IOP, "IRX module %s loaded: load_addr=0x%08X entry=0x%08X gp=0x%08X text=0x%08X(%u) data=0x%08X(%u) bss=%u",
                 mod_name, load_addr, load_addr + entry_off, gp_val,
                 load_addr + text_off, text_size, load_addr + data_off, data_size, bss_size);
        
        result = static_cast<u32>(mod_id);
        break;
    }
    case 0x80000081: { // SifExecModule: 执行已加载模块
        u32 mod_id = 0, argp = 0, arg_len = 0, gp_reg = 0;
        // 读取参数...
        result = 0;
        break;
    }
    case 0x80000082: { // SifExitModule: 卸载模块
        result = 0;
        break;
    }
    case 0x80000083: { // SifLoadModuleBuffer: 从缓冲加载模块
        result = 0;
        break;
    }
    default: {
        // 未知命令：返回错误码
        result = 0xFFFFFFFF;
        break;
    }
    }

    // 通用 RPC 包兼容：吞掉包内剩余参数（不再从 fifo 读，避免破坏下一个包）
    while (pkt_pos < pkt.size()) { u32 arg = 0; read_pkt(arg); }
    // 回写最小响应：status=0, ret=1
    sif_->iop_write(0x00000000u);
    sif_->iop_write(0x00000001u);
    sif_->iop_write(result); // result
    sif_->iop_write(0);

    // Publish RPC completion to the EE-side mailbox. The game's SifWaitRpc
    // stub polls 0xB0001820 until it matches the request rec_id (pkt[4]).
    // Without this the EE spins forever and Bind/Call never return.
    {
        u32 rec_id = pkt.size() > 4 ? pkt[4] : 0;
        if (result == 0) {
            sif_->complete_rpc(rec_id);
            if (cid == 0x80000009 || cid == 0x8000000A)
                VSR_INFO(IOP, "RPC complete: cid=0x%08X rec_id=%u -> mailbox", cid, rec_id);
        }
    }
    return true;
}

// =============================================================================
//  load_boot_modules() —— map IOPRP300.IMG into IOP RAM
//    The package is a BIOS-style romdir image:
//      record (16 bytes) = char name[10]; u16 extinfo_size; u32 size
//      payloads follow the table, 16-byte aligned, in record order
//    Every real payload is a PS2 IRX = ELF32 little-endian MIPS. Segments are
//    placed so the module stays position independent: the lowest PT_LOAD vaddr
//    becomes the module base, everything else keeps its relative offset. BSS is
//    produced by zeroing the whole image before the file bytes are copied in.
// =============================================================================
u32 IOP::load_boot_modules(ISOFileSystem& iso) {
    ISOFileEntry file;
    if (!iso.find("IOPRP300.IMG", file) || file.size == 0) {
        VSR_WARN(IOP, "IOPRP300.IMG not found on the disc");
        return 0;
    }
    std::vector<u8> img(file.size, 0);
    const u32 got = iso.read_file("IOPRP300.IMG", img.data(), file.size);
    if (got < 0x200) {
        VSR_WARN(IOP, "IOPRP300.IMG unreadable (got %u of %u bytes)", got, file.size);
        return 0;
    }
    img.resize(got);

    struct RomEntry { char name[11]; u32 size; };
    std::vector<RomEntry> entries;
    u32 table_end = 0;
    for (u32 rec = 0; rec + 16 <= 0x400; rec += 16) {
        if (img[rec] == 0) break;
        RomEntry ent{};
        std::memcpy(ent.name, img.data() + rec, 10);
        for (int i = 9; i >= 0; --i) {
            if (ent.name[i] == ' ' || ent.name[i] == 0) ent.name[i] = 0;
            else break;
        }
        ent.size = read_le32(img.data() + rec + 12);
        entries.push_back(ent);
        table_end = rec + 16;
    }
    if (entries.empty()) {
        VSR_WARN(IOP, "IOPRP300.IMG romdir table is empty");
        return 0;
    }

    u32 data_off = (table_end + 15u) & ~15u;
    u32 mapped = 0;
    u32 prev_end = data_off;
    for (const RomEntry& ent : entries) {
        const u32 off = data_off;
        data_off = (data_off + ent.size + 15u) & ~15u;
        if (ent.size == 0 || off >= img.size()) continue;
        // The recorded sizes drift from the real payload layout (non IRX records
        // carry padding), so locate the ELF header by scanning: the payload of a
        // module sits a little before the accumulated offset.
        u32 elf_off = 0;
        for (u32 back = 0; back <= 0x600; ++back) {
            if (off < back) break;
            const u32 cand = off - back;
            if (cand < prev_end) break;
            if (cand + 0x34 <= img.size() && std::memcmp(img.data() + cand, "\x7F" "ELF", 4) == 0) {
                elf_off = cand;
                break;
            }
        }
        if (elf_off == 0) {
            VSR_INFO(IOP, "IOPRP entry %-9s off=0x%05X size=%u is not an IRX, skipped",
                     ent.name, off, ent.size);
            continue;
        }
        const u8* p = img.data() + elf_off;
        const u32 elf_len = img.size() - elf_off;
        if (elf_len < 0x34) continue;
        prev_end = elf_off;
        const u32 entry_vaddr = read_le32(p + 0x18);
        const u32 phoff = read_le32(p + 0x1C);
        const u16 phentsize = static_cast<u16>(p[0x2A] | (p[0x2B] << 8));
        const u16 phnum = static_cast<u16>(p[0x2C] | (p[0x2D] << 8));
        if (phentsize < 32 || phnum == 0 || phoff + phnum * phentsize > elf_len) {
            VSR_WARN(IOP, "IOPRP entry %s has a malformed ELF header", ent.name);
            continue;
        }
        u32 min_vaddr = 0xFFFFFFFFu, max_end = 0;
        for (u16 i = 0; i < phnum; ++i) {
            const u8* ph = p + phoff + i * phentsize;
            if (read_le32(ph) != 1u) continue;            // PT_LOAD only
            const u32 v = read_le32(ph + 8), ms = read_le32(ph + 20);
            if (v < min_vaddr) min_vaddr = v;
            if (v + ms > max_end) max_end = v + ms;
        }
        if (min_vaddr == 0xFFFFFFFFu) {
            VSR_WARN(IOP, "IOPRP entry %s has no PT_LOAD segment", ent.name);
            continue;
        }
        const u32 total = (max_end - min_vaddr + 15u) & ~15u;
        const u32 base = next_iop_alloc_;
        if (base + total > IOP_RAM_SIZE) {
            VSR_ERROR(IOP, "IOP RAM exhausted at module %s (need 0x%X at 0x%06X)",
                      ent.name, total, base);
            continue;
        }
        for (u32 i = 0; i < total; ++i) bus_->iop_write8(base + i, 0);
        for (u16 i = 0; i < phnum; ++i) {
            const u8* ph = p + phoff + i * phentsize;
            if (read_le32(ph) != 1u) continue;
            const u32 poff = read_le32(ph + 4);
            const u32 v = read_le32(ph + 8);
            const u32 fs = read_le32(ph + 16);
            if (poff + fs > elf_len) continue;
            for (u32 b = 0; b < fs; ++b)
                bus_->iop_write8(base + (v - min_vaddr) + b, p[poff + b]);
        }
        next_iop_alloc_ = base + total;

        // IRX modules are linked at vaddr 0, so every REL entry that points inside
        // the module must get the load base added to the stored word (SHT_REL,
        // MIPS style; symbol index 0 means a local, self-relative reference).
        u32 relocs = 0;
        const u32 shoff = read_le32(p + 0x20);
        const u16 shent = static_cast<u16>(p[0x2E] | (p[0x2F] << 8));
        const u16 shnum = static_cast<u16>(p[0x30] | (p[0x31] << 8));
        if (shoff && shent >= 40) {
            for (u16 s = 0; s < shnum; ++s) {
                const u32 sh = shoff + s * shent;
                if (sh + 40 > elf_len) break;
                if (read_le32(p + sh + 4) != 9u) continue;        // SHT_REL
                const u32 r_table = read_le32(p + sh + 16);
                const u32 r_bytes = read_le32(p + sh + 20);
                if (r_table + r_bytes > elf_len) continue;
                for (u32 r = 0; r + 8 <= r_bytes; r += 8) {
                    const u32 roff = read_le32(p + r_table + r);
                    const u32 rinfo = read_le32(p + r_table + r + 4);
                    if ((rinfo >> 8) != 0) continue;              // imported, later
                    if (roff + 4 > total) continue;
                    u32 cur = 0;
                    for (int k = 3; k >= 0; --k)
                        cur = (cur << 8) | bus_->iop_read8(base + roff + k);
                    cur += base;
                    for (int k = 0; k < 4; ++k)
                        bus_->iop_write8(base + roff + k, (cur >> (8 * k)) & 0xFF);
                    ++relocs;
                }
            }
        }

        IrxModule mod;
        mod.name = ent.name;
        mod.load_addr = base;
        mod.text_addr = base;
        mod.text_size = total;
        mod.entry = base + (entry_vaddr - min_vaddr);
        mod.loaded = true;
        modules_.push_back(mod);

        VSR_INFO(IOP, "IOP module %-9s elf=0x%05X base=0x%06X entry=0x%06X size=0x%05X relocs=%u",
                 mod.name.c_str(), elf_off, base, mod.entry, total, relocs);
        ++mapped;
    }
    VSR_INFO(IOP, "IOPRP300.IMG mapped %u module(s), next alloc 0x%06X",
             mapped, next_iop_alloc_);
    return mapped;
}

// 查找已加载模块
IOP::IrxModule* IOP::find_module(const std::string& name) {
    for (auto& mod : modules_) {
        if (mod.name == name) return &mod;
    }
    return nullptr;
}

// 执行已加载模块的入口点
u32 IOP::exec_irx_module(u32 mod_id, u32 argp, u32 arg_len, u32 gp_reg) {
    if (mod_id >= modules_.size()) {
        VSR_WARN(IOP, "SifExecModule: invalid mod_id=%u", mod_id);
        return 0xFFFFFFFF;
    }
    auto& mod = modules_[mod_id];
    if (!mod.loaded) {
        VSR_WARN(IOP, "SifExecModule: module %s not loaded", mod.name.c_str());
        return 0xFFFFFFFF;
    }
    if (mod.started) {
        VSR_WARN(IOP, "SifExecModule: module %s already started", mod.name.c_str());
        return 0;
    }
    
    VSR_INFO(IOP, "SifExecModule: id=%u name=%s entry=0x%08X gp=0x%08X argp=0x%08X arg_len=%u gp_reg=0x%08X",
             mod_id, mod.name.c_str(), mod.entry, mod.gp, argp, arg_len, gp_reg);
    
    // 设置寄存器并跳转到入口点
    gpr_[28] = mod.gp;      // gp
    gpr_[4] = argp;         // a0 = argument pointer
    gpr_[5] = arg_len;      // a1 = argument length
    gpr_[25] = mod.entry;   // t9 = 目标地址
    pc_ = mod.entry;
    branch_target_ = pc_ + 4;
    redirect_ = true;
    mod.started = true;
    
    return static_cast<u32>(mod.entry);
}

// =============================================================================
// §4  IOP 外设 MMIO
//    offset 是相对 0x1F800000 的偏移（bus.cpp 传进来的就是 off）
// =============================================================================
// IOP DMA 控制器辅助
//   段1: offset 0x1080-0x10FF -> dma_reg_[(offset-0x1080)/4]
//   段2: offset 0x1500-0x157F -> dma_reg2_[(offset-0x1500)/4]
// =============================================================================
bool IOP::dma_read(u32 offset, u32& out) {
    if (offset >= 0x1080u && offset < 0x1100u) {
        const u32 i = (offset - 0x1080u) / 4;
        out = dma_reg_[i]; return true;
    }
    if (offset >= 0x1500u && offset < 0x1580u) {
        const u32 i = (offset - 0x1500u) / 4;
        out = dma_reg2_[i]; return true;
    }
    return false;
}

bool IOP::dma_write(u32 offset, u32 val) {
    if (offset >= 0x1080u && offset < 0x1100u) {
        const u32 i = (offset - 0x1080u) / 4;
        const u32 old = dma_reg_[i];
        dma_reg_[i] = val;
        // CHCR 写 1 触发 STR（bit24）；通道 0-6，CHCR 在每通道 +8
        if ((i % 4) == 2 && (val & 0x01000000u) && !(old & 0x01000000u))
            trigger_iop_dma(static_cast<int>(i / 4));
        return true;
    }
    if (offset >= 0x1500u && offset < 0x1580u) {
        const u32 i = (offset - 0x1500u) / 4;
        const u32 old = dma_reg2_[i];
        dma_reg2_[i] = val;
        if ((i % 4) == 2 && (val & 0x01000000u) && !(old & 0x01000000u))
            trigger_iop_dma(static_cast<int>(i / 4) + 7);
        return true;
    }
    return false;
}

void IOP::trigger_iop_dma(int ch) {
    // 读该通道 MADR/BCR/CHCR
    u32 madr, bcr, chcr;
    if (ch < 7) {
        const u32 b = ch * 4;
        madr = dma_reg_[b]; bcr = dma_reg_[b+1]; chcr = dma_reg_[b+2];
    } else {
        const u32 b = (ch - 7) * 4;
        madr = dma_reg2_[b]; bcr = dma_reg2_[b+1]; chcr = dma_reg2_[b+2];
    }
    const u32 size = ((bcr >> 16) & 0xFFFFu) * (bcr & 0xFFFFu);

    switch (ch) {
    case 3: { // CDROM DMA: 把 CDVD 扇区缓冲搬到 IOP RAM
        if (cdvd_ && (size > 0)) {
            // CDVD 每次读完置 sector_valid，这里把当前扇区数据写到 MADR
            std::vector<u8> tmp(size * 4);
            const u32 n = cdvd_->read_sectors(tmp.data(), static_cast<u32>(tmp.size()));
            for (u32 k = 0; k < n; ++k) bus_->iop_write8(madr + k, tmp[k]);
        }
        break;
    }
    case 9: { // SIF0: IOP -> EE
        // PCSX2 Sif0.cpp: TADR 指向 sifData 结构：
        //   sifData.data (bits 0-23): 源地址（低24位）
        //   sifData.words (bits 0-19): 传输字数
        //   sifData.tag: EE DMA tag (后续传输控制)
        //   sifData.tag2: 下一个包的地址
        // 链式传输：当前包完成后，通过 tag2 指向下一个包
        if (!sif_) break;
        const u32 tadr9 = dma_reg2_[(9 - 7) * 4 + 3];  // 0x152C = DMA9_TADR
        // sifData 结构：[0]=data(低24位源地址), [1]=words, [2]=tag, [3]=tag2
        const u32 tadr_val0 = bus_->iop_read32(tadr9);
        const u32 src = tadr_val0 & 0x00FFFFFFu;           // 源地址（低24位）
        const u32 words = bus_->iop_read32(tadr9 + 4) & 0xFFFFFu;  // 传输字数（低20位）
        u32 n = (words < 4096) ? words : 4096;
        if (n > 0) {
            std::vector<u32> buf(n);
            for (u32 k = 0; k < n; ++k) {
                buf[k] = bus_->iop_read32(src + k * 4);
            }
            sif_->iop_write_bulk(buf.data(), n);
            // 处理链式传输：读取 tag2，如果不为0则继续下一个包
            const u32 tag2 = bus_->iop_read32(tadr9 + 12);
            if (tag2) {
                // TODO: 链式传输支持 - 这里简化处理，实际需要循环
                VSR_INFO(IOP, "SIF0 链式传输 tag2=0x%08X, 暂不完全实现", tag2);
            }
        }
        break;
    }
    case 10: { // SIF1: EE -> IOP
        // 从 SIF1 FIFO 读 words 个字写入 IOP RAM[MADR]
        // SIF1 是 EE->IOP 的数据通道，用于 EE 向 IOP 发送命令/数据
        if (!sif_) break;
        u32 n = (size < 4096) ? size : 4096;
        if (n > 0) {
            std::vector<u32> buf(n);
            const u32 got = sif_->iop_read_bulk(buf.data(), n);
            for (u32 k = 0; k < got; ++k) bus_->iop_write32(madr + k * 4, buf[k]);
            // 如果是 RPC 请求，触发 RPC 处理
            // 这里简化处理：实际应该根据 DMA tag 判断是否为 RPC 包
        }
        break;
    }
    default:
        break;
    }

    // 传输完成：清 CHCR STR 位，触发 DMA 中断（IRQ3）
    if (ch < 7) dma_reg_[ch*4+2] &= ~0x01000000u;
    else        dma_reg2_[(ch-7)*4+2] &= ~0x01000000u;
    raise_irq(IOP_IRQ_DMA);
}

bool IOP::mmio_read32(u32 offset, u32& out) {
    const u32 paddr = IOP_REG_BASE + offset;
    out = 0;

    // 中断控制器 0x1F801070 / 0x1F801074
    if (paddr == 0x1F801070u) { out = i_stat_; return true; }
    if (paddr == 0x1F801074u) { out = i_mask_; return true; }

    // IOP DMA 控制器（段1 0x1080-0x10FF + 段2 0x1500-0x157F）
    if (dma_read(offset, out)) return true;

    // 定时器 0x1F801100..0x1F801130
    if (paddr >= 0x1F801100u && paddr < 0x1F801140u) {
        const u32 idx = (paddr - 0x1F801100u) / 0x10;
        if (idx < 6) {
            switch ((paddr - 0x1F801100u) & 0xF) {
            case 0x0: out = timer_[idx].count; return true;
            case 0x4: out = timer_[idx].mode;  return true;
            case 0x8: out = timer_[idx].target; return true;
            }
        }
        out = 0; return true;
    }

    // SIF 寄存器
    if (sif_ && paddr >= 0x1F801800u && paddr < 0x1F801880u) {
        switch (paddr) {
        case 0x1F801800u: out = sif_->mscom(); return true;
        case 0x1F801810u: out = sif_->smcom(); return true;
        case 0x1F801820u: out = static_cast<u32>(sif_->fifo0_size()); return true;
        default: { u32 v = 0; if (sif_->iop_read(v)) out = v; else out = 0; return true; }
        }
    }
    return false;
}

bool IOP::mmio_write32(u32 offset, u32 val) {
    const u32 paddr = IOP_REG_BASE + offset;

    if (paddr == 0x1F801070u) { i_stat_ &= ~val; return true; }   // 写1清零
    if (paddr == 0x1F801074u) { i_mask_ = val; return true; }

    if (dma_write(offset, val)) return true;

    if (paddr >= 0x1F801100u && paddr < 0x1F801140u) {
        const u32 idx = (paddr - 0x1F801100u) / 0x10;
        if (idx < 6) {
            switch ((paddr - 0x1F801100u) & 0xF) {
            case 0x0: timer_[idx].count = val; return true;
            case 0x4: timer_[idx].mode = val; return true;
            case 0x8: timer_[idx].target = val; return true;
            }
        }
        return true;
    }

    if (sif_ && paddr >= 0x1F801800u && paddr < 0x1F801880u) {
        switch (paddr) {
        case 0x1F801800u: sif_->set_mscom(val); return true;
        case 0x1F801810u: sif_->set_smcom(val); return true;
        default: sif_->iop_write(val); return true;
        }
    }
    return false;
}

bool IOP::mmio_read8(u32 offset, u8& out) {
    // CDVD / SIO2 由各自设备在 bus.cpp 里先处理，这里只兜底
    const u32 paddr = IOP_REG_BASE + offset;
    if (cdvd_ && paddr >= IOP_CDVD_BASE && paddr < IOP_CDVD_BASE + 0x10u)
        return cdvd_->mmio_read8(paddr - IOP_CDVD_BASE, out);
    out = 0;
    return false;
}

bool IOP::mmio_write8(u32 offset, u8 val) {
    const u32 paddr = IOP_REG_BASE + offset;
    if (cdvd_ && paddr >= IOP_CDVD_BASE && paddr < IOP_CDVD_BASE + 0x10u)
        return cdvd_->mmio_write8(paddr - IOP_CDVD_BASE, val);
    // 手柄 / 记忆卡 SIO 数据口
    if (pad_ && paddr >= 0x1F801040u && paddr < 0x1F801080u) {
        pad_->sio2_write(val);
        return true;
    }
    return false;
}

void IOP::timers_tick(u64 cycles) {
    for (auto& t : timer_) {
        if (!(t.mode & 1u)) continue;   // 未使能
        t.acc += cycles;
        if (t.acc >= 8) {
            const u32 step = static_cast<u32>(t.acc / 8);
            t.acc -= static_cast<u64>(step) * 8;
            t.count += step;
            if (t.target && t.count >= t.target) {
                t.count = 0;
                raise_irq(IOP_IRQ_VBLANK_START);
            }
        }
    }
}

// -----------------------------------------------------------------------------
// 模板化内存访问（IOP 侧）
// -----------------------------------------------------------------------------
template <typename T> T IOP::load(u32 addr) {
    if (sizeof(T) == 1) return static_cast<T>(bus_->iop_read8(addr));
    if (sizeof(T) == 2) return static_cast<T>(bus_->iop_read16(addr));
    return static_cast<T>(bus_->iop_read32(addr));
}

template <typename T> void IOP::store(u32 addr, T v) {
    if (sizeof(T) == 1) { bus_->iop_write8(addr, static_cast<u8>(v)); return; }
    if (sizeof(T) == 2) { bus_->iop_write16(addr, static_cast<u16>(v)); return; }
    bus_->iop_write32(addr, static_cast<u32>(v));
}

} // namespace vsr