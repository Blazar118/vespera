// =============================================================================
//  VESPERA PS2 emulator -- EE-side PATH3 DMA link (VIF1 -> GIF -> GS)
//  File: include/vsr/gs_dma.h
//
//  This module is an independent observation / feed layer between the DMAC and
//  the existing GS GIF parser. It owns no simulator core: it reads EE RAM
//  through the Bus, decodes the GIF packet chain (PACKED / REGLIST / IMAGE
//  tags, EOP handling), and hands the raw qword stream to the existing
//  GS::gif_write() entry point in src/gs.cpp.
//
//  Real-path vs synthetic-path separation:
//    * real_* counters are fed only by on_dmac_trigger(), i.e. the live DMAC
//      STR trigger hook.
//    * synth_* counters are fed only by run_synthetic_self_test(), which builds
//      GIF packets in a local buffer. The two halves are never merged.
//
//  Wiring status (see NOTES_g7.md): the DMAC in src/dmac.cpp does not yet call
//  on_dmac_trigger(). The real-path hook entry point exists here and is ready
//  to be invoked from DMAC::start_channel(); until that central change lands,
//  real_triggers / real_pkts stay zero and only the synthetic self-test proves
//  the chain end to end.
// =============================================================================
#pragma once

#include "vsr/common.h"
#include <vector>

namespace vsr {

class Bus;
class GS;
class EE;

// -----------------------------------------------------------------------------
// Split statistics. Real and synthetic counters are kept apart on purpose: the
// probe must not report a synthetic packet as a real game packet.
// -----------------------------------------------------------------------------
struct GsDmaStats {
    // Live DMAC trigger path (ch1 VIF1, ch2 GIF / PATH3).
    u64 real_triggers = 0;   // DMAC STR triggers observed through the hook
    u64 real_pkts     = 0;   // GIF packets dispatched to the GS (real path)
    u64 real_qw       = 0;   // qwords fed to the GS (real path)
    u64 real_packed   = 0;   // PACKED (FLG 0) packets
    u64 real_reglist  = 0;   // REGLIST (FLG 1) packets
    u64 real_image    = 0;   // IMAGE (FLG 2/3) packets
    u64 real_eop      = 0;   // packets carrying the EOP flag
    u64 real_errors   = 0;   // chain parse / bounds failures

    // Built-in synthetic self-test path.
    u64 synth_pkts    = 0;
    u64 synth_qw      = 0;
    u64 synth_packed  = 0;
    u64 synth_reglist = 0;
    u64 synth_image   = 0;
    u64 synth_eop     = 0;
};

// Snapshot of one DMAC channel's stored MMIO registers (read through the Bus).
struct G7ChanSnap {
    u32 chcr = 0;
    u32 madr = 0;
    u32 qwc  = 0;
    u32 tadr = 0;
    bool str = false;        // CHCR bit 8 (start)
};

class GsDmaLinker {
public:
    GsDmaLinker() = default;
    ~GsDmaLinker() = default;

    void init(Bus* bus, GS* gs, EE* ee);
    void reset();

    // -------------------------------------------------------------------------
    // DMAC trigger hook entry.
    // Called when DMAC channel <ch> raises CHCR.STR.
    //   ch 1 = VIF1, ch 2 = GIF (PATH3), ch 3 = fromIPU (observation only).
    // Reads the GIF packet chain at madr for qwc qwords from EE RAM and feeds
    // the GS through GS::gif_write(). Returns the number of GIF packets the
    // chain walk dispatched to the GS.
    // -------------------------------------------------------------------------
    u64 on_dmac_trigger(int ch, u32 madr, u32 qwc, u32 chcr);

    // Best-effort poll of a channel's stored registers through the Bus MMIO.
    // STR may already have been cleared by DMAC::transfer() by the time the
    // probe samples; this reports whatever register values are stored.
    void poll_channel_snapshot(int ch, G7ChanSnap& out) const;

    // Built-in self test: synthesize one PACKED, two REGLIST and one IMAGE
    // packet, feed the GS through the same parsing/feeding path, and verify
    // the GS probe counters moved as expected. Returns true when every check
    // passed. Synthetic packets only touch synth_* counters.
    bool run_synthetic_self_test();

    const GsDmaStats& stats() const { return st_; }

    // Print a two-section summary (real path / synth path) through the logger.
    void log_summary(const char* tag) const;

private:
    // Read qwc qwords from EE RAM at addr, walk the GIF chain, feed the GS.
    void feed_real_span(u32 addr, u32 qwc);

    // Feed an already-local byte buffer to the GS. synthetic selects which
    // counter section the chain walk accumulates into.
    void feed_buffer(const std::vector<u8>& buf, bool synthetic);

    // Decode the GIF tag chain inside buf[0..bytes). Returns the number of
    // packets parsed; updates pkt/qw counters in the selected section.
    void walk_chain(const u8* buf, u32 bytes, bool synthetic,
                    u32& out_pkts, u32& out_qw);

    // Append one 128-bit (16 byte) qword to a little-endian byte buffer.
    static void append_qw(std::vector<u8>& buf, u64 lo, u64 hi);

    Bus* bus_ = nullptr;
    GS*  gs_ = nullptr;
    EE*  ee_ = nullptr;
    GsDmaStats st_;

    // Chain walk guard against a runaway tag loop inside the guest data.
    static constexpr u32 kMaxChainPackets = 4096u;
};

} // namespace vsr
