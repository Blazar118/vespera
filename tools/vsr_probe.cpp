// vsr_probe —— 控制台探针：装上 BIOS/ISO，跑 N 帧，每帧打印 EE / IOP 位置。
// 用途：给「IOP cache 隔离（CCR）」这类核心改动做 A/B 对照，只看真实计数。
//
// 用法：vsr_probe.exe <exe目录> <iso路径> <帧数> [--no-fastboot]
#include "vsr/emulator.h"
#include "vsr/ee.h"
#include "vsr/iop.h"
#include "vsr/logger.h"
#include "vsr/bus.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>

int main(int argc, char** argv) {
    if (argc < 4) {
        std::fprintf(stderr, "usage: vsr_probe <exe_dir> <iso> <frames> [--no-fastboot]\n");
        return 2;
    }
    const std::string exe_dir = argv[1];
    const std::string iso     = argv[2];
    const int   frames        = std::atoi(argv[3]);
    const bool  no_fastboot   = (argc > 4 && std::strcmp(argv[4], "--no-fastboot") == 0);

    vsr::Emulator emu;
    if (!emu.init(exe_dir, iso)) { std::printf("RESULT init=FAIL\n"); return 1; }
    if (no_fastboot) emu.config().fast_boot = false;

    const bool has_bios = emu.config().find_bios();
    std::printf("bios=%s\n", has_bios ? "found" : "missing");
    if (!has_bios) return 1;
    if (!emu.load_bios()) { std::printf("RESULT load_bios=FAIL\n"); return 1; }
    if (!emu.mount_iso(iso)) { std::printf("RESULT mount_iso=FAIL\n"); return 1; }
    if (emu.config().fast_boot) {
        const bool fb = emu.fast_boot();
        std::printf("fast_boot=%s\n", fb ? "ok" : "FAIL");
    }

    const bool want_dump = (argc > 4 && std::strcmp(argv[4], "--dump") == 0);
    // --irq2: deliver INTC bit 2 once per frame, to test whether the guest's
    // spin loop at EE 0x00317570 is really waiting for that interrupt.
    const bool irq2 = (argc > 4 && std::strcmp(argv[4], "--irq2") == 0);
    for (int i = 0; i < frames; ++i) {
        if (irq2) emu.ee()->raise_interrupt(0x4u);
        emu.run_frame();
        std::printf("frame %d EE=%016llX IOP=%08X IOPinsn=%llu I_STAT=%08X\n", i,
                    (unsigned long long)emu.ee()->pc(), emu.iop()->pc(),
                    (unsigned long long)emu.iop()->instructions(), emu.ee()->i_stat());
        std::fflush(stdout);
    }
    if (want_dump) {
        const vsr::u32 pc = static_cast<vsr::u32>(emu.ee()->pc()) & 0x1FFFFFFFu;
        vsr::u32 base = (pc - 0x80u) & ~3u;
        if (argc > 5) base = static_cast<vsr::u32>(std::strtoul(argv[5], nullptr, 16));
        std::printf("DUMP EE 0x%08X..0x%08X pc=0x%08X\n", base, base + 0x140u, pc);
        for (vsr::u32 a = base; a < base + 0x140u; a += 4) {
            const vsr::u32 w = emu.bus()->read32(a);
            std::printf("%08X: %08X        (v1=%08X)\n", a, w, emu.bus()->read32(a));
        }
    }
    std::printf("RESULT frames=%d iop_pc=%08X iop_insn=%llu\n", frames, emu.iop()->pc(),
                (unsigned long long)emu.iop()->instructions());
    return 0;
}
