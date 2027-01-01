// =============================================================================
//  VESPERA PS2 模拟器 —— SPU2 实现
//  文件: src/spu2.cpp
//
//  §1 生命周期 / MMIO
//  §2 ADPCM 解码（PSX 标准 4bit）
//  §3 ADSR 包络
//  §4 混合输出与环形缓冲
// =============================================================================
#include "vsr/spu2.h"
#include "vsr/logger.h"
#include <cmath>
#include <cstring>

namespace vsr {

SPU2::SPU2() {
    sound_ram_ = static_cast<u8*>(std::calloc(SOUND_RAM_SIZE, 1));
    ring_.assign(RING_SIZE, 0);
}

SPU2::~SPU2() { std::free(sound_ram_); }

void SPU2::init() { reset(); }

void SPU2::reset() {
    core_[0].sound_ram = sound_ram_;
    core_[1].sound_ram = sound_ram_;
    core_[0].reset();
    core_[1].reset();
    std::memset(sound_ram_, 0, SOUND_RAM_SIZE);
    ring_r_ = ring_w_ = 0;
    samples_generated_ = 0;
    spu_ctrl_ = spu_stat_ = core_attr_ = 0;
    VSR_INFO(SPU2, "SPU2 复位: 2 核 × 24 语音, 48kHz 立体声, 2MB 声音内存");
}

// =============================================================================
// §1  MMIO
//   SPU2 寄存器是 16bit 的；32bit 访问按“低 16 位 + 高 16 位”组合处理，
//   方便 IOP 一次写两个相邻寄存器（游戏里很常见）。
// =============================================================================
bool SPU2::mmio_read16(u32 offset, u16& out) {
    // CORE0 语音寄存器区 0x0000..0x017F，CORE1 在 0x0400..0x057F
    // 全局寄存器 0x0180..0x01BF / 0x0580..0x05BF
    int core = 0;
    u32 o = offset;
    if (o >= 0x0400) { core = 1; o -= 0x0400; }

    if (o < 0x180) {
        const int vi = o >> 4;          // 每 voice 占 16 字节
        const int reg = (o & 0xF) >> 1; // 每寄存器 2 字节
        if (vi < 24) {
            const SPU2Voice& v = core_[core].voice[vi];
            switch (reg) {
            case 0: out = v.vol_l; return true;
            case 1: out = v.vol_r; return true;
            case 2: out = v.pitch; return true;
            case 3: out = v.start_addr; return true;
            case 4: out = v.adsr1; return true;
            case 5: out = v.adsr2; return true;
            case 6: out = v.adsr_vol; return true;
            case 7: out = v.repeat_addr; return true;
            }
        }
    }
    switch (o) {
    case 0x188: out = static_cast<u16>(core_[core].key_on); return true;
    case 0x18A: out = static_cast<u16>(core_[core].key_off); return true;
    case 0x18C: out = static_cast<u16>(core_[core].pitch_mod_en); return true;
    case 0x18E: out = static_cast<u16>(core_[core].noise_en); return true;
    case 0x190: out = static_cast<u16>(core_[core].reverb_en); return true;
    case 0x192: out = static_cast<u16>(core_[core].endx); return true;
    case 0x194: out = static_cast<u16>(core_[core].stat); return true;
    case 0x196: out = static_cast<u16>(core_[core].master_vol_l); return true;
    case 0x198: out = static_cast<u16>(core_[core].master_vol_r); return true;
    case 0x19A: out = static_cast<u16>(core_[core].ctrl); return true;
    case 0x1B0: out = static_cast<u16>(spu_stat_); return true;
    default: out = 0; return true;
    }
}

bool SPU2::mmio_write16(u32 offset, u16 val) {
    int core = 0;
    u32 o = offset;
    if (o >= 0x0400) { core = 1; o -= 0x0400; }

    if (o < 0x180) {
        const int vi = o >> 4;
        const int reg = (o & 0xF) >> 1;
        if (vi < 24) {
            SPU2Voice& v = core_[core].voice[vi];
            switch (reg) {
            case 0: v.vol_l = val; return true;
            case 1: v.vol_r = val; return true;
            case 2: v.pitch = val; return true;
            case 3: v.start_addr = val; return true;
            case 4: v.adsr1 = val; return true;
            case 5: v.adsr2 = val; return true;
            case 6: v.adsr_vol = val; return true;
            case 7: v.repeat_addr = val; return true;
            }
        }
    }
    switch (o) {
    case 0x188: // KEY ON（低 16 位）
        core_[core].key_on |= val;
        for (int i = 0; i < 16; ++i) if (val & (1u << i)) keyon_voice(core, i);
        return true;
    case 0x18A: // KEY OFF
        core_[core].key_off |= val;
        for (int i = 0; i < 16; ++i) if (val & (1u << i)) keyoff_voice(core, i);
        return true;
    case 0x18C: core_[core].pitch_mod_en = val; return true;
    case 0x18E: core_[core].noise_en = val; return true;
    case 0x190: core_[core].reverb_en = val; return true;
    case 0x194: core_[core].stat = val; return true;
    case 0x196: core_[core].master_vol_l = val; return true;
    case 0x198: core_[core].master_vol_r = val; return true;
    case 0x19A: core_[core].ctrl = val; return true;
    case 0x1AA: spu_ctrl_ = val; return true;   // SPU_CTRL
    case 0x1B0: spu_stat_ = val; return true;   // SPU_STAT
    case 0x1B2: core_attr_ = val; return true;  // 核属性（DMA 用）
    case 0x1B4: dapf1_ = val; return true;
    case 0x1B6: dapf2_ = val; return true;
    default: return true;
    }
}

bool SPU2::mmio_read32(u32 offset, u32& out) {
    u16 lo = 0, hi = 0;
    mmio_read16(offset, lo);
    mmio_read16(offset + 2, hi);
    out = static_cast<u32>(lo) | (static_cast<u32>(hi) << 16);
    return true;
}

bool SPU2::mmio_write32(u32 offset, u32 val) {
    mmio_write16(offset,     static_cast<u16>(val));
    mmio_write16(offset + 2, static_cast<u16>(val >> 16));
    return true;
}

// =============================================================================
// §2  ADPCM 解码
//   一个 ADPCM 块 = 16 字节：
//     byte0 = shift/filter 头，byte1 = 循环/结束标志，byte2..15 = 14 字节数据
//     14 字节 × 2 个 4bit nibble = 28 个样本
// =============================================================================
void SPU2::decode_adpcm_block(SPU2Voice& v) {
    const u32 addr = v.cur_addr & (SOUND_RAM_SIZE - 1);
    if (addr + 16 > SOUND_RAM_SIZE) { std::memset(v.samples, 0, sizeof(v.samples)); return; }
    const u8* blk = sound_ram_ + addr;
    const u8 hdr = blk[0];
    const int shift = hdr & 0xF;
    const int filter = std::min<int>(4, (hdr >> 4) & 0xF);
    const s16 f1 = g_adpcm_pos[filter], f2 = g_adpcm_neg[filter];

    s16 p1 = v.prev1, p2 = v.prev2;
    for (int i = 0; i < 14; ++i) {
        const u8 b = blk[2 + i];
        for (int n = 0; n < 2; ++n) {
            s32 nibble = (n == 0) ? (b & 0xF) : (b >> 4);
            if (nibble & 8) nibble |= ~0xF;   // 4bit 符号扩展
            s32 s = (nibble << std::max<int>(0, 12 - shift));
            s += (f1 * p1 + f2 * p2 + 32) / 64;
            s = std::max<s32>(-32768, std::min<s32>(32767, s));
            v.samples[i * 2 + n] = static_cast<s16>(s);
            p2 = p1; p1 = static_cast<s16>(s);
        }
    }
    v.prev1 = p1; v.prev2 = p2;
    v.sample_idx = 0;
}

// =============================================================================
// §3  ADSR 包络（简化状态机，按帧递增量）
// =============================================================================
s32 SPU2::adsr_step(SPU2Voice& v) {
    if (v.env_state == 0) return 0;
    const u16 a1 = v.adsr1, a2 = v.adsr2;
    const u32 ar = (a1 & 0x7F), dr = ((a1 >> 8) & 0xF), sl = ((a1 >> 12) & 0xF);
    const u32 sr = (a2 & 0x7F), rr = ((a2 >> 6) & 0x1F);
    (void)sr; (void)rr; (void)dr; (void)ar; (void)sl;
    // 简化：音量向目标线性逼近，按当前状态给一个固定步进
    s32 vol = v.adsr_vol;
    switch (v.env_state) {
    case 1: vol += 512; if (vol >= 0x7FFF) { vol = 0x7FFF; v.env_state = 2; } break;  // attack
    case 2: vol -= 64;  if (vol <= 0x6000) v.env_state = 3; break;                    // decay
    case 3: break;                                                                     // sustain
    case 4: vol -= 128; if (vol <= 0) { vol = 0; v.env_state = 0; v.key_on = false; } break;
    }
    v.adsr_vol = static_cast<u16>(std::max<s32>(0, std::min<s32>(0x7FFF, vol)));
    return v.adsr_vol;
}

void SPU2::keyon_voice(int core, int vi) {
    if (vi >= 24 || core < 0 || core > 1) return;
    SPU2Voice& v = core_[core].voice[vi];
    v.cur_addr = static_cast<u32>(v.start_addr) * 8;
    v.prev1 = v.prev2 = 0;
    v.sample_idx = 28;
    v.counter = 0;
    v.adsr_vol = 0;
    v.env_state = 1;
    v.key_on = true;
    v.key_off = false;
    core_[core].endx &= ~(1u << vi);
}

void SPU2::keyoff_voice(int core, int vi) {
    if (vi >= 24 || core < 0 || core > 1) return;
    SPU2Voice& v = core_[core].voice[vi];
    v.key_off = true;
    v.env_state = 4;
}

// =============================================================================
// §4  混合输出：把 48 个 voice 混成 2 声道
// =============================================================================
void SPU2::generate(u32 n) {
    std::lock_guard<std::mutex> lk(m_);

    // 【性能快路径】统计当前活跃 voice 数。若一个都没有（游戏还没开始放音、
    // 或正停在 BIOS 引导画面），直接整段填静音，省掉 n × 48 次循环与除法。
    u32 active = 0;
    for (int c = 0; c < 2; ++c)
        for (int vi = 0; vi < 24; ++vi) {
            const SPU2Voice& v = core_[c].voice[vi];
            if (v.key_on && v.env_state != 0) ++active;
        }
    if (active == 0) {
        for (u32 i = 0; i < n; ++i) {
            ring_[ring_w_] = 0; ring_w_ = (ring_w_ + 1) % RING_SIZE;
            ring_[ring_w_] = 0; ring_w_ = (ring_w_ + 1) % RING_SIZE;
            ++samples_generated_;
        }
        return;
    }

    for (u32 i = 0; i < n; ++i) {
        s32 mix_l = 0, mix_r = 0;
        for (int c = 0; c < 2; ++c) {
            SPU2Core& core = core_[c];
            for (int vi = 0; vi < 24; ++vi) {
                SPU2Voice& v = core.voice[vi];
                if (!v.key_on || v.env_state == 0) continue;

                // 按 pitch 推进相位（0x1000 = 1.0 倍速）
                v.counter += v.pitch;
                while (v.counter >= 0x1000) {
                    v.counter -= 0x1000;
                    ++v.sample_idx;
                    if (v.sample_idx >= 28) {
                        v.cur_addr += 16;
                        decode_adpcm_block(v);
                        // 循环 / 结束标志（块的 byte1）
                        const u32 a = (v.cur_addr - 16) & (SOUND_RAM_SIZE - 1);
                        const u8 flags = (a + 1 < SOUND_RAM_SIZE) ? sound_ram_[a + 1] : 0;
                        if (flags & 1) {   // LOOP END
                            v.cur_addr = static_cast<u32>(v.repeat_addr) * 8;
                            v.prev1 = v.prev2 = 0;
                            decode_adpcm_block(v);
                            if (!(flags & 2)) { core.endx |= (1u << vi); }
                        }
                    }
                }
                const s32 samp = (v.sample_idx < 28) ? v.samples[v.sample_idx] : 0;
                const s32 env = adsr_step(v);
                const s32 scaled = (samp * env) / 0x7FFF;
                mix_l += (scaled * static_cast<s16>(v.vol_l)) / 0x7FFF;
                mix_r += (scaled * static_cast<s16>(v.vol_r)) / 0x7FFF;
            }
        }
        // 主音量
        mix_l = (mix_l * static_cast<s32>(core_[0].master_vol_l)) / 0x3FFF;
        mix_r = (mix_r * static_cast<s32>(core_[0].master_vol_r)) / 0x3FFF;
        const s16 l = static_cast<s16>(std::max<s32>(-32768, std::min<s32>(32767, mix_l)));
        const s16 r = static_cast<s16>(std::max<s32>(-32768, std::min<s32>(32767, mix_r)));
        ring_[ring_w_] = l; ring_w_ = (ring_w_ + 1) % RING_SIZE;
        ring_[ring_w_] = r; ring_w_ = (ring_w_ + 1) % RING_SIZE;
        ++samples_generated_;
    }
}

u32 SPU2::drain(s16* out, u32 max_samples) {
    std::lock_guard<std::mutex> lk(m_);
    u32 n = 0;
    while (n < max_samples && ring_r_ != ring_w_) {
        out[n++] = ring_[ring_r_];
        ring_r_ = (ring_r_ + 1) % RING_SIZE;
    }
    return n;
}

void SPU2::dma_write(u32 addr, const u8* data, u32 size) {
    if (addr >= SOUND_RAM_SIZE) return;
    const u32 n = std::min<u32>(size, SOUND_RAM_SIZE - addr);
    std::memcpy(sound_ram_ + addr, data, n);
}

} // namespace vsr
