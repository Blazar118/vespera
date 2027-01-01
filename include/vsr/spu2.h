// =============================================================================
//  VESPERA PS2 模拟器 —— SPU2 音频单元
//  文件: include/vsr/spu2.h
//
//  ┌────────────────────────────────────────────────────────────────────────┐
//  │  SPU2 规格                                                             │
//  ├────────────────────────────────────────────────────────────────────────┤
//  │  两个核心 CORE0 / CORE1，各 24 个语音(voice)                          │
//  │  采样率 48kHz，2 声道立体声输出                                       │
//  │  波形：ADPCM（PSX ADPCM 4bit），带循环 / 包络(ADSR) / 混响             │
//  │  寄存器：每个 voice 16 字节（VOLXL/VOLXR/PITCH/ADDR/ADSR1/ADSR2/...）│
//  │  全局：主音量、混响工作区、SPU2 控制(SPU_CTRL)、状态(SPU_STAT)          │
//  └────────────────────────────────────────────────────────────────────────┘
//
//  【输出】把混合后的 s16 立体声样本放进 ring buffer，GUI 层的
//  Windows waveOut / XAudio2 后端定时取走播放。这里只做 DSP 部分，
//  不涉及任何 Windows API，保持核心层纯净。
// =============================================================================
#pragma once

#include "vsr/common.h"
#include "vsr/bus.h"
#include <vector>
#include <mutex>

namespace vsr {

// ADPCM 解码所需的两个系数表（PSX SPU 标准）
static const s16 g_adpcm_pos[5] = { 0, 60, 115, 98, 122 };
static const s16 g_adpcm_neg[5] = { 0,  0, -52, -55, -60 };

struct SPU2Voice {
    u16 vol_l = 0, vol_r = 0;      // 0x00/0x02
    u16 pitch = 0x1000;            // 0x04  0x1000 = 44100Hz
    u16 start_addr = 0;            // 0x06  （单位：8 个 ADPCM 字节）
    u16 adsr1 = 0, adsr2 = 0;      // 0x08/0x0A
    u16 adsr_vol = 0;              // 0x0C  当前包络音量
    u16 repeat_addr = 0;           // 0x0E
    // 内部状态
    u32  counter = 0;              // 相位累加器
    u32  cur_addr = 0;             // 当前 ADPCM 块地址（字节）
    s16  prev1 = 0, prev2 = 0;    // ADPCM 解码历史
    s16  samples[28];              // 当前块解码出的 28 个样本
    int  sample_idx = 28;          // 已消费到的位置
    bool key_on = false;
    bool key_off = false;
    u32  env_state = 0;            // 0=off 1=attack 2=decay 3=sustain 4=release
    u32  env_counter = 0;
    void reset() { std::memset(this, 0, sizeof(*this)); pitch = 0x1000; sample_idx = 28; }
};

struct SPU2Core {
    SPU2Voice voice[24];
    u32  master_vol_l = 0, master_vol_r = 0;
    u32  reverb_vol_l = 0, reverb_vol_r = 0;
    u32  key_on = 0, key_off = 0;       // 位图
    u32  pitch_mod_en = 0;
    u32  noise_en = 0;
    u32  reverb_en = 0;
    u32  endx = 0;                      // 语音结束标志
    u16  irq_addr = 0;
    u32  ctrl = 0;
    u32  stat = 0;
    u16  esa = 0;                       // 效果区起始
    u8*  sound_ram = nullptr;           // 2MB SPU 内存（两核共享一份，简化）
    void  reset() {
        for (auto& v : voice) v.reset();
        master_vol_l = master_vol_r = 0x3FFF;
        reverb_vol_l = reverb_vol_r = 0;
        key_on = key_off = pitch_mod_en = noise_en = reverb_en = 0;
        endx = 0; ctrl = stat = 0; esa = 0;
    }
};

class SPU2 : public MMIODevice {
public:
    SPU2();
    ~SPU2();

    void init();
    void reset();

    // ---- MMIO（offset 相对 SPU2_BASE） ----
    bool mmio_read16(u32 offset, u16& out) override;
    bool mmio_write16(u32 offset, u16 val) override;
    bool mmio_read32(u32 offset, u32& out) override;
    bool mmio_write32(u32 offset, u32 val) override;
    const char* mmio_name() const override { return "SPU2"; }

    // ---- 音频生成 ----
    //  生成 n 个立体声样本（每个样本 2 × s16），写进内部环形缓冲
    void generate(u32 n);
    //  取出可用样本（GUI 音频线程调用），返回实际取到的 s16 数（交错 L,R）
    u32  drain(s16* out, u32 max_samples);

    // ---- DMA 写 SPU 内存（IOP 侧） ----
    void dma_write(u32 addr, const u8* data, u32 size);
    u8*  sound_ram() { return sound_ram_; }
    static constexpr u32 SOUND_RAM_SIZE = 2u * 1024 * 1024;

    u64 samples_generated() const { return samples_generated_; }

private:
    void decode_adpcm_block(SPU2Voice& v);
    s32  adsr_step(SPU2Voice& v);
    void keyon_voice(int core, int vi);
    void keyoff_voice(int core, int vi);

    SPU2Core core_[2];
    u8*  sound_ram_ = nullptr;

    // 输出环形缓冲（s16 交错立体声）
    static constexpr u32 RING_SIZE = 48000;   // 约 0.5 秒 @48k
    std::vector<s16> ring_;
    u32 ring_r_ = 0, ring_w_ = 0;
    std::mutex m_;
    u64 samples_generated_ = 0;

    // 全局寄存器
    u32 spu_ctrl_ = 0;
    u32 spu_stat_ = 0;
    u32 core_attr_ = 0;
    u32 dapf1_ = 0, dapf2_ = 0;    // 混响滤波器（占位）
};

} // namespace vsr
