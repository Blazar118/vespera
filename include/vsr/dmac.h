// =============================================================================
//  VESPERA PS2 emulator —— EE DMA Controller (DMAC)
//  File: include/vsr/dmac.h
//
//  Real EE DMAC register map (absolute EE physical addresses), verified against
//  pcsx2-ref pcsx2/Hw.h (D0_CHCR ... DMAC_STADR) and pcsx2/Dmac.h:
//
//  Channel pages (channel registers inside each page):
//    CH0 VIF0     0x10008000   CH1 VIF1     0x10009000
//    CH2 GIF      0x1000A000   CH3 fromIPU  0x1000B000
//    CH4 toIPU    0x1000B400   CH5 SIF0     0x1000C000
//    CH6 SIF1     0x1000C400   CH7 SIF2     0x1000C800
//    CH8 fromSPR  0x1000D000   CH9 toSPR    0x1000D400
//
//  Channel-internal offsets:
//    CHCR +0x00  MADR +0x10  QWC +0x20  TADR +0x30
//    ASR0 +0x40  ASR1 +0x50  SADR +0x80
//
//  Global registers (page 0x1000E000):
//    D_CTRL +0x00  D_STAT +0x10  D_PCR +0x20  D_SQWC +0x30
//    D_RBSR +0x40  D_RBOR +0x50  D_STADR +0x60
//
//  D_STAT layout (lower 16 bits = channel completion flags, clear-on-write-1;
//  upper 16 bits = channel interrupt mask CIM, toggle-on-write-1).
//
//  Timing model: transfers run to completion immediately when CHCR.STR is set,
//  then STR is cleared, the matching D_STAT flag is set and the EE INTC line
//  (INT_DMAC for channels 0..3, INT_DMAC_HI for channels 4..9) is raised if the
//  CIM mask bit allows it. This mirrors how games poll the busy bit and wait on
//  the DMA completion interrupt.
// =============================================================================
#pragma once

#include "vsr/common.h"
#include "vsr/bus.h"
#include <string>

namespace vsr {

class EE;
class VU;
class GS;
class Sif;

class DMAC : public MMIODevice {
public:
    DMAC();
    ~DMAC();

    void init(Bus* bus, EE* ee, VU* vu0, VU* vu1, GS* gs, Sif* sif);
    void reset();

    // ---- MMIO (absolute EE physical address) ----
    // Primary decode entry: Bus should route the whole DMAC window
    // [0x10008000, 0x1000E080) here.
    bool mmio_read_abs(u32 paddr, u32& out, int width = 32);
    bool mmio_write_abs(u32 paddr, u32 val, int width = 32);

    // Legacy compatibility shims (offset was historically relative to
    // EE_DMAC_BASE = 0x1000E000). Kept until bus.cpp switches to the abs API.
    bool mmio_read32(u32 offset, u32& out) override;
    bool mmio_write32(u32 offset, u32 val) override;
    const char* mmio_name() const override { return "DMAC"; }

    // ---- Channel operations ----
    void start_channel(int ch);
    void transfer(int ch);
    void tick(u64 cycles);

    // Global state queries
    u32 d_stat() const { return d_stat_; }
    u32 d_ctrl() const { return d_ctrl_; }

    // SIF DMA trigger (IOP side calls)
    void sif0_push(u32 word);
    bool sif0_pop(u32& out);

    // Statistics
    u64 bytes_transferred = 0;
    u64 transfer_count    = 0;

    static constexpr int CH_COUNT = 10;

private:
    struct Channel {
        u32 chcr = 0;   // bit0=DIR, bit6=MOD, bit8=STR(start), bit9=TTE ...
        u32 madr = 0;   // source/destination memory address
        u32 qwc  = 0;   // 128-bit quadword count
        u32 tadr = 0;   // tag address (chain mode)
        u32 asr[2] = {0,0};
        u32 sadr = 0;
    };

    Channel ch_[CH_COUNT];

    u32 d_ctrl_  = 1;   // D_CTRL, bit0 = DMAE
    u32 d_stat_  = 0;   // D_STAT: low16 flags, high16 CIM mask
    u32 d_pcr_   = 0;
    u32 d_sqwc_  = 0;
    u32 d_rbsr_  = 0;
    u32 d_rbor_  = 0;
    u32 d_stadr_ = 0;

    Bus* bus_ = nullptr;
    EE*  ee_  = nullptr;
    VU*  vu0_ = nullptr;
    VU*  vu1_ = nullptr;
    GS*  gs_  = nullptr;
    Sif* sif_ = nullptr;

    // VIF state machine (parse VIFcodes and feed VU / GS)
    void vif_transfer(int vif_id, u32 addr, u32 qwc);
    void vif_parse(int vif_id, u32& addr, u32 qwc);
    u32  vif_cmd_[2] = {0,0};
    u32  vif_cnt_[2] = {0,0};

    void raise_channel_irq(int ch);
    u64  cycles_acc_ = 0;

    std::string channel_name(int ch) const;

    // Decode helpers: returns channel index, or -1 if paddr is not a channel page.
    int  decode_channel(u32 paddr, u32& sub_offset) const;
    // Map a finished channel to the EE INTC bit it should raise.
    static u32 channel_intc_bit(int ch);
};

} // namespace vsr
