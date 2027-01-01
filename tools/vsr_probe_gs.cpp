// vsr_probe_gs —— GS-side quantitative probe.
//
// Observational only: this probe does not change any rendering behavior. It
// reports, per frame, the GIF channel packet counts, pixel writes, VRAM
// nonzero ratio, vblank / GS-irq counts, plus the EE/IOP PC and INTC snapshot
// so the EE line and the GS line can align frame by frame.
//
// Usage: vsr_probe_gs.exe <exe_dir> <iso> <frames>
#include "vsr/emulator.h"
#include "vsr/ee.h"
#include "vsr/iop.h"
#include "vsr/gs.h"
#include "vsr/bus.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

// Fraction of VRAM u32 words that are nonzero. One pass over 4MB per frame;
// 1M words is cheap enough to run every frame without throttling the probe.
static double vram_nonzero_ratio(const vsr::GS* gs) {
    const vsr::u32* w = reinterpret_cast<const vsr::u32*>(gs->vram());
    const vsr::u32 words = vsr::GS::VRAM_WORDS;
    vsr::u32 nz = 0;
    for (vsr::u32 i = 0; i < words; ++i) {
        if (w[i] != 0u) ++nz;
    }
    return static_cast<double>(nz) / static_cast<double>(words);
}

int main(int argc, char** argv) {
    if (argc < 4) {
        std::fprintf(stderr, "usage: vsr_probe_gs <exe_dir> <iso> <frames>\n");
        return 2;
    }
    const std::string exe_dir = argv[1];
    const std::string iso     = argv[2];
    const int frames          = std::atoi(argv[3]);

    vsr::Emulator emu;
    if (!emu.init(exe_dir, iso)) { std::printf("RESULT init=FAIL\n"); return 1; }

    const bool has_bios = emu.config().find_bios();
    std::printf("bios=%s\n", has_bios ? "found" : "missing");
    if (!has_bios) return 1;
    if (!emu.load_bios()) { std::printf("RESULT load_bios=FAIL\n"); return 1; }
    if (!emu.mount_iso(iso)) { std::printf("RESULT mount_iso=FAIL\n"); return 1; }
    if (emu.config().fast_boot) {
        const bool fb = emu.fast_boot();
        std::printf("fast_boot=%s\n", fb ? "ok" : "FAIL");
    }

    vsr::GsProbeStats prev;
    vsr::u64 tot_pkt = 0, tot_qw = 0, tot_draw = 0, tot_px = 0, tot_irq = 0;
    int first_pkt = -1, first_draw = -1, first_px = -1;
    double max_nz = 0.0;

    for (int i = 0; i < frames; ++i) {
        emu.run_frame();
        vsr::GS* gs = emu.gs();
        vsr::EE* ee = emu.ee();
        const vsr::GsProbeStats& s = gs->probe_stats();

        const vsr::u64 d_pkt   = s.gif_packets   - prev.gif_packets;
        const vsr::u64 d_qw    = s.gif_qwords    - prev.gif_qwords;
        const vsr::u64 d_preg  = s.prim_reg      - prev.prim_reg;
        const vsr::u64 d_nop   = s.nop_reg       - prev.nop_reg;
        const vsr::u64 d_tr    = s.transfer_cmd   - prev.transfer_cmd;
        const vsr::u64 d_img   = s.image_pkt      - prev.image_pkt;
        const vsr::u64 d_draw  = s.prim_drawn     - prev.prim_drawn;
        const vsr::u64 d_px    = s.pixels_written - prev.pixels_written;
        const vsr::u64 d_pres  = s.frame_presented - prev.frame_presented;
        const vsr::u64 d_vb    = s.vblank         - prev.vblank;
        const vsr::u64 d_irq   = s.irq_raised     - prev.irq_raised;
        prev = s;

        const vsr::u32 istat = ee->i_stat();
        const vsr::u32 imask = ee->i_mask();
        const double nz = vram_nonzero_ratio(gs);

        tot_pkt += d_pkt; tot_qw += d_qw; tot_draw += d_draw; tot_px += d_px; tot_irq += d_irq;
        if (first_pkt  < 0 && d_pkt  > 0) first_pkt  = i;
        if (first_draw < 0 && d_draw > 0) first_draw = i;
        if (first_px   < 0 && d_px   > 0) first_px   = i;
        if (nz > max_nz) max_nz = nz;

        const vsr::u32 display1 = gs->display1_reg();
        // INT_GS = bit0, INT_VB_ON = bit2 (memmap.h)
        std::printf(
            "FRAME f=%d EE=%016llX IOP=%08X "
            "pkt=%llu qw=%llu prim_reg=%llu nop=%llu transfer=%llu image=%llu "
            "draw=%llu px=%llu present=%llu ready=%d "
            "vram_nz=%.4f vblank=%llu irq=%llu "
            "istat=%08X imask=%08X istat_g=%d istat_vb=%d imask_g=%d imask_vb=%d "
            "disp_en=%d display1=%08X\n",
            i,
            (unsigned long long)ee->pc(), emu.iop()->pc(),
            (unsigned long long)d_pkt, (unsigned long long)d_qw,
            (unsigned long long)d_preg, (unsigned long long)d_nop,
            (unsigned long long)d_tr, (unsigned long long)d_img,
            (unsigned long long)d_draw, (unsigned long long)d_px,
            (unsigned long long)d_pres, gs->frame_ready() ? 1 : 0,
            nz,
            (unsigned long long)d_vb, (unsigned long long)d_irq,
            istat, imask,
            (istat >> 0) & 1, (istat >> 2) & 1,
            (imask >> 0) & 1, (imask >> 2) & 1,
            display1 & 1, display1);
        std::fflush(stdout);
    }

    const char* verdict = (tot_draw == 0 && tot_px == 0) ? "NO_DRAW" : "DRAW";
    std::printf(
        "SUMMARY frames=%d first_pkt_frame=%d first_draw_frame=%d first_px_frame=%d "
        "total_pkt=%llu total_qw=%llu total_draw=%llu total_px=%llu total_irq=%llu "
        "max_vram_nz=%.4f verdict=%s\n",
        frames, first_pkt, first_draw, first_px,
        (unsigned long long)tot_pkt, (unsigned long long)tot_qw,
        (unsigned long long)tot_draw, (unsigned long long)tot_px,
        (unsigned long long)tot_irq, max_nz, verdict);
    return 0;
}
