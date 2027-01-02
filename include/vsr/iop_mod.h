// =============================================================================
//  VESPERA PS2 emulator -- IOP module (IRX) descriptor registry + IOP heap
//  File: include/vsr/iop_mod.h
//
//  Scope (task G2):
//    (a) IOP heap allocator carved out of IOP RAM starting at 0x140000.
//        Every allocation carries a 16-byte header; memory is reclaimed only
//        by an explicit free(). There is no garbage-collection sweep on power
//        loss -- reset() is the only bulk reclaim.
//    (b) Parse the IRX .iopmod phdr block and the export/import descriptors
//        embedded in the loaded image, then keep a global map of export table
//        name -> (owning module, load base, function offsets).
//    (c) Name-based binding: import stubs are resolved against the global
//        export map. The target word is written as "bound export address".
//        Unresolved imports are collected in three classes:
//          bound      - exported non-null fptr patched into the stub
//          hole       - provider table exists, but this ordinal's slot is 0
//                       (the service is not exported by this module)
//          no-provider- no module in the loaded bundles exports this table
//          out-of-range - ordinal is past the end of the provider table
//
//  IRX descriptor layout follows ps2sdk irx.h:
//    export:  magic(0x41C00000), next, version u16, mode u16, name[8], fptrs[]
//    import:  magic(0x41E00000), next, version u16, mode u16, name[8], stubs[]
//    stub:    { u32 jump; u16 ordinal; u16 pad; }  -- 8 bytes, zero pair ends list
//
//  Export fptrs[] are NOT zero-terminated in the shipped BIOS modules: a zero
//  word inside the array is a hole (ordinal present but not exported), not an
//  end marker. The array boundary is the next record magic or the image end;
//  a zero followed by another zero, a stub jump or a magic marks the trailing
//  terminator slot.
// =============================================================================
#pragma once

#include "vsr/common.h"
#include <map>
#include <string>
#include <vector>

namespace vsr {

// Descriptor magic words (ps2sdk IMPORT_MAGIC / EXPORT_MAGIC)
constexpr u32 IOPMOD_EXPORT_MAGIC = 0x41C00000u;
constexpr u32 IOPMOD_IMPORT_MAGIC = 0x41E00000u;
constexpr u32 IOPMOD_STUB_JUMP    = 0x03E00008u;  // `jr $ra` default stub

// IOP module heap: window inside the 2MB IOP RAM.
constexpr u32 IOPMOD_HEAP_BASE = 0x140000u;
constexpr u32 IOPMOD_HEAP_SIZE = 0x200000u - IOPMOD_HEAP_BASE;

// Result of resolving an import against the global export map.
enum class IopResolve : u8 {
    Bound       = 0,  // exported non-null fptr
    Hole        = 1,  // slot exists but fptr is 0
    NoProvider  = 2,  // no module exports this table name
    OutOfRange  = 3,  // ordinal past the provider table length
};

// One export table published by an IRX module.
struct IopExportTable {
    std::string name;                 // short table name, e.g. "sysmem"
    std::string module;               // owning IRX module name
    u32         base = 0;             // load address in IOP RAM
    bool        fptrs_absolute = false;// true: fptrs are already absolute RAM
                                      // addresses; false: module-relative offsets
    std::vector<u32> fptrs;           // function addresses/offsets; 0 = hole
};

// One imported stub inside an import table.
struct IopImportStub {
    u32 stub_addr = 0;               // bound IOP RAM address of the jump word
    u32 ordinal    = 0;
    bool bound     = false;          // set once the stub jump word was patched
};

// One import table: the module asks for services of a named library.
struct IopImportTable {
    std::string name;                 // requested library / table name
    std::string module;               // owning IRX module name
    std::vector<IopImportStub> stubs;
};

// One import that could not be resolved against the global export map.
struct IopUnresolvedImport {
    std::string module;                // owning IRX module
    std::string import_table;         // requested library name
    u32 ref_addr = 0;                 // stub / reloc target address in IOP RAM
    u32 ordinal  = 0;
    IopResolve category = IopResolve::NoProvider;
    std::string reason;
};

// Per-module counters emitted to the probe log.
struct IopModuleStats {
    std::string name;
    std::string description;          // human-readable string from the phdr block
    u32 export_tables  = 0;
    u32 export_symbols = 0;          // non-null export slots
    u32 import_tables = 0;
    u32 import_stubs   = 0;
};

// -----------------------------------------------------------------------------
//  Global IRX descriptor registry.
//  All addresses are IOP-local (the same address space the IOP CPU sees).
// -----------------------------------------------------------------------------
class IopModRegistry {
public:
    IopModRegistry() = default;

    // Parse the .iopmod phdr block and the descriptors embedded in `image`.
    //   module_name  : IRX module identity (JSON table name)
    //   base         : IOP RAM address the module was loaded at
    //   image        : loaded file image (filesz bytes)
    //   image_size   : filesz
    //   info_block   : optional phdr module-info block (may be nullptr)
    //   info_size    : info block size
    void register_module(const std::string& module_name, u32 base,
                         const u8* image, u32 image_size,
                         const u8* info_block = nullptr, u32 info_size = 0);

    // Bind every recorded import stub against the global export map.
    // Patches the stub jump word in `ram` (IOP-local addressing).
    // Returns the number of successfully bound stubs.
    u32 bind_imports(u8* ram, u32 ram_size);

    // Look up an export by table name + ordinal.
    // out_addr = base + fptr (valid only when the result is Bound).
    IopResolve resolve_export(const std::string& table, u32 ordinal,
                             u32& out_addr) const;

    // Reloc-driven import bind: write target word = export address + addend.
    // Returns the resolution class; unresolved entries are recorded in the
    // manifest the same way bind_imports() records them.
    IopResolve apply_reloc_import(u32 target_addr, const std::string& sym,
                                  u32 addend, u8* ram, u32 ram_size);

    // ---- read-only stats / manifest ----
    u32 total_export_symbols() const { return total_export_symbols_; }
    u32 total_import_stubs()  const { return total_import_stubs_; }
    u32 bound_count()        const { return bound_; }
    u32 hole_count()         const { return hole_; }
    u32 noprovider_count()   const { return noprovider_; }
    u32 oorange_count()      const { return oorange_; }

    // no-provider stubs grouped by requested library name.
    const std::map<std::string, u32>& noprovider_by_lib() const { return noprovider_lib_; }

    const std::vector<IopModuleStats>&      module_stats() const { return stats_; }
    const std::vector<IopUnresolvedImport>& unresolved()    const { return unresolved_; }
    const std::map<std::string, IopExportTable>& exports()  const { return exports_; }
    const std::vector<IopImportTable>&      imports()      const { return imports_; }

private:
    std::map<std::string, IopExportTable>    exports_;
    std::vector<IopImportTable>              imports_;
    std::vector<IopModuleStats>              stats_;
    std::vector<IopUnresolvedImport>        unresolved_;
    std::map<std::string, u32>               noprovider_lib_;

    u32 bound_                = 0;
    u32 hole_                  = 0;
    u32 noprovider_            = 0;
    u32 oorange_               = 0;
    u32 total_export_symbols_  = 0;
    u32 total_import_stubs_     = 0;

    u32 parse_export_record(IopModuleStats& st, const std::string& module,
                            u32 base, const u8* image, u32 size, u32 off);
    u32 parse_import_record(IopModuleStats& st, const std::string& module,
                            u32 base, const u8* image, u32 size, u32 off);
    static std::string decode_name(const u8* p);
    static std::string decode_description(const u8* block, u32 size);
};

// -----------------------------------------------------------------------------
//  Flat free-list allocator over a caller-provided IOP RAM window.
//
//  Block layout (every block starts 16-byte aligned):
//    [ Header 16 bytes ][ user payload (16-aligned) ]
//
//  Header:
//    u32 magic      : kBlockMagic
//    u32 user_size  : requested payload size
//    u32 block_size : whole block size incl. header; bit31 = used flag
//    u32 next       : heap-relative offset of the next block, 0 = end
// -----------------------------------------------------------------------------
class IopHeap {
public:
    IopHeap(u8* ram, u32 base, u32 size);

    // Allocate `user_size` bytes. Returns the user address, 0 on failure.
    u32 alloc(u32 user_size);

    // Free a user address previously returned by alloc(). No-op on 0 / bad handle.
    void free(u32 handle);

    u32 max_free()    const;   // largest free contiguous block
    u32 total_free()  const;   // sum of all free blocks
    u32 used_bytes()  const;   // window size minus total_free()
    void reset();              // reclaim the whole window (not automatic on power-off)

private:
    static constexpr u32 kBlockMagic = 0x47424C4Bu; // 'BLKG'
    static constexpr u32 kAlign      = 16u;
    static constexpr u32 kUsedBit    = 0x80000000u;
    static constexpr u32 kSizeMask   = 0x7FFFFFFFu;

    struct Header {
        u32 magic;
        u32 user_size;
        u32 block_size;
        u32 next;
    };

    u8*  ram_  = nullptr;
    u32  base_ = 0;
    u32  size_ = 0;

    Header* header_at(u32 heap_off) const;
    bool    in_window(u32 heap_off, u32 bytes) const;
    static bool   is_used(const Header* h);
    static void   set_used(Header* h, bool used);
    static u32    block_size(const Header* h);
    static u32    align_up(u32 n) { return (n + kAlign - 1u) & ~(kAlign - 1u); }
};

} // namespace vsr
