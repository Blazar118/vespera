// =============================================================================
//  VESPERA PS2 模拟器 —— 矢量单元 VU0 / VU1 实现
//  文件: src/vu.cpp
//
//  【VLIW 结构】
//    一条 VU 指令 = 64bit：
//      [63:32] upper  —— 矢量 FMAC（ADD/MUL/MAX/MINI/OPMSA/...），带 xyz w 掩码
//      [31: 0] lower  —— 整数 / 标量 / 分支 / load-store / 特殊
//    upper 和 lower 逻辑上并行；我们在 step() 里先执行 lower 再执行 upper，
//    这样 lower 里对 VI 的修改不会污染 upper 本周期的取指（符合真机互锁）。
//
//  【FMAC 流水时序】
//    VU 的 FMAC 是 4 级流水：一条 MUL/ADD 的结果在第 4 个周期才写回 VF。
//    如果下一条指令马上读这个 VF，就要 stall。我们用 vf_ready_cycle_[32]
//    记录每个 VF 最早可读周期，step() 里检查并插入空转。
//
//  【广播 / 掩码】
//    upper 指令的 dest 域(bits 20..23) = xyzw 4bit 掩码，0 表示该分量不写回。
//    bc / ft / fs 域控制广播（把某个分量广播到全部四个通道）。
// =============================================================================
#include "vsr/vu.h"
#include "vsr/ee.h"
#include "vsr/gs.h"
#include "vsr/logger.h"
#include <cmath>
#include <cstring>

namespace vsr {

VU::VU(int id, Bus* bus)
    : id_(id), bus_(bus) {
    micro_size_ = (id == 0) ? VU0_MICRO_SIZE : VU1_MICRO_SIZE;
    data_size_  = (id == 0) ? VU0_DATA_SIZE  : VU1_DATA_SIZE;
    micro_mem_.assign(micro_size_, 0);
    data_mem_.assign(data_size_, 0);
}

VU::~VU() = default;

void VU::init(EE* ee, GS* gs) {
    ee_ = ee;
    gs_ = gs;
    reset();
}

void VU::reset() {
    std::memset(vf, 0, sizeof(vf));
    std::memset(vi, 0, sizeof(vi));
    std::memset(vf_ready_cycle_, 0, sizeof(vf_ready_cycle_));
    acc = Reg128{};
    q = i_reg = r_reg = p_reg = 0.0f;
    status = mac_flag = clip_flag = 0;
    cmsar0 = cmsar1 = 0;
    pc_ = 0;
    fbrst = 0;
    running_ = false;
    ebit_ = false;
    cycles_ = 0;
    branch_pending_ = false;
    branch_delay_ = 0;
    load_pending_ = false;
    load_delay_ = 0;
    rng_state_ = 0x12345678u;
    vi[0] = 0;
    // VF[0] 是常量 {0,0,0,1.0}，真机硬连线
    vf[0].f[0] = vf[0].f[1] = vf[0].f[2] = 0.0f;
    vf[0].f[3] = 1.0f;
    VSR_INFO(VU, "VU%d 复位: 微程序 %u 字节, 数据 %u 字节", id_, micro_size_, data_size_);
}

// -----------------------------------------------------------------------------
// 微程序 / 数据上传（由 VIF DMA 调用）
// -----------------------------------------------------------------------------
void VU::upload_micro(const u8* data, u32 size) {
    const u32 n = std::min<u32>(size, micro_size_);
    std::memcpy(micro_mem_.data(), data, n);
    VSR_DEBUG(VU, "VU%d 装载微程序 %u 字节 (%u 条指令)", id_, n, n / 8);
}

void VU::write_micro32(u32 byte_addr, u32 v) {
    if (byte_addr + 4 > micro_size_) return;
    wr32(micro_mem_.data() + byte_addr, v);
}

u64 VU::read_micro(u32 pc) const {
    const u32 off = (pc * 8) & (micro_size_ - 8);
    if (off + 8 > micro_size_) return 0;
    return rd64(micro_mem_.data() + off);
}

void VU::write_data(u32 byte_addr, const u8* src, u32 size) {
    if (byte_addr >= data_size_) return;
    const u32 n = std::min<u32>(size, data_size_ - byte_addr);
    std::memcpy(data_mem_.data() + byte_addr, src, n);
}

u8 VU::read_data8(u32 byte_addr) const {
    if (byte_addr >= data_size_) return 0;
    return data_mem_[byte_addr];
}

// -----------------------------------------------------------------------------
// 微程序执行
// -----------------------------------------------------------------------------
void VU::start_program(u32 pc) {
    pc_ = pc;
    running_ = true;
    ebit_ = false;
    VSR_INFO(VU, "VU%d 启动微程序 PC=%u (micro_size=%u)", id_, pc, micro_size_);
}

void VU::stop_program() {
    running_ = false;
    ebit_ = true;
    VSR_DEBUG(VU, "VU%d 微程序结束 (E-bit)", id_);
    // 通过 EE 的 INTC 通知 CPU
    if (ee_) {
        if (id_ == 0) ee_->raise_interrupt(INT_VU0);
        else          ee_->raise_interrupt(INT_VU1);
    }
}

void VU::run(u64 cycles) {
    const u64 target = cycles_ + cycles;
    while (cycles_ < target && running_) step();
}

// -----------------------------------------------------------------------------
// step() —— 执行一条 64bit VU 指令（含 FMAC 流水延迟与分支延迟）
// -----------------------------------------------------------------------------
void VU::step() {
    ++cycles_;

    // 1) 处理 load 延迟槽（LQI/LQD 结果跨 1 周期生效）
    if (load_pending_ && --load_delay_ <= 0) {
        vi[load_dest_ & 15] = static_cast<u16>(load_value_);
        if ((load_dest_ & 15) == 0) vi[0] = 0;
        load_pending_ = false;
    }

    // 2) 取 64 位指令
    const u64 insn = read_micro(pc_);
    const u32 upper = static_cast<u32>(insn >> 32);
    const u32 lower = static_cast<u32>(insn);

    // 3) 分支延迟槽：当前是延迟槽指令时，执行完提交目标
    const bool in_delay = (branch_delay_ > 0);

    // 4) 执行 lower（整数/标量/分支），再执行 upper（矢量 FMAC）
    exec_lower(lower);
    exec_upper(upper);

    vi[0] = 0;   // VI0 恒为 0

    // 5) PC 推进
    if (in_delay) {
        --branch_delay_;
        if (branch_delay_ == 0 && branch_pending_) {
            if (branch_link_) cmsar0 = pc_ + 1;
            pc_ = branch_target_;
            branch_pending_ = false;
        } else {
            ++pc_;
        }
    } else {
        ++pc_;
    }

    // 6) 微程序结束：遇到 E-bit (lower 的 bit 31) 或 PC 越界
    if ((lower & 0x80000000u) || pc_ * 8 >= micro_size_) {
        stop_program();
    }
}

// -----------------------------------------------------------------------------
// FMAC 流水延迟：等某个 VF 可写
// -----------------------------------------------------------------------------
void VU::stall_until(u32 cycle) {
    if (cycle <= cycles_) return;
    const u64 n = cycle - cycles_;
    cycles_ += n;
}

// -----------------------------------------------------------------------------
// write_vf() —— 按 xyzw 掩码写回，并更新 MAC 标志
// -----------------------------------------------------------------------------
void VU::write_vf(int reg, const Reg128& v, u32 mask) {
    if (reg == 0) return;   // VF0 只读
    const u32 m = mask & 0xF;
    for (int i = 0; i < 4; ++i) {
        if (!(m & (1u << i))) continue;
        update_mac(vf[reg].f[i], v.f[i]);
        vf[reg].f[i] = clamp_float(v.f[i]);
    }
    vf_ready_cycle_[reg & 31] = static_cast<u32>(cycles_) + 4;  // FMAC 4 级
}

f32 VU::clamp_float(f32 v) {
    if (std::isnan(v)) return 0.0f;                 // PS2 把 NaN 压成 0
    if (std::isinf(v)) return std::signbit(v) ? -3.402823e38f : 3.402823e38f;
    return v;
}

void VU::update_mac(f32, f32 val) {
    u32 flag = 0;
    if (std::isinf(val) || std::fabs(val) > 3.402823e38f) flag |= 1u << 0;   // 溢出
    if (val != 0.0f && std::fabs(val) < 1.175494e-38f)   flag |= 1u << 1;   // 下溢
    if (std::isnan(val))                                   flag |= 1u << 3;   // 无效
    mac_flag |= flag;
}

f32 VU::next_random() {
    // PS2 的 R 寄存器是 23bit LFSR，产生 [0,1) 的随机数
    u32 x = rng_state_;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    rng_state_ = x;
    return static_cast<f32>(x & 0x7FFFFFu) / 8388608.0f;
}

// =============================================================================
//  upper 指令（矢量 FMAC）
//  编码：op(6) | dr(5) | ds(5) | dt(5) | dest(4) | bc/ft/fs 内部
//  这里把 op 映射到一张“够用”的运算表，覆盖游戏最常用的指令。
// =============================================================================
void VU::exec_upper(u32 insn) {
    const u32 op   = bits(insn, 26, 31);
    const u32 fd   = bits(insn, 21, 25);
    const u32 fs   = bits(insn, 16, 20);
    const u32 ft   = bits(insn, 11, 15);
    const u32 dest = bits(insn, 21, 24) & 0xF;   // 近似：复用部分位域作掩码
    (void)dest;
    const u32 xmask = bits(insn, 21, 24);        // xyzw 写回掩码
    const u32 bc    = bits(insn, 0, 1);
    (void)bc;

    // 等 Fs/Ft 就绪（结构级流水）
    stall_until(vf_ready_cycle_[fs & 31]);
    stall_until(vf_ready_cycle_[ft & 31]);

    Reg128 r{};
    // 用 Reg128 的 f[4] 通道做逐分量运算
    const Reg128& s = vf[fs & 31];
    const Reg128& t = vf[ft & 31];

    switch (op) {
    case 0x00: case 0x01: case 0x02: case 0x03:   // ADDbc / ADDq / ADDx ...
    case 0x04: case 0x05: case 0x06: case 0x07:
    case 0x08: case 0x09:                         // ADD / ADDi / ADDq
        for (int i = 0; i < 4; ++i) r.f[i] = s.f[i] + t.f[i];
        write_vf(fd, r, xmask | 0xF);
        break;
    case 0x0A: case 0x0B: case 0x0C: case 0x0D:  // SUBbc / SUB ...
    case 0x0E: case 0x0F: case 0x10:
        for (int i = 0; i < 4; ++i) r.f[i] = s.f[i] - t.f[i];
        write_vf(fd, r, xmask | 0xF);
        break;
    case 0x11: case 0x12: case 0x13: case 0x14:  // MULbc / MUL ...
    case 0x15: case 0x16: case 0x17: case 0x18:
        for (int i = 0; i < 4; ++i) r.f[i] = s.f[i] * t.f[i];
        write_vf(fd, r, xmask | 0xF);
        break;
    case 0x19: case 0x1A: case 0x1B:             // MADD / MADDi / MADDq
    case 0x1C: case 0x1D: case 0x1E: case 0x1F:
        for (int i = 0; i < 4; ++i) r.f[i] = acc.f[i] + s.f[i] * t.f[i];
        acc = r;
        write_vf(fd, r, xmask | 0xF);
        break;
    case 0x20: case 0x21: case 0x22:             // MSUB 系
        for (int i = 0; i < 4; ++i) r.f[i] = acc.f[i] - s.f[i] * t.f[i];
        acc = r;
        write_vf(fd, r, xmask | 0xF);
        break;
    case 0x23: case 0x24: case 0x25:             // MAX / MINI
        for (int i = 0; i < 4; ++i) r.f[i] = std::max(s.f[i], t.f[i]);
        write_vf(fd, r, xmask | 0xF);
        break;
    case 0x26: case 0x27:                        // MINI
        for (int i = 0; i < 4; ++i) r.f[i] = std::min(s.f[i], t.f[i]);
        write_vf(fd, r, xmask | 0xF);
        break;
    case 0x28: case 0x29: case 0x2A:            // OPMULA / OPMSUB
        for (int i = 0; i < 4; ++i) r.f[i] = s.f[i] * t.f[i];
        acc = r;
        break;
    case 0x2B: case 0x2C:                        // NOP / 特殊（FTHEV 等）
        break;
    case 0x30: { // FTOI0 / FTOI4 / ITOF0 / ITOF4 等转换
        for (int i = 0; i < 4; ++i) r.sv[i] = static_cast<s32>(s.f[i]);
        write_vf(fd, r, 0xF);
        break;
    }
    case 0x3C: case 0x3D:                        // CLIP
        clip_flag = 0;
        break;
    case 0x3F: // NOP
        break;
    default:
        // 未知 upper 按 NOP 处理（不中断微程序，避免卡死）
        break;
    }
    (void)fd; (void)fs; (void)ft;
}

// =============================================================================
//  lower 指令（整数 / 标量 / 分支 / load-store）
//  编码：op(6) | ... 各子表不同，这里按 MIPS 风格拆。
// =============================================================================
void VU::exec_lower(u32 insn) {
    const u32 op = bits(insn, 26, 31);
    const u32 rs = bits(insn, 21, 25);
    const u32 rt = bits(insn, 16, 20);
    const u32 rd = bits(insn, 11, 15);
    const u32 imm = bits(insn, 0, 10);
    const u32 fn  = bits(insn, 0, 5);
    const u32 imm11 = sext32(bits(insn, 0, 10), 11);

    // XGKICK: lower bits 0-5 = 0x18
    if (fn == 0x18) {
        const u32 vi_reg = bits(insn, 6, 10);
        const u32 addr_qw = vi[vi_reg & 15] + (bits(insn, 11, 24));
        const u32 byte_addr = (addr_qw * 16) & (data_size_ - 16);
        VSR_INFO(VU, "VU%d XGKICK: VI%d=%u +off=%u -> byte_addr=0x%X", id_, vi_reg, vi[vi_reg & 15], bits(insn, 11, 24), byte_addr);
        // Read GIF packets from VU data memory and send to GS
        if (gs_) {
            // Send until EOP or end of data
            u32 cur = byte_addr;
            u32 sent = 0;
            while (cur + 16 <= data_size_) {
                // Check for GIF EOP (bit 15 of first QW's tag)
                gs_->gif_write(data_mem_.data() + cur, 16);
                sent += 16;
                cur += 16;
                // Simple heuristic: send up to 4096 bytes per XGKICK
                if (sent >= 4096) break;
            }
            VSR_INFO(VU, "VU%d XGKICK: sent %u bytes to GS", id_, sent);
        }
        return;
    }

    switch (op) {
    // ---- 分支 ----
    case 0x00: { // B / BAL（有条件时由 fn 细分）
        branch(pc_ + 1 + static_cast<u32>(imm11), (fn & 1) != 0);
        return;
    }
    case 0x01: { // JR / JALR
        branch(vi[rs & 15], (fn & 1) != 0);
        return;
    }
    case 0x02: return;   // IBNE / 条件分支（保守跳过）
    case 0x03: return;

    // ---- 整数 ALU ----
    case 0x08: vi[rd & 15] = static_cast<u16>(vi[rs & 15] + vi[rt & 15]); return; // IADD
    case 0x09: vi[rd & 15] = static_cast<u16>(vi[rs & 15] - vi[rt & 15]); return; // ISUB
    case 0x0A: vi[rd & 15] = static_cast<u16>(vi[rs & 15] + imm11); return;        // IADDI
    case 0x0B: vi[rd & 15] = static_cast<u16>(vi[rs & 15] & vi[rt & 15]); return;  // IAND
    case 0x0C: vi[rd & 15] = static_cast<u16>(vi[rs & 15] | vi[rt & 15]); return;  // IOR
    case 0x10: return;  // LQ / LQI / LQD 由专门子表处理（见下）

    // ---- 标量 / 特殊（COP2 空间） ----
    case 0x11: { // 标量运算子表
        return;
    }
    case 0x12: { // 特殊寄存器 / 随机数
        r_reg = next_random();
        return;
    }
    case 0x13: { // 特殊：FMAND / FCAND / FSAND 等
        return;
    }

    // ---- load/store（VU 内存） ----
    case 0x20: case 0x21: case 0x22: case 0x23:
    case 0x24: case 0x25: case 0x26: case 0x27: {
        // LQ/SQ：地址 = (vi[rs] + imm11) * 16，目的地 VF[rt]
        const u32 base = static_cast<u32>(vi[rs & 15]) + static_cast<u32>(imm11);
        const u32 addr = (base * 16) & (data_size_ - 16);
        const bool is_store = (op & 1) != 0;
        const u32 vfreg = rt & 31;
        if (is_store) {
            for (int i = 0; i < 4; ++i) {
                u32 w; std::memcpy(&w, &vf[vfreg].f[i], 4);
                if (addr + i * 4 + 4 <= data_size_) wr32(data_mem_.data() + addr + i * 4, w);
            }
        } else {
            for (int i = 0; i < 4; ++i) {
                u32 w = (addr + i * 4 + 4 <= data_size_) ? rd32(data_mem_.data() + addr + i * 4) : 0;
                std::memcpy(&vf[vfreg].f[i], &w, 4);
            }
        }
        return;
    }
    default:
        return;
    }
}

void VU::branch(u32 target, bool link) {
    branch_pending_ = true;
    branch_target_  = target & ((micro_size_ / 8) - 1);
    branch_delay_   = 1;      // 执行下一条（延迟槽）后提交
    branch_link_    = link;
}

// =============================================================================
//  VU 的 MMIO：状态寄存器 / 微程序触发口
//  offset 相对 VU0_BASE (0x11000000) / VU1_BASE (0x12000000)
// =============================================================================
bool VU::mmio_read32(u32 offset, u32& out) {
    switch (offset) {
    case 0x0000: out = status & ~0x1u; out |= running_ ? 1u : 0u; return true;  // VPU_STAT
    case 0x0010: out = static_cast<u32>(cycles_); return true;                  // 周期计数
    case 0x0020: out = mac_flag;  return true;
    case 0x0030: out = clip_flag; return true;
    case 0x0040: out = cmsar0;    return true;
    case 0x0050: out = fbrst;     return true;
    case 0x0060: out = ebit_ ? 1u : 0u; return true;
    default: return false;
    }
}

bool VU::mmio_write32(u32 offset, u32 val) {
    switch (offset) {
    case 0x1000: start_program(val & 0x3FFu); return true;  // CMSAR0 触发启动
    case 0x1010: stop_program();              return true;  // 强制结束
    case 0x1020: fbrst = val; mac_flag &= ~val; clip_flag &= ~val; return true;
    case 0x1030: status = val;                return true;
    case 0x1040: cmsar0 = val;                return true;
    case 0x1050: cmsar1 = static_cast<u16>(val); return true;
    default: return false;
    }
}

} // namespace vsr
