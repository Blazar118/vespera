// =============================================================================
//  VESPERA PS2 emulator - G6 misc IOP module stubs
//  File: src/iop_misc.cpp
//
//  See include/vsr/iop_misc.h for the scope. This translation unit is kept
//  dependency-free: only the public header and the C standard library are used,
//  so the stubs can be exercised by a standalone unit test without Bus / EE /
//  IOP objects.
// =============================================================================
#include "vsr/iop_misc.h"

#include <cstdio>
#include <cstring>
#include <unordered_map>

namespace vsr {

// -----------------------------------------------------------------------------
// Stub registry
//
// rom_module  : romdir entry name from the IOPRP300.IMG container
// table_name  : internal name carried by the .iopmod export table
// symbol      : exported symbol name the G2 ELF resolver will match by name
// kind        : stub family, drives the dispatcher's default return value
// -----------------------------------------------------------------------------
static const IopMiscStub kRegistry[] = {
    // ---- LOADCORE (internal export table: loadcore) -------------------------
    {"LOADCORE", "loadcore", "RegisterLibraryEntries",      IopMiscKind::Success},
    {"LOADCORE", "loadcore", "ReleaseLibraryEntries",      IopMiscKind::Success},
    {"LOADCORE", "loadcore", "RegisterModule",              IopMiscKind::Success},
    {"LOADCORE", "loadcore", "ReleaseModule",              IopMiscKind::Success},
    {"LOADCORE", "loadcore", "LinkLibraryEntries",         IopMiscKind::Success},
    {"LOADCORE", "loadcore", "UnLinkLibraryEntries",       IopMiscKind::Success},
    {"LOADCORE", "loadcore", "RegisterNonAutoLinkEntries", IopMiscKind::Success},
    {"LOADCORE", "loadcore", "QueryLibraryEntryTable",     IopMiscKind::Success},
    {"LOADCORE", "loadcore", "FindModule",                 IopMiscKind::Success},
    {"LOADCORE", "loadcore", "FindModuleByName",           IopMiscKind::Success},
    {"LOADCORE", "loadcore", "LoadModule",                 IopMiscKind::Success},
    {"LOADCORE", "loadcore", "UnloadModule",               IopMiscKind::Success},
    {"LOADCORE", "loadcore", "StartModule",                IopMiscKind::Success},
    {"LOADCORE", "loadcore", "StopModule",                 IopMiscKind::Success},
    {"LOADCORE", "loadcore", "QueryModuleInfo",            IopMiscKind::Success},
    {"LOADCORE", "loadcore", "GetModuleId",                IopMiscKind::Success},
    {"LOADCORE", "loadcore", "GetModuleIdByName",          IopMiscKind::Success},
    {"LOADCORE", "loadcore", "SearchModule",               IopMiscKind::Success},
    {"LOADCORE", "loadcore", "FreeModule",                 IopMiscKind::Success},
    {"LOADCORE", "loadcore", "LoadStartModule",            IopMiscKind::Success},
    {"LOADCORE", "loadcore", "LoadModuleBuffer",           IopMiscKind::Success},
    {"LOADCORE", "loadcore", "FlushIcache",                IopMiscKind::Success},
    {"LOADCORE", "loadcore", "FlushDcache",                IopMiscKind::Success},
    {"LOADCORE", "loadcore", "QueryBootMode",              IopMiscKind::Success},
    {"LOADCORE", "loadcore", "LockLibraryClient",          IopMiscKind::Success},
    {"LOADCORE", "loadcore", "UnLockLibraryClient",        IopMiscKind::Success},
    {"LOADCORE", "loadcore", "AddRebootNotifyHandler",     IopMiscKind::Success},
    {"LOADCORE", "loadcore", "ProbeExecutableObject",      IopMiscKind::Success},
    {"LOADCORE", "loadcore", "LoadExecutableObject",       IopMiscKind::Success},
    {"LOADCORE", "loadcore", "SearchModuleCBByAddr",       IopMiscKind::Success},
    {"LOADCORE", "loadcore", "GetLibraryEntryTable",       IopMiscKind::Success},
    {"LOADCORE", "loadcore", "SetCacheCtrl",               IopMiscKind::Success},
    {"LOADCORE", "loadcore", "RegisterBootMode",           IopMiscKind::Success},

    // ---- LOADFILE (no export table in the image; success stubs) -------------
    {"LOADFILE", "loadfile", "LoadFile",        IopMiscKind::Success},
    {"LOADFILE", "loadfile", "LoadFileBuffer",  IopMiscKind::Success},
    {"LOADFILE", "loadfile", "UnloadFile",      IopMiscKind::Success},

    // ---- EESYNC (internal export table: eesync) -----------------------------
    {"EESYNC", "eesync", "ee_sync",       IopMiscKind::EeSync},
    {"EESYNC", "eesync", "isceKickOff",   IopMiscKind::EeSync},
    {"EESYNC", "eesync", "ee_sync_wait",  IopMiscKind::EeSync},

    // ---- TIMEMANI (internal export table: timrman) -------------------------
    {"TIMEMANI", "timrman", "getTime",        IopMiscKind::TimeTick},
    {"TIMEMANI", "timrman", "getSystemTime",  IopMiscKind::TimeSeconds},
    {"TIMEMANI", "timrman", "AddToTimer",     IopMiscKind::Success},
    {"TIMEMANI", "timrman", "DeleteTimer",     IopMiscKind::Success},
    {"TIMEMANI", "timrman", "GetSystemTime",  IopMiscKind::TimeSeconds},
    {"TIMEMANI", "timrman", "SetTimerAlarm",  IopMiscKind::Success},
    {"TIMEMANI", "timrman", "EnableTimer",    IopMiscKind::Success},
    {"TIMEMANI", "timrman", "DisableTimer",   IopMiscKind::Success},

    // ---- ROMDRV (internal export table: romdrv) -----------------------------
    {"ROMDRV", "romdrv", "romdrv_init",   IopMiscKind::RomDriver},
    {"ROMDRV", "romdrv", "romdrv_open",   IopMiscKind::RomDriver},
    {"ROMDRV", "romdrv", "romdrv_close",  IopMiscKind::RomDriver},
    {"ROMDRV", "romdrv", "romdrv_read",   IopMiscKind::RomDriver},
    {"ROMDRV", "romdrv", "romdrv_write",  IopMiscKind::RomDriver},
    {"ROMDRV", "romdrv", "romdrv_lseek",  IopMiscKind::RomDriver},
    {"ROMDRV", "romdrv", "romdrv_ioctl",  IopMiscKind::RomDriver},
    {"ROMDRV", "romdrv", "romdrv_deinit", IopMiscKind::RomDriver},

    // ---- SYSCLIB (internal export tables: sysclib + stdio) ------------------
    {"SYSCLIB", "sysclib", "memcpy",     IopMiscKind::LibcPure},
    {"SYSCLIB", "sysclib", "memmove",    IopMiscKind::LibcPure},
    {"SYSCLIB", "sysclib", "memset",     IopMiscKind::LibcPure},
    {"SYSCLIB", "sysclib", "memcmp",     IopMiscKind::LibcPure},
    {"SYSCLIB", "sysclib", "strcpy",     IopMiscKind::LibcPure},
    {"SYSCLIB", "sysclib", "strncpy",    IopMiscKind::LibcPure},
    {"SYSCLIB", "sysclib", "strcat",     IopMiscKind::LibcPure},
    {"SYSCLIB", "sysclib", "strncat",    IopMiscKind::LibcPure},
    {"SYSCLIB", "sysclib", "strcmp",     IopMiscKind::LibcPure},
    {"SYSCLIB", "sysclib", "strncmp",    IopMiscKind::LibcPure},
    {"SYSCLIB", "sysclib", "strlen",     IopMiscKind::LibcPure},
    {"SYSCLIB", "sysclib", "strchr",     IopMiscKind::LibcPure},
    {"SYSCLIB", "sysclib", "strrchr",    IopMiscKind::LibcPure},
    {"SYSCLIB", "sysclib", "strstr",     IopMiscKind::LibcPure},
    {"SYSCLIB", "sysclib", "strtol",     IopMiscKind::LibcPure},
    {"SYSCLIB", "sysclib", "strtoul",    IopMiscKind::LibcPure},
    {"SYSCLIB", "sysclib", "atoi",       IopMiscKind::LibcPure},
    {"SYSCLIB", "sysclib", "atol",       IopMiscKind::LibcPure},
    {"SYSCLIB", "sysclib", "toupper",    IopMiscKind::LibcPure},
    {"SYSCLIB", "sysclib", "tolower",    IopMiscKind::LibcPure},
    {"SYSCLIB", "sysclib", "abs",        IopMiscKind::LibcPure},
    {"SYSCLIB", "sysclib", "rand",       IopMiscKind::LibcPure},
    {"SYSCLIB", "sysclib", "srand",      IopMiscKind::LibcPure},
    {"SYSCLIB", "sysclib", "strdup",     IopMiscKind::LibcPure},
    {"SYSCLIB", "sysclib", "index",      IopMiscKind::LibcPure},
    {"SYSCLIB", "sysclib", "rindex",     IopMiscKind::LibcPure},
    {"SYSCLIB", "sysclib", "strcasecmp", IopMiscKind::LibcPure},
    {"SYSCLIB", "sysclib", "strncasecmp", IopMiscKind::LibcPure},

    // ---- STDIO (internal export table: stdio) -------------------------------
    {"STDIO", "stdio", "printf",   IopMiscKind::StdioLog},
    {"STDIO", "stdio", "puts",     IopMiscKind::StdioLog},
    {"STDIO", "stdio", "putchar",  IopMiscKind::StdioLog},
    {"STDIO", "stdio", "putc",     IopMiscKind::StdioLog},
    {"STDIO", "stdio", "fputc",    IopMiscKind::StdioLog},
    {"STDIO", "stdio", "fputs",    IopMiscKind::StdioLog},
    {"STDIO", "stdio", "fopen",    IopMiscKind::StdioLog},
    {"STDIO", "stdio", "fclose",   IopMiscKind::StdioLog},
    {"STDIO", "stdio", "fread",    IopMiscKind::StdioLog},
    {"STDIO", "stdio", "fwrite",   IopMiscKind::StdioLog},
    {"STDIO", "stdio", "fseek",    IopMiscKind::StdioLog},
    {"STDIO", "stdio", "ftell",    IopMiscKind::StdioLog},
    {"STDIO", "stdio", "fprintf",  IopMiscKind::StdioLog},
    {"STDIO", "stdio", "sprintf",  IopMiscKind::StdioLog},
    {"STDIO", "stdio", "snprintf", IopMiscKind::StdioLog},
    {"STDIO", "stdio", "vprintf",  IopMiscKind::StdioLog},
    {"STDIO", "stdio", "getchar",  IopMiscKind::StdioLog},
    {"STDIO", "stdio", "perror",   IopMiscKind::StdioLog},
    {"STDIO", "stdio", "fflush",   IopMiscKind::StdioLog},
};

// Measured export-table counts parsed from IOPRP300.IMG (magic 0x41C00000).
// See NOTES_g6.md: leading zero slots in a table may be header fields, so the
// real function count can be one less than the fptr count for those tables.
static const IopMiscMeasure kMeasured[] = {
    {"LOADCORE", "loadcore", 28},
    {"LOADFILE", "-",         0},
    {"EESYNC",   "eesync",    6},
    {"TIMEMANI", "timrman",  28},
    {"ROMDRV",   "romdrv",   6},
    {"SYSCLIB",  "sysclib",  48},
    {"SYSCLIB",  "stdio",    15},
    {"STDIO",    "stdio",    15},
};

// rom0: record names reused from the IOPRP300 romdir (spec docs/iop-route-a.md).
static const char* kRom0[] = {
    "RESET", "ROMDIR", "EXTINFO", "SYSMEM", "LOADCORE", "SIFCMD", "SIFMAN",
    "THREADMAN", "IOMAN", "MODLOAD", "FILEIO", "CDVDMAN", "CDVDFSV", "LOADFILE",
    "TIMEMANI", "ROMDRV", "EESYNC", "SYSCLIB", "STDIO",
};

// -----------------------------------------------------------------------------
// Round-2 ordinal registry
//
// These five kernel libraries are linked by ordinal only. The name column is
// the ps2sdk DECLARE_IMPORT mapping (intrman.h / dmacman.h / heaplib.h /
// vblank.h); secrman ordinals are unnamed because the IOP-side security
// driver header is not part of ps2sdk. `semantic` marks light state stubs;
// every other entry is a bare return stub that holds no state of its own.
// -----------------------------------------------------------------------------
static const IopOrdinalStub kOrdinal[] = {
    // ---- intrman (ps2sdk intrman.h) --------------------------------------
    {"intrman", 4,  "RegisterIntrHandler",     IopOrdKind::SemanticId,       true},
    {"intrman", 5,  "ReleaseIntrHandler",     IopOrdKind::BareSuccess,      false},
    {"intrman", 6,  "EnableIntr",              IopOrdKind::BareSuccess,      false},
    {"intrman", 7,  "DisableIntr",             IopOrdKind::BareSuccess,      false},
    {"intrman", 8,  "CpuDisableIntr",          IopOrdKind::BareSuccess,      false},
    {"intrman", 9,  "CpuEnableIntr",          IopOrdKind::BareSuccess,      false},
    {"intrman", 14, "CpuInvokeInKmode",       IopOrdKind::BareSuccess,      false},
    {"intrman", 17, "CpuSuspendIntr",         IopOrdKind::SemanticSuspend,  true},
    {"intrman", 18, "CpuResumeIntr",           IopOrdKind::BareSuccess,      false},
    {"intrman", 23, "QueryIntrContext",        IopOrdKind::BareGetter,       false},
    {"intrman", 28, "SetNewCtxCb",            IopOrdKind::BareSuccess,      false},
    {"intrman", 30, "SetShouldPreemptCb",     IopOrdKind::BareSuccess,      false},

    // ---- dmacman (ps2sdk dmacman.h) --------------------------------------
    {"dmacman", 4,  "dmac_ch_set_madr",       IopOrdKind::BareSuccess,      false},
    {"dmacman", 5,  "dmac_ch_get_madr",       IopOrdKind::BareGetter,       false},
    {"dmacman", 6,  "dmac_ch_set_bcr",       IopOrdKind::BareSuccess,      false},
    {"dmacman", 8,  "dmac_ch_set_chcr",        IopOrdKind::BareSuccess,      false},
    {"dmacman", 9,  "dmac_ch_get_chcr",       IopOrdKind::BareGetter,       false},
    {"dmacman", 14, "dmac_set_dpcr",          IopOrdKind::BareSuccess,      false},
    {"dmacman", 15, "dmac_get_dpcr",           IopOrdKind::BareGetter,       false},
    {"dmacman", 28, "sceSetSliceDMA",          IopOrdKind::BareSuccess,      false},
    {"dmacman", 32, "sceStartDMA",             IopOrdKind::BareSuccess,      false},
    {"dmacman", 33, "sceSetDMAPriority",       IopOrdKind::BareSuccess,      false},
    {"dmacman", 34, "sceEnableDMAChannel",    IopOrdKind::BareSuccess,      false},
    {"dmacman", 35, "sceDisableDMAChannel",    IopOrdKind::BareSuccess,      false},

    // ---- heaplib (ps2sdk heaplib.h) --------------------------------------
    {"heaplib", 4,  "CreateHeap",              IopOrdKind::SemanticHandle,   true},
    {"heaplib", 5,  "DeleteHeap",              IopOrdKind::BareSuccess,      false},
    {"heaplib", 6,  "AllocHeapMemory",         IopOrdKind::SemanticPtr,      true},
    {"heaplib", 7,  "FreeHeapMemory",          IopOrdKind::BareSuccess,      false},
    {"heaplib", 8,  "HeapTotalFreeSize",       IopOrdKind::SemanticFreeSize, true},

    // ---- secrman (IOP security driver; ordinals unnamed in ps2sdk) --------
    {"secrman", 4,  "secrman#4",               IopOrdKind::BareSuccess,      false},
    {"secrman", 5,  "secrman#5",               IopOrdKind::BareSuccess,      false},
    {"secrman", 6,  "secrman#6",               IopOrdKind::BareSuccess,      false},

    // ---- vblank (ps2sdk vblank.h) ----------------------------------------
    {"vblank", 8,   "RegisterVblankHandler",   IopOrdKind::SemanticId,       true},
    {"vblank", 9,   "ReleaseVblankHandler",    IopOrdKind::BareSuccess,      false},
};

// Benign placeholder guest block handed out by AllocHeapMemory. No backing
// guest memory exists in this standalone layer; see NOTES_g6.md.
static constexpr u32 kBenignBlock = 0x01010000u;
// Benign free-bytes count reported by HeapTotalFreeSize.
static constexpr u32 kBenignFreeBytes = 0x100000u;

namespace {

struct MiscState {
    u64  ticks = 0;
    u32  seconds = 0;
    u64  calls = 0;
    u32  miss_count = 0;
    u32  next_id = 0;
    u32  next_handle = 0;
    IopMiscLogSink sink = nullptr;
};

MiscState& state() {
    static MiscState s;
    return s;
}

void default_sink(const char* line) {
    std::fprintf(stderr, "[iop_misc] %s\n", line ? line : "");
}

IopMiscLogSink active_sink() {
    return state().sink ? state().sink : default_sink;
}

const IopMiscStub* find_stub(const char* rom_module, const char* symbol) {
    if (!rom_module || !symbol) return nullptr;
    for (const auto& s : kRegistry) {
        if (std::strcmp(s.rom_module, rom_module) == 0 &&
            std::strcmp(s.symbol, symbol) == 0) {
            return &s;
        }
    }
    return nullptr;
}

const IopOrdinalStub* find_ordinal(const char* lib, int ord) {
    if (!lib) return nullptr;
    for (const auto& s : kOrdinal) {
        if (std::strcmp(s.lib, lib) == 0 && s.ord == ord) {
            return &s;
        }
    }
    return nullptr;
}

} // namespace

const std::vector<IopMiscStub>& iop_misc_registry() {
    static const std::vector<IopMiscStub> reg(kRegistry, kRegistry + sizeof(kRegistry) / sizeof(kRegistry[0]));
    return reg;
}

const std::vector<IopMiscMeasure>& iop_misc_measured() {
    static const std::vector<IopMiscMeasure> m(kMeasured, kMeasured + sizeof(kMeasured) / sizeof(kMeasured[0]));
    return m;
}

const std::vector<std::string>& rom0_entries() {
    static const std::vector<std::string> r(kRom0, kRom0 + sizeof(kRom0) / sizeof(kRom0[0]));
    return r;
}

void iop_misc_set_log_sink(IopMiscLogSink sink) {
    state().sink = sink;
}

u64 iop_misc_ticks() { return state().ticks; }
u32 iop_misc_seconds() { return state().seconds; }

void iop_misc_advance(u32 cycles) {
    auto& st = state();
    st.ticks += cycles;
    // TIMEMANI getSystemTime reports whole seconds; IOP core is 36.864 MHz.
    st.seconds = static_cast<u32>(st.ticks / IOP_CLOCK);
}

void iop_misc_reset() {
    auto& st = state();
    st.ticks = 0;
    st.seconds = 0;
    st.calls = 0;
    st.miss_count = 0;
    st.next_id = 0;
    st.next_handle = 0;
}

u32 iop_misc_call(const char* rom_module, const char* symbol,
                  u32 /*a0*/, u32 /*a1*/, u32 /*a2*/, u32 /*a3*/) {
    auto& st = state();
    ++st.calls;

    const IopMiscStub* s = find_stub(rom_module, symbol);
    if (!s) {
        // Unknown export: benign zero return, counted by the caller's report.
    } else {
        switch (s->kind) {
        case IopMiscKind::Success:
            return 0;
        case IopMiscKind::EeSync:
            // ee_sync / isceKickOff acknowledge the EE request.
            return 0;
        case IopMiscKind::TimeTick:
            return static_cast<u32>(st.ticks & 0xFFFFFFFFu);
        case IopMiscKind::TimeSeconds:
            return st.seconds;
        case IopMiscKind::RomDriver:
            // open returns a benign positive fd; other driver entries ack 0.
            if (std::strcmp(s->symbol, "romdrv_open") == 0) return 1;
            return 0;
        case IopMiscKind::StdioLog: {
            char line[128];
            std::snprintf(line, sizeof(line), "%s:%s", rom_module, symbol);
            active_sink()(line);
            // Output functions report a non-zero benign result; fopen stays NULL.
            if (std::strcmp(s->symbol, "fopen") == 0) return 0;
            return 1;
        }
        case IopMiscKind::LibcPure:
            // Real host-libc handoff needs guest buffer pointers; the dispatcher
            // returns 0 until the IOP memory path is wired.
            return 0;
        }
    }
    return 0;
}

std::vector<IopMiscRow> iop_misc_coverage() {
    // Total measured exports per romdir module (sum of its export tables).
    std::unordered_map<std::string, int> total;
    for (const auto& m : kMeasured) {
        total[m.rom_module] += m.export_fptrs;
    }

    std::unordered_map<std::string, std::vector<std::string>> covered;
    for (const auto& s : kRegistry) {
        covered[s.rom_module].push_back(s.symbol);
    }

    static const char* kOrder[] = {
        "LOADCORE", "LOADFILE", "EESYNC", "TIMEMANI", "ROMDRV", "SYSCLIB", "STDIO"
    };

    std::vector<IopMiscRow> rows;
    for (const char* mod : kOrder) {
        IopMiscRow row;
        row.rom_module = mod;
        row.total_exports = total[mod];
        row.covered = covered[mod];
        row.stubbed = static_cast<int>(row.covered.size());
        // Ordinals past the named stub set have no name yet (symtab stripped).
        for (int i = row.stubbed; i < row.total_exports; ++i) {
            row.missing.push_back("export#" + std::to_string(i));
        }
        rows.push_back(std::move(row));
    }
    return rows;
}

// -----------------------------------------------------------------------------
// Round-2 ordinal registry accessors and dispatcher
// -----------------------------------------------------------------------------

const std::vector<IopOrdinalStub>& iop_misc_ordinal_registry() {
    static const std::vector<IopOrdinalStub> reg(
        kOrdinal, kOrdinal + sizeof(kOrdinal) / sizeof(kOrdinal[0]));
    return reg;
}

const IopOrdinalStub* iop_misc_find_ordinal(const char* lib, int ord) {
    return find_ordinal(lib, ord);
}

u32 iop_misc_miss_count() { return state().miss_count; }

u32 iop_misc_call_ordinal(const char* lib, int ord,
                          u32 a0, u32 a1, u32 a2, u32 a3,
                          u32 ra_in, u32& ra_out) {
    auto& st = state();
    ++st.calls;
    // The saved return address is preserved by every stub; the dispatcher
    // copies it through unchanged so a jalr call returns to ra as expected.
    ra_out = ra_in;

    const IopOrdinalStub* s = find_ordinal(lib, ord);
    if (!s) {
        ++st.miss_count;
        char line[128];
        std::snprintf(line, sizeof(line), "NOPROVIDER %s#%d",
                      lib ? lib : "?", ord);
        active_sink()(line);
        return 0;
    }

    switch (s->kind) {
    case IopOrdKind::BareSuccess:
        return 0;
    case IopOrdKind::BareGetter:
        return 0;
    case IopOrdKind::SemanticId:
        return ++st.next_id;
    case IopOrdKind::SemanticHandle:
        return ++st.next_handle;
    case IopOrdKind::SemanticPtr:
        return kBenignBlock;
    case IopOrdKind::SemanticFreeSize:
        return kBenignFreeBytes;
    case IopOrdKind::SemanticSuspend:
        // CpuSuspendIntr stores the previous interrupt state to *state. This
        // standalone layer has no guest bus, so the state word is not written;
        // the call returns success. a0 is the state pointer, left untouched.
        (void)a0; (void)a1; (void)a2; (void)a3;
        return 0;
    }
    return 0;
}

u32 iop_misc_call_ordinal(const char* lib, int ord,
                          u32 a0, u32 a1, u32 a2, u32 a3) {
    u32 ra = 0;
    return iop_misc_call_ordinal(lib, ord, a0, a1, a2, a3, 0, ra);
}

} // namespace vsr
