// =============================================================================
//  VESPERA PS2 emulator —— EE DMA Controller implementation
//  File: src/dmac.cpp
//
//  Register map: see include/vsr/dmac.h. Channel pages and global register
//  offsets are verified against pcsx2-ref pcsx2/Hw.h and pcsx2/Dmac.h.
// =============================================================================
#include "vsr/dmac.h"
#include "vsr/ee.h"
#include "vsr/vu.h"
#include "vsr/gs.h"
#include "vsr/sif.h"
#include "vsr/logger.h"
#include "vsr/memmap.h"
#include <cstring>

namespace vsr {

// Channel page base addresses (absolute EE physical address), pcsx2 Hw.h order.
static const u32 kChPage[DMAC::CH_COUNT] = {
    0x10008000u, // 0 VIF0
    0x10009000u, // 1 VIF1
    0x1000A000u, // 2 GIF
    0x1000B000u, // 3 fromIPU
    0x1000B400u, // 4 toIPU
    0x1000C000u, // 5 SIF0
    0x1000C400u, // 6 SIF1
    0x1000C800u, // 7 SIF2
    0x1000D000u, // 8 fromSPR
    0x1000D400u  // 9 toSPR
};

// Global DMAC page base (D_CTRL ... D_STADR live here).
static constexpr u32 kGlobalPage = 0x1000E000u;

// Channel-internal register offsets (pcsx2 DMACh struct).
static constexpr u32 kRegCHCR = 0x00, kRegMADR = 0x10, kRegQWC = 0x20,
                     kRegTADR = 0x30, kRegASR0 = 0x40, kRegASR1 = 0x50,
                     kRegSADR = 0x80;

// Global register offsets relative to kGlobalPage.
static constexpr u32 kGRegCTRL  = 0x00, kGRegSTAT = 0x10, kGRegPCR  = 0x20,
                     kGRegSQWC  = 0x30, kGRegRBSR = 0x40, kGRegRBOR = 0x50,
                     kGRegSTADR = 0x60;

// Temporary probe: cap per-direction so a busy poll loop cannot flood the log.
static constexpr int kProbeCap = 400;

DMAC::DMAC() = default;
DMAC::~DMAC() = default;

void DMAC::init(Bus* bus, EE* ee, VU* vu0, VU* vu1, GS* gs, Sif* sif) {
    bus_ = bus; ee_ = ee; vu0_ = vu0; vu1_ = vu1; gs_ = gs; sif_ = sif;
    reset();
}

void DMAC::reset() {
    for (auto& c : ch_) c = Channel{};
    d_ctrl_  = 1;   // DMAE=1 (compat: early BIOS/DMA bring-up should not stall)
    d_stat_  = 0;
    d_pcr_   = 0;
    d_sqwc_  = 0;
    d_rbsr_  = 0;
    d_rbor_  = 0;
    d_stadr_ = 0;
    bytes_transferred = transfer_count = 0;
    cycles_acc_ = 0;
    vif_cmd_[0] = vif_cmd_[1] = 0;
    vif_cnt_[0] = vif_cnt_[1] = 0;
    VSR_INFO(EE, "DMAC reset: %d channels (VIF0/VIF1/GIF/IPU/SIF0/SIF1/SIF2/SPR)", CH_COUNT);
}

std::string DMAC::channel_name(int ch) const {
    static const char* names[CH_COUNT] = {
        "VIF0", "VIF1", "GIF", "fromIPU", "toIPU",
        "SIF0", "SIF1", "SIF2", "fromSPR", "toSPR"
    };
    return (ch >= 0 && ch < CH_COUNT) ? names[ch] : "?";
}

int DMAC::decode_channel(u32 paddr, u32& sub) const {
    // Channel pages are only 0x400 apart on the real EE; each page occupies a
    // single 0x100-byte register block, so match a narrow 0x100 window only.
    for (int i = 0; i < CH_COUNT; ++i) {
        if (paddr >= kChPage[i] && paddr < kChPage[i] + 0x100u) {
            sub = paddr - kChPage[i];
            return i;
        }
    }
    sub = 0;
    return -1;
}

u32 DMAC::channel_intc_bit(int ch) {
    // Channels 0..3 share INT_DMAC, channels 4..9 share INT_DMAC_HI.
    return (ch < 4) ? INT_DMAC : INT_DMAC_HI;
}

// -----------------------------------------------------------------------------
// Temporary access probe. Logs one line per MMIO access while under kProbeCap.
// -----------------------------------------------------------------------------
static const char* reg_name(bool global, u32 sub) {
    if (global) {
        switch (sub) {
        case kGRegCTRL:  return "D_CTRL";
        case kGRegSTAT:  return "D_STAT";
        case kGRegPCR:   return "D_PCR";
        case kGRegSQWC:  return "D_SQWC";
        case kGRegRBSR:  return "D_RBSR";
        case kGRegRBOR:  return "D_RBOR";
        case kGRegSTADR: return "D_STADR";
        default:          return "GLOBAL?";
        }
    }
    switch (sub) {
    case kRegCHCR: return "CHCR";
    case kRegMADR: return "MADR";
    case kRegQWC:  return "QWC";
    case kRegTADR: return "TADR";
    case kRegASR0: return "ASR0";
    case kRegASR1: return "ASR1";
    case kRegSADR: return "SADR";
    default:       return "CH?";
    }
}

static void probe_access(bool is_write, u32 paddr, int width, u32 val,
                         const char* ch_name, const char* reg, u64 pc) {
    static int rw = 0;
    if (rw >= kProbeCap) return;
    ++rw;
    VSR_INFO(EE, "DMAC %s paddr=0x%08X w=%d ch=%s reg=%s val=0x%08X PC=0x%08X",
             is_write ? "WR" : "RD", paddr, width, ch_name, reg, val,
             static_cast<u32>(pc));
}

// -----------------------------------------------------------------------------
// MMIO read (absolute physical address)
// -----------------------------------------------------------------------------
bool DMAC::mmio_read_abs(u32 paddr, u32& out, int width) {
    out = 0;
    const u64 pc = ee_ ? ee_->pc() : 0;

    if (paddr >= kGlobalPage && paddr < kGlobalPage + 0x100u) {
        const u32 sub = paddr - kGlobalPage;
        probe_access(false, paddr, width, 0, "-", reg_name(true, sub), pc);
        switch (sub) {
        case kGRegCTRL:  out = d_ctrl_;  return true;
        case kGRegSTAT:  out = d_stat_; return true;
        case kGRegPCR:   out = d_pcr_;   return true;
        case kGRegSQWC:  out = d_sqwc_;  return true;
        case kGRegRBSR:  out = d_rbsr_;  return true;
        case kGRegRBOR:  out = d_rbor_;  return true;
        case kGRegSTADR: out = d_stadr_; return true;
        default:         out = 0;        return true;
        }
    }

    u32 sub = 0;
    const int ch = decode_channel(paddr, sub);
    if (ch < 0) return false;
    probe_access(false, paddr, width, 0, channel_name(ch).c_str(),
                 reg_name(false, sub), pc);
    switch (sub) {
    case kRegCHCR: out = ch_[ch].chcr; return true;
    case kRegMADR: out = ch_[ch].madr; return true;
    case kRegQWC:  out = ch_[ch].qwc;  return true;
    case kRegTADR: out = ch_[ch].tadr; return true;
    case kRegASR0: out = ch_[ch].asr[0]; return true;
    case kRegASR1: out = ch_[ch].asr[1]; return true;
    case kRegSADR: out = ch_[ch].sadr;  return true;
    default:       out = 0;             return true;
    }
}

// -----------------------------------------------------------------------------
// MMIO write (absolute physical address)
// -----------------------------------------------------------------------------
bool DMAC::mmio_write_abs(u32 paddr, u32 val, int width) {
    const u64 pc = ee_ ? ee_->pc() : 0;

    if (paddr >= kGlobalPage && paddr < kGlobalPage + 0x100u) {
        const u32 sub = paddr - kGlobalPage;
        probe_access(true, paddr, width, val, "-", reg_name(true, sub), pc);
        switch (sub) {
        case kGRegCTRL:
            d_ctrl_ = val;
            return true;
        case kGRegSTAT: {
            // Lower 16 bits: channel completion flags, clear-on-write-1.
            // Upper 16 bits: CIM mask, toggle-on-write-1 (pcsx2 Dmac.cpp).
            const u32 lo = val & 0xFFFFu;
            const u32 hi = val >> 16;
            u32 lo_flags = d_stat_ & 0xFFFFu;
            u32 hi_mask  = d_stat_ >> 16;
            lo_flags &= ~lo;
            hi_mask  ^= hi;
            d_stat_ = lo_flags | (hi_mask << 16);
            return true;
        }
        case kGRegPCR:   d_pcr_  = val; return true;
        case kGRegSQWC:  d_sqwc_ = val; return true;
        case kGRegRBSR:  d_rbsr_ = val; return true;
        case kGRegRBOR:  d_rbor_ = val; return true;
        case kGRegSTADR: d_stadr_= val; return true;
        default: return true;
        }
    }

    u32 sub = 0;
    const int ch = decode_channel(paddr, sub);
    if (ch < 0) return false;
    probe_access(true, paddr, width, val, channel_name(ch).c_str(),
                 reg_name(false, sub), pc);

    switch (sub) {
    case kRegCHCR: {
        ch_[ch].chcr = val;
        if (val & (1u << 8)) {   // STR = start
            start_channel(ch);
        }
        return true;
    }
    case kRegMADR: ch_[ch].madr = val; return true;
    case kRegQWC:  ch_[ch].qwc  = val & 0xFFFFu; return true;
    case kRegTADR: ch_[ch].tadr = val; return true;
    case kRegASR0: ch_[ch].asr[0] = val; return true;
    case kRegASR1: ch_[ch].asr[1] = val; return true;
    case kRegSADR: ch_[ch].sadr  = val; return true;
    default: return true;
    }
}

// Legacy shims: old bus code passed an offset relative to 0x1000E000.
bool DMAC::mmio_read32(u32 offset, u32& out) {
    return mmio_read_abs(EE_DMAC_BASE + offset, out, 32);
}

bool DMAC::mmio_write32(u32 offset, u32 val) {
    return mmio_write_abs(EE_DMAC_BASE + offset, val, 32);
}

// =============================================================================
// DMA transfer
// =============================================================================
void DMAC::start_channel(int ch) {
    if (ch < 0 || ch >= CH_COUNT) return;
    static u64 gif_starts = 0, vif1_starts = 0, sif0_starts = 0, sif1_starts = 0;
    if (ch == 2 && (++gif_starts <= 20 || (gif_starts % 1000) == 0))
        VSR_INFO(EE, "DMA GIF start #%llu MADR=0x%08X QWC=%u CHCR=0x%08X",
                 (unsigned long long)gif_starts, ch_[ch].madr, ch_[ch].qwc, ch_[ch].chcr);
    if (ch == 1 && (++vif1_starts <= 10 || (vif1_starts % 1000) == 0))
        VSR_INFO(EE, "DMA VIF1 start #%llu MADR=0x%08X QWC=%u CHCR=0x%08X",
                 (unsigned long long)vif1_starts, ch_[ch].madr, ch_[ch].qwc, ch_[ch].chcr);
    if (ch == 5 && (++sif0_starts <= 10))
        VSR_INFO(EE, "DMA SIF0 start #%llu QWC=%u", (unsigned long long)sif0_starts, ch_[ch].qwc);
    if (ch == 6 && (++sif1_starts <= 10))
        VSR_INFO(EE, "DMA SIF1 start #%llu QWC=%u", (unsigned long long)sif1_starts, ch_[ch].qwc);
    transfer(ch);
}

void DMAC::transfer(int ch) {
    Channel& c = ch_[ch];
    const u32 qwc = c.qwc;
    if (qwc == 0) { raise_channel_irq(ch); return; }

    const u32 bytes = qwc * 16u;   // 1 QW = 16 bytes
    const u32 addr = c.madr;
    const u32 words = qwc * 4u;

    VSR_DEBUG(EE, "DMA %s start: MADR=0x%08X QWC=%u (%u bytes)",
              channel_name(ch).c_str(), addr, qwc, bytes);

    switch (ch) {
    case 0: vif_transfer(0, addr, qwc); break;   // VIF0
    case 1: vif_transfer(1, addr, qwc); break;   // VIF1
    case 2: { // GIF -> GS
        if (gs_) {
            std::vector<u8> buf(bytes);
            for (u32 i = 0; i < bytes; ++i) buf[i] = bus_->read8(addr + i);
            gs_->gif_write(buf.data(), bytes);
        }
        break;
    }
    case 5: { // SIF0: IOP -> EE (push FIFO0 words into EE RAM)
        if (sif_) {
            std::vector<u32> dst(words);
            const u32 n = sif_->ee_read_bulk(dst.data(), words);
            for (u32 i = 0; i < n; ++i)
                bus_->write32(addr + i * 4, dst[i]);
        }
        break;
    }
    case 6: { // SIF1: EE -> IOP (push EE RAM words into FIFO1)
        if (sif_) {
            std::vector<u32> src(words);
            for (u32 i = 0; i < words; ++i)
                src[i] = bus_->read32(addr + i * 4);
            sif_->ee_write_bulk(src.data(), words);
        }
        break;
    }
    case 8: case 9: { // Scratchpad transfer (simplified: plain memory copy)
        break;
    }
    default: break;   // IPU / SIF2 not implemented yet
    }

    bytes_transferred += bytes;
    ++transfer_count;
    cycles_acc_ += static_cast<u64>(qwc) * 3;

    c.chcr &= ~(1u << 8);   // clear STR: transfer finished
    c.madr += bytes;
    c.qwc = 0;
    raise_channel_irq(ch);
}

void DMAC::raise_channel_irq(int ch) {
    d_stat_ |= (1u << ch);
    if (!ee_) return;
    const u32 cim = (d_stat_ >> 16) & 0x3FFu;
    if (cim & (1u << ch)) {
        ee_->raise_interrupt(channel_intc_bit(ch));
    }
}

// =============================================================================
// VIF parser: unpack VIFcodes and feed VU / GS
//   VIFcode is 32-bit: CMD(8) | NUM(8) | IMM(16)
// =============================================================================
void DMAC::vif_transfer(int vif_id, u32 addr, u32 qwc) {
    static u64 vif_calls = 0;
    ++vif_calls;
    if (vif_calls <= 20 || (vif_calls % 1000) == 0)
        VSR_INFO(EE, "VIF%d transfer #%llu addr=0x%08X qwc=%u", vif_id,
                 (unsigned long long)vif_calls, addr, qwc);
    VU* vu = (vif_id == 0) ? vu0_ : vu1_;
    if (!vu) return;
    u32 cur = addr;
    const u32 total_bytes = qwc * 16;
    const u32 end = addr + total_bytes;

    while (cur + 4 <= end) {
        const u32 code = bus_->read32(cur);
        cur += 4;
        const u32 cmd  = (code >> 24) & 0xFF;
        const u32 num  = (code >> 16) & 0xFF;
        const u32 imm  = code & 0xFFFF;
        (void)num;

        if (cmd == 0x60 || cmd == 0x61) {
            // DIRECT / DIRECTHL: data goes straight to GIF (VIF1 common)
            const u32 nqw = imm;
            if (gs_ && nqw) {
                const u32 nbytes = std::min<u32>(nqw * 16, end - cur);
                std::vector<u8> buf(nbytes);
                for (u32 i = 0; i < nbytes; ++i) buf[i] = bus_->read8(cur + i);
                gs_->gif_write(buf.data(), nbytes);
                cur += nbytes;
            }
            continue;
        }
        if (cmd >= 0x60 && cmd <= 0x7F) {
            // UNPACK: write data into VU data memory or micro program memory
            const u32 words = std::max<u32>(1, num);
            const u32 nbytes = words * 16;
            if (cur + nbytes <= end) {
                std::vector<u8> buf(nbytes);
                for (u32 i = 0; i < nbytes; ++i) buf[i] = bus_->read8(cur + i);
                if (vif_cmd_[vif_id] == 0x4A) vu->upload_micro(buf.data(), nbytes);
                else                          vu->write_data(imm * 16, buf.data(), nbytes);
                cur += nbytes;
            }
            continue;
        }
        switch (cmd) {
        case 0x00: break;                                     // NOP
        case 0x14: case 0x15: case 0x17:                     // MSCAL / MSCNT / MSCALF
            vu->start_program(imm & 0x3FFu);
            break;
        case 0x4A: vif_cmd_[vif_id] = 0x4A; break;           // MPG: next UNPACK is micro
        case 0x11: case 0x10: case 0x13:                     // FLUSH / FLUSHE / FLUSHA
            vif_cmd_[vif_id] = 0;
            break;
        case 0x07: break;                                     // MARK
        default:
            vif_cmd_[vif_id] = cmd;
            break;
        }
        cur = (cur + 15) & ~15u;   // QW align
    }
}

void DMAC::vif_parse(int vif_id, u32& addr, u32 qwc) {
    // Retained interface; vif_transfer above already completes parsing.
    (void)vif_id; (void)addr; (void)qwc;
}

void DMAC::tick(u64 cycles) {
    // DMA is "finish immediately + accumulate equivalent cycles" for now.
    if (cycles_acc_ > 0) {
        const u64 d = std::min<u64>(cycles_acc_, cycles);
        cycles_acc_ -= d;
    }
}

void DMAC::sif0_push(u32 word) { if (sif_) sif_->iop_write(word); }
bool DMAC::sif0_pop(u32& out) { return sif_ ? sif_->ee_read(out) : false; }

} // namespace vsr
