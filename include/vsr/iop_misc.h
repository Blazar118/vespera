// =============================================================================
//  VESPERA PS2 emulator - G6 misc IOP module stubs
//  File: include/vsr/iop_misc.h
//
//  Scope (task G6): minimal "return-able" HLE stubs for the seven boot IOP
//  modules that ship as entry-less IRX images in IOPRP300.IMG:
//
//    LOADCORE / LOADFILE / EESYNC / TIMEMANI / ROMDRV / SYSCLIB / STDIO
//
//  On real hardware these modules expose exported symbols that other modules
//  resolve by name through the .iopmod export/import tables. The ELF resolver
//  itself (G2) is still being wired up; this module provides a name-keyed
//  registry the resolver can consult once it lands. It deliberately stays
//  standalone: it does not touch Bus / EE / IOP internals and has no Windows
//  dependency, so it can be exercised by a pure unit test.
//
//  Semantics summary:
//    * TIMEMANI  - monotonic tick / seconds counters advanced by iop_misc_advance.
//    * EESYNC    - ee_sync / isceKickOff ack stubs.
//    * ROMDRV    - rom0: device driver entry stubs; rom0 listing mirrors the
//                  IOPRP300 romdir record names.
//    * STDIO     - printf/puts/putchar family routed to the host log sink.
//    * LOADCORE  - module lifecycle / library registration success stubs.
//    * LOADFILE  - file load success stubs.
//    * SYSCLIB   - libc-family candidates; see kind and NOTES_g6.md.
// =============================================================================
#pragma once

#include "vsr/common.h"
#include <string>
#include <vector>

namespace vsr {

// Semantic family of one G6 stub. Drives the default return value of the
// direct-call dispatcher.
enum class IopMiscKind : u32 {
    Success,      // returns 0 (success) or a benign default id
    EeSync,       // EESYNC handshake ack
    TimeTick,     // TIMEMANI monotonic 32-bit tick
    TimeSeconds,  // TIMEMANI wall-clock seconds
    RomDriver,    // ROMDRV rom0 device entry point
    StdioLog,     // STDIO output -> host log sink
    LibcPure,     // SYSCLIB libc family (host libc once guest buffers are wired)
};

// One registry entry: an exported symbol we provide a stub for.
struct IopMiscStub {
    const char* rom_module;   // romdir module name, e.g. "LOADCORE"
    const char* table_name;   // internal export-table name, e.g. "loadcore"
    const char* symbol;       // exported symbol name (name-keyed for G2 resolver)
    IopMiscKind kind;
};

// Full G6 stub registry (static, name-keyed).
const std::vector<IopMiscStub>& iop_misc_registry();

// Measured export-table counts parsed out of IOPRP300.IMG (0x41C00000 export
// magic). One row per export table found inside a G6 module window.
struct IopMiscMeasure {
    std::string rom_module;
    std::string table_name;
    int export_fptrs;
};

const std::vector<IopMiscMeasure>& iop_misc_measured();

// One coverage row for a G6 module.
struct IopMiscRow {
    std::string rom_module;
    int total_exports;                       // measured fptr count from the image
    int stubbed;                             // registry entries for this module
    std::vector<std::string> covered;        // named stubs present in the registry
    std::vector<std::string> missing;       // measured ordinals without a named stub
};

// Build the per-module coverage report (covered / total).
std::vector<IopMiscRow> iop_misc_coverage();

// Host log sink signature. Replacing the default redirects STDIO stub output.
using IopMiscLogSink = void (*)(const char* line);

// Install a host log sink. nullptr restores the default (stderr) sink.
void iop_misc_set_log_sink(IopMiscLogSink sink);

// Direct HLE call entry. The future G2 resolver resolves module + symbol to a
// guest address and invokes the stub with guest words a0..a3. Returns the
// guest-visible result word. Unknown symbols return 0 and are reported missing.
u32 iop_misc_call(const char* rom_module, const char* symbol,
                  u32 a0 = 0, u32 a1 = 0, u32 a2 = 0, u32 a3 = 0);

// TIMEMANI counters. iop_misc_advance feeds IOP cycles so ticks advance.
u64  iop_misc_ticks();
u32  iop_misc_seconds();
void iop_misc_advance(u32 cycles);

// ROMDRV: rom0 entry names (mirror of the IOPRP300 romdir records).
const std::vector<std::string>& rom0_entries();

// Reset all internal counters and call counters.
void iop_misc_reset();

// =============================================================================
// Round 2: ordinal-keyed IOP ROM kernel library stubs
//
// The five libraries below are resolved by ordinal (DECLARE_IMPORT number),
// not by symbol name: intrman / dmacman / heaplib / secrman / vblank. Their
// import tables carry only {jump, fno} pairs; the fno low 16 bits are the
// ordinal. The G2 resolver hands (table name, ordinal) to this layer.
// =============================================================================

// Behavior category of one ordinal stub.
enum class IopOrdKind : u32 {
    BareSuccess,      // bare return, no state; result = 0 (ack / status)
    BareGetter,       // bare return, no state; result = 0 (register/value read)
    SemanticId,       // returns a monotonically increasing handler id (>0)
    SemanticHandle,   // returns a non-zero benign heap/handle id (>0)
    SemanticPtr,      // returns a fixed non-zero benign block pointer
    SemanticFreeSize, // returns a fixed benign free-bytes count
    SemanticSuspend,  // suspend state; documented no-write in this standalone layer
};

// One ordinal registry entry.
struct IopOrdinalStub {
    const char* lib;     // internal import-table name, e.g. "intrman"
    int ord;             // export ordinal (DECLARE_IMPORT number)
    const char* name;    // resolved ps2sdk symbol name (best-effort)
    IopOrdKind kind;
    bool semantic;       // true = light semantic state; false = bare return stub
};

// Full ordinal stub registry (static, keyed by lib + ordinal).
const std::vector<IopOrdinalStub>& iop_misc_ordinal_registry();

// Look up an ordinal stub. Returns nullptr when no stub exists for the pair.
const IopOrdinalStub* iop_misc_find_ordinal(const char* lib, int ord);

// Ordinal-keyed direct HLE call. ra_in is the saved guest return address; the
// stub never clobbers it, so ra_out copies ra_in unchanged. Returns the guest
// result word. A miss logs "NOPROVIDER <lib>#<ord>" to the sink, increments
// the miss counter, and returns 0 instead of silently dropping the call.
u32 iop_misc_call_ordinal(const char* lib, int ord,
                          u32 a0, u32 a1, u32 a2, u32 a3,
                          u32 ra_in, u32& ra_out);

// Convenience overload without the ra preservation probe.
u32 iop_misc_call_ordinal(const char* lib, int ord,
                          u32 a0 = 0, u32 a1 = 0, u32 a2 = 0, u32 a3 = 0);

// Number of NOPROVIDER misses recorded since the last reset.
u32 iop_misc_miss_count();

} // namespace vsr
