// =============================================================================
//  VESPERA PS2 emulator -- EE-side PATH3 DMA link implementation
//  File: src/gs_dma.cpp
//
//  Decodes GIF tag chains coming from the DMAC (ch1 VIF1 / ch2 GIF) and feeds
//  the existing GS GIF parser through GS::gif_write(). This file does not touch
//  any core module: it reads memory through the Bus and calls public GS entry
//  points only.
// =============================================================================
#include "vsr/gs_dma.h"
#include "vsr/bus.h"
#include "vsr/gs.h"
#include "vsr/ee.h"
#include "vsr/logger.h"
#include <cstring>

namespace vsr {

// DMAC channel page bases (absolute EE physical address), mirroring the table
// in src/dmac.cpp. Only ch1/ch2/ch3 are observed by this linker, but the full
// table keeps channel indexes aligned with the DMAC.
static constexpr u32 kChCount = 10;
static const u32 kChPage[kChCount] = {
    0x10008000u, // 0 VIF0
    0x10009000u, // 1 VIF1
    0x1000A000u, // 2 GIF (PATH3)
    0x1000B000u, // 3 fromIPU
    0x1000B400u, // 4 toIPU
    0x1000C000u, // 5 SIF0
    0x1000C400u, // 6 SIF1
    0x1000C800u, // 7 SIF2
    0x1000D000u, // 8 fromSPR
    0x1000D400u  // 9 toSPR
};

// Channel-internal register offsets (same layout as src/dmac.cpp).
static constexpr u32 kRegCHCR = 0x00, kRegMADR = 0x10, kRegQWC = 0x20, kRegTADR = 0x30;

// -----------------------------------------------------------------------------
// GIF tag field encoders. Tag layout (128 bit, little-endian):
//   lo: NLOOP[0:14] EOP[15] PRE[16] PRIM[47:57] FLG[58:59] NREG[60:63]
//   hi: regs[0..15], 4 bits each
// -----------------------------------------------------------------------------
static u64 make_tag_lo(u32 nloop, bool eop, bool pre, u32 prim, u32 flg, u32 nreg) {
    return static_cast<u64>(nloop & 0x7FFF)
         | (static_cast<u64>(eop ? 1 : 0) << 15)
         | (static_cast<u64>(pre ? 1 : 0) << 16)
         | (static_cast<u64>(prim & 0x7FFu) << 47)
         | (static_cast<u64>(flg & 3u) << 58)
         | (static_cast<u64>(nreg & 0xFu) << 60);
}

static u64 make_tag_hi(const u32 regs[16]) {
    u64 hi = 0;
    for (int i = 0; i < 16; ++i)
        hi |= static_cast<u64>(regs[i] & 0xFu) << (i * 4);
    return hi;
}

void GsDmaLinker::append_qw(std::vector<u8>& buf, u64 lo, u64 hi) {
    u8 tmp[16];
    wr64(tmp, lo);
    wr64(tmp + 8, hi);
    buf.insert(buf.end(), tmp, tmp + 16);
}

void GsDmaLinker::init(Bus* bus, GS* gs, EE* ee) {
    bus_ = bus;
    gs_  = gs;
    ee_  = ee;
    reset();
}

void GsDmaLinker::reset() {
    st_ = GsDmaStats{};
}

// -----------------------------------------------------------------------------
// Real DMAC trigger hook.
// -----------------------------------------------------------------------------
u64 GsDmaLinker::on_dmac_trigger(int ch, u32 madr, u32 qwc, u32 chcr) {
    if (ch < 0 || ch >= static_cast<int>(kChCount)) {
        ++st_.real_errors;
        return 0;
    }
    ++st_.real_triggers;
    VSR_INFO(GS, "G7 DMAC trigger ch=%d MADR=0x%08X QWC=%u CHCR=0x%08X",
             ch, madr, qwc, chcr);
    feed_real_span(madr, qwc);
    return st_.real_pkts;
}

void GsDmaLinker::feed_real_span(u32 addr, u32 qwc) {
    if (!bus_ || !gs_) { ++st_.real_errors; return; }
    if (qwc == 0) return;

    const u32 bytes = qwc * 16u;
    std::vector<u8> buf(bytes);
    for (u32 i = 0; i < bytes; ++i)
        buf[i] = bus_->read8(addr + i);

    feed_buffer(buf, false);
}

// -----------------------------------------------------------------------------
// Feed a local buffer: walk the tag chain for statistics/peeking, then hand
// the raw qword stream to the existing GS GIF parser.
// -----------------------------------------------------------------------------
void GsDmaLinker::feed_buffer(const std::vector<u8>& buf, bool synthetic) {
    if (!gs_) { ++st_.real_errors; return; }

    u32 pkts = 0, qw = 0;
    walk_chain(buf.data(), static_cast<u32>(buf.size()), synthetic, pkts, qw);

    // The GS performs its own tag decode; this just hands over the whole span.
    gs_->gif_write(buf.data(), static_cast<u32>(buf.size()));
}

// -----------------------------------------------------------------------------
// GIF chain walk. Independent observation of the stream; it mirrors the tag
// layout parsed by GS::parse_giftag in src/gs.cpp.
// -----------------------------------------------------------------------------
void GsDmaLinker::walk_chain(const u8* buf, u32 bytes, bool synthetic,
                              u32& out_pkts, u32& out_qw) {
    out_pkts = 0;
    out_qw = 0;
    if (!buf || bytes < 16) {
        if (!synthetic) ++st_.real_errors;
        return;
    }

    u32 off = 0;
    u32 guard = 0;

    while (off + 16 <= bytes) {
        const u64 lo = rd64(buf + off);
        const u64 hi = rd64(buf + off + 8);

        const u32 nloop = static_cast<u32>(lo & 0x7FFFu);
        const bool eop = ((lo >> 15) & 1u) != 0;
        const bool pre  = ((lo >> 16) & 1u) != 0;
        const u32 prim  = static_cast<u32>((lo >> 47) & 0x7FFu);
        const u32 flg  = static_cast<u32>((lo >> 58) & 3u);
        const u32 nreg = static_cast<u32>((lo >> 60) & 0xFu);

        u32 regs[16] = {};
        for (int i = 0; i < 16; ++i)
            regs[i] = static_cast<u32>((hi >> (i * 4)) & 0xFu);

        if (nloop == 0) break;  // zero-length packet: stop the walk.

        // PRE adds one extra qword carrying the inline PRIM value.
        const u32 data_qw = nloop + (pre ? 1u : 0u);
        const u32 data_bytes = data_qw * 16u;
        if (off + 16u + data_bytes > bytes) {
            if (!synthetic) ++st_.real_errors;
            break;
        }

        // First data qword low 64 bits, for the register-value evidence log.
        const u64 first_data = (off + 16 <= bytes) ? rd64(buf + off + 16) : 0;

        if (synthetic) {
            ++st_.synth_pkts;
            st_.synth_qw += 1u + data_qw;
            if (flg == 0) ++st_.synth_packed;
            else if (flg == 1) ++st_.synth_reglist;
            else ++st_.synth_image;
            if (eop) ++st_.synth_eop;
        } else {
            ++st_.real_pkts;
            st_.real_qw += 1u + data_qw;
            if (flg == 0) ++st_.real_packed;
            else if (flg == 1) ++st_.real_reglist;
            else ++st_.real_image;
            if (eop) ++st_.real_eop;
        }

        VSR_INFO(GS, "G7 %s pkt#%u tag nloop=%u flg=%u nreg=%u prim=0x%X eop=%d pre=%d regs[0]=0x%X data0=0x%016llX",
                 synthetic ? "SYNTH" : "REAL",
                 out_pkts, nloop, flg, nreg, prim, eop ? 1 : 0, pre ? 1 : 0,
                 regs[0], (unsigned long long)first_data);

        off += 16u + data_bytes;
        ++out_pkts;
        out_qw += 1u + data_qw;

        // EOP only marks end-of-packet to the GS (finish current packet, set the
        // FINISH state); the remaining qword stream may hold further tags, so
        // keep walking until the buffer ends or the runaway guard trips.
        if (++guard >= kMaxChainPackets) {
            if (!synthetic) ++st_.real_errors;
            break;
        }
    }
}

// -----------------------------------------------------------------------------
// Best-effort channel register poll through the Bus MMIO window.
// -----------------------------------------------------------------------------
void GsDmaLinker::poll_channel_snapshot(int ch, G7ChanSnap& out) const {
    out = G7ChanSnap{};
    if (!bus_ || ch < 0 || ch >= static_cast<int>(kChCount)) return;
    const u32 page = kChPage[ch];
    out.chcr = bus_->read32(page + kRegCHCR);
    out.madr = bus_->read32(page + kRegMADR);
    out.qwc  = bus_->read32(page + kRegQWC);
    out.tadr = bus_->read32(page + kRegTADR);
    out.str  = ((out.chcr >> 8) & 1u) != 0;
}

// -----------------------------------------------------------------------------
// Built-in synthetic self test.
//
// Packet layout (little-endian 128-bit qwords):
//   P1 PACKED  : NREG=2 regs={RGBAQ, XYZ2}, NLOOP=1, EOP=1
//   P2 REGLIST : NREG=1 regs={PRIM},       NLOOP=1, EOP=0
//   P3 REGLIST : NREG=1 regs={RGBAQ},      NLOOP=1, EOP=1
//   P4 IMAGE   : FLG=2,                     NLOOP=2, EOP=1
// -----------------------------------------------------------------------------
bool GsDmaLinker::run_synthetic_self_test() {
    if (!gs_) return false;

    const GsProbeStats before = gs_->probe_stats();
    const u64 synth_pkts_before = st_.synth_pkts;
    const u64 synth_qw_before   = st_.synth_qw;

    std::vector<u8> buf;

    // P1: PACKED, RGBAQ + XYZ2 vertex pair.
    {
        u32 regs[16] = {};
        regs[0] = 0x01; // GIF_RGBAQ
        regs[1] = 0x05; // GIF_XYZ2
        append_qw(buf, make_tag_lo(1, true, false, 3, 0, 2), make_tag_hi(regs));
        append_qw(buf, 0xFF804020ull, 0x1000000002000100ull);
    }
    // P2: REGLIST, set PRIM = triangle (EOP=0, chain continues).
    {
        u32 regs[16] = {};
        regs[0] = 0x00; // GIF_PRIM
        append_qw(buf, make_tag_lo(1, false, false, 3, 1, 1), make_tag_hi(regs));
        append_qw(buf, 0x00000003ull, 0ull);
    }
    // P3: REGLIST, RGBAQ (EOP=1).
    {
        u32 regs[16] = {};
        regs[0] = 0x01; // GIF_RGBAQ
        append_qw(buf, make_tag_lo(1, true, false, 3, 1, 1), make_tag_hi(regs));
        append_qw(buf, 0x10203040ull, 0ull);
    }
    // P4: IMAGE, two pixel qwords.
    {
        u32 regs[16] = {};
        append_qw(buf, make_tag_lo(2, true, false, 0, 2, 0), make_tag_hi(regs));
        append_qw(buf, 0x1122334455667788ull, 0x99AABBCCDDEEFF00ull);
        append_qw(buf, 0xAABBCCDDEEFF0011ull, 0x2233445566778899ull);
    }

    feed_buffer(buf, true);

    const GsProbeStats after = gs_->probe_stats();

    const u64 d_gs_pkt = after.gif_packets - before.gif_packets;
    const u64 d_gs_qw  = after.gif_qwords  - before.gif_qwords;
    const u64 d_prim   = after.prim_reg    - before.prim_reg;
    const u64 d_synth_pkt = st_.synth_pkts - synth_pkts_before;
    const u64 d_synth_qw  = st_.synth_qw   - synth_qw_before;

    bool ok = true;
    auto check = [&](bool cond, const char* what) {
        if (!cond) { ok = false; VSR_ERROR(GS, "G7 SYNTH FAIL: %s", what); }
    };

    check(st_.synth_packed  == 1, "PACKED packet count != 1");
    check(st_.synth_reglist == 2, "REGLIST packet count != 2");
    check(st_.synth_image    == 1, "IMAGE packet count != 1");
    check(st_.synth_eop      == 3, "EOP packet count != 3");
    check(d_synth_pkt == 4, "synth packet count != 4");
    check(d_gs_pkt >= 4, "GS gif_packets delta < 4");
    check(d_gs_qw >= d_synth_qw, "GS gif_qwords delta < synth qwords");
    check(d_prim >= 1, "no GIF_PRIM register write reached GS");

    VSR_INFO(GS, "G7 SYNTH self-test: packets=%llu qw=%llu gs_pkt=%llu gs_qw=%llu prim_reg=%llu -> %s",
             (unsigned long long)d_synth_pkt, (unsigned long long)d_synth_qw,
             (unsigned long long)d_gs_pkt, (unsigned long long)d_gs_qw,
             (unsigned long long)d_prim, ok ? "PASS" : "FAIL");
    return ok;
}

void GsDmaLinker::log_summary(const char* tag) const {
    VSR_INFO(GS, "G7 SUMMARY [%s] REAL: triggers=%llu pkt=%llu qw=%llu packed=%llu reglist=%llu image=%llu eop=%llu errors=%llu",
             tag,
             (unsigned long long)st_.real_triggers, (unsigned long long)st_.real_pkts,
             (unsigned long long)st_.real_qw, (unsigned long long)st_.real_packed,
             (unsigned long long)st_.real_reglist, (unsigned long long)st_.real_image,
             (unsigned long long)st_.real_eop, (unsigned long long)st_.real_errors);
    VSR_INFO(GS, "G7 SUMMARY [%s] SYNTH: pkt=%llu qw=%llu packed=%llu reglist=%llu image=%llu eop=%llu",
             tag,
             (unsigned long long)st_.synth_pkts, (unsigned long long)st_.synth_qw,
             (unsigned long long)st_.synth_packed, (unsigned long long)st_.synth_reglist,
             (unsigned long long)st_.synth_image, (unsigned long long)st_.synth_eop);
}

} // namespace vsr
