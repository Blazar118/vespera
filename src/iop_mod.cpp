// =============================================================================
//  VESPERA PS2 emulator -- IOP module (IRX) descriptor registry + IOP heap
//  File: src/iop_mod.cpp
// =============================================================================

#include "vsr/iop_mod.h"

#include <cstring>

namespace vsr {

// -----------------------------------------------------------------------------
//  IopModRegistry
// -----------------------------------------------------------------------------

std::string IopModRegistry::decode_name(const u8* p) {
    char buf[9] = {};
    std::memcpy(buf, p, 8);
    std::string s(buf);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\0')) s.pop_back();
    return s;
}

// A descriptor record name field must be printable ASCII, NUL/space padded,
// and hold at least one real character. Used to reject magic words that only
// appear as instruction immediates inside code.
static bool name_looks_valid(const u8* p) {
    bool has_char = false;
    for (int i = 0; i < 8; ++i) {
        const u8 c = p[i];
        if (c == 0 || c == ' ') continue;
        if (c < 0x20 || c > 0x7E) return false;
        has_char = true;
    }
    return has_char;
}

std::string IopModRegistry::decode_description(const u8* block, u32 size) {
    // The phdr .iopmod block carries one human-readable description string.
    // Pick the longest printable ASCII run in the block.
    std::string best, run;
    for (u32 i = 0; i < size; ++i) {
        const u8 c = block[i];
        if (c >= 0x20 && c < 0x7F) {
            run.push_back(static_cast<char>(c));
        } else {
            if (run.size() > best.size()) best = run;
            run.clear();
        }
    }
    if (run.size() > best.size()) best = run;
    return best;
}

u32 IopModRegistry::parse_export_record(IopModuleStats& st,
                                       const std::string& module, u32 base,
                                       const u8* image, u32 size, u32 off) {
    if (rd32(image + off + 4) != 0 || !name_looks_valid(image + off + 12)) return off + 4;

    IopExportTable tab;
    tab.name   = decode_name(image + off + 12);
    tab.module = module;
    tab.base   = base;

    u32 p = off + 20;
    while (p + 4 <= size) {
        const u32 w = rd32(image + p);
        // Next record magic ends the array.
        if (w == IOPMOD_EXPORT_MAGIC || w == IOPMOD_IMPORT_MAGIC) break;

        if (w == 0) {
            // A zero inside the array is a hole (ordinal present but not
            // exported). The trailing terminator zero is followed by another
            // zero, a stub jump, or the next record magic.
            const u32 nxt = (p + 8 <= size) ? rd32(image + p + 4) : 0;
            if (nxt == 0 || nxt == IOPMOD_STUB_JUMP ||
                nxt == IOPMOD_EXPORT_MAGIC || nxt == IOPMOD_IMPORT_MAGIC) {
                break;
            }
            tab.fptrs.push_back(0);
            p += 4;
            continue;
        }
        // A non-zero word outside the module body belongs to the following
        // record, not to this fptr array. Accept either form: a file-image
        // module-relative offset (< size) or a relocated RAM absolute address
        // inside [base, base + size). The two ranges are disjoint (base is
        // 0x100000 while size is a body length), so a per-table absolute flag
        // can be inferred from the accepted words without a module-wide guess.
        const bool abs_hit = (w >= base && w < base + size);
        const bool off_hit = (w < size);
        if (!abs_hit && !off_hit) break;
        if (abs_hit) tab.fptrs_absolute = true;
        tab.fptrs.push_back(w);
        p += 4;
    }

    u32 nonnull = 0;
    for (const u32 v : tab.fptrs) if (v != 0) ++nonnull;

    // Keep the first definition: if two modules export the same table name the
    // earlier registered one wins (matches boot-load order).
    if (exports_.find(tab.name) == exports_.end()) {
        exports_.emplace(tab.name, std::move(tab));
    }

    st.export_tables  += 1;
    st.export_symbols += nonnull;
    return p;
}

u32 IopModRegistry::parse_import_record(IopModuleStats& st,
                                        const std::string& module, u32 base,
                                        const u8* image, u32 size, u32 off) {
    if (rd32(image + off + 4) != 0 || !name_looks_valid(image + off + 12)) return off + 4;

    IopImportTable imp;
    imp.name   = decode_name(image + off + 12);
    imp.module = module;

    u32 p = off + 20;
    bool valid = true;
    while (p + 8 <= size) {
        const u32 jump   = rd32(image + p);
        const u32 second = rd32(image + p + 4);
        if (jump == 0 && second == 0) break;   // stubs[] terminator pair
        if (jump != IOPMOD_STUB_JUMP) valid = false; // expected `jr $ra` stub
        IopImportStub stub;
        stub.stub_addr = base + p;             // jump word address in IOP RAM
        stub.ordinal   = second & 0xFFFFu;
        imp.stubs.push_back(stub);
        p += 8;
    }
    if (!valid) return off + 4;

    const u32 ns = static_cast<u32>(imp.stubs.size());
    st.import_tables += 1;
    st.import_stubs  += ns;
    imports_.push_back(std::move(imp));
    return p;
}

void IopModRegistry::register_module(const std::string& module_name, u32 base,
                                    const u8* image, u32 image_size,
                                    const u8* info_block, u32 info_size) {
    IopModuleStats st;
    st.name = module_name;
    if (info_block != nullptr && info_size > 0) {
        st.description = decode_description(info_block, info_size);
    }

    u32 off = 0;
    while (off + 20 <= image_size) {
        const u32 magic = rd32(image + off);
        if (magic == IOPMOD_EXPORT_MAGIC) {
            off = parse_export_record(st, module_name, base, image, image_size, off);
        } else if (magic == IOPMOD_IMPORT_MAGIC) {
            off = parse_import_record(st, module_name, base, image, image_size, off);
        } else {
            off += 4;
        }
    }

    stats_.push_back(st);
    total_export_symbols_ += st.export_symbols;
    total_import_stubs_   += st.import_stubs;
}

IopResolve IopModRegistry::resolve_export(const std::string& table, u32 ordinal,
                                          u32& out_addr) const {
    const auto it = exports_.find(table);
    if (it == exports_.end()) return IopResolve::NoProvider;
    if (ordinal >= it->second.fptrs.size()) return IopResolve::OutOfRange;
    const u32 v = it->second.fptrs[ordinal];
    if (v == 0) return IopResolve::Hole;
    out_addr = it->second.fptrs_absolute ? v : it->second.base + v;
    return IopResolve::Bound;
}

IopResolve IopModRegistry::apply_reloc_import(u32 target_addr, const std::string& sym,
                                              u32 addend, u8* ram, u32 ram_size) {
    u32 addr = 0;
    const IopResolve r = resolve_export(sym, 0, addr);
    if (r != IopResolve::Bound) {
        IopUnresolvedImport u;
        u.module       = "-";
        u.import_table = sym;
        u.ref_addr     = target_addr;
        u.ordinal      = 0;
        u.category     = r;
        u.reason       = "reloc symbol unresolved";
        unresolved_.push_back(std::move(u));
        return r;
    }
    if (target_addr + 4 > ram_size) return IopResolve::OutOfRange;
    wr32(ram + target_addr, addr + addend);
    return IopResolve::Bound;
}

static const char* reason_text(IopResolve category) {
    switch (category) {
        case IopResolve::Hole:        return "hole: ordinal not exported";
        case IopResolve::NoProvider: return "no provider: table absent from bundles";
        case IopResolve::OutOfRange:  return "ordinal out of export range";
        default:                      return "bound";
    }
}

u32 IopModRegistry::bind_imports(u8* ram, u32 ram_size) {
    for (auto& imp : imports_) {
        for (auto& stub : imp.stubs) {
            IopUnresolvedImport u;
            u.module       = imp.module;
            u.import_table = imp.name;
            u.ref_addr     = stub.stub_addr;
            u.ordinal      = stub.ordinal;

            if (stub.stub_addr + 4 > ram_size) {
                u.category = IopResolve::OutOfRange;
                u.reason   = "stub out of RAM window";
                unresolved_.push_back(std::move(u));
                ++oorange_;
                continue;
            }

            u32 addr = 0;
            const IopResolve r = resolve_export(imp.name, stub.ordinal, addr);
            switch (r) {
                case IopResolve::Bound:
                    wr32(ram + stub.stub_addr, addr);
                    stub.bound = true;
                    ++bound_;
                    break;
                case IopResolve::Hole:
                    u.category = IopResolve::Hole;
                    u.reason   = reason_text(IopResolve::Hole);
                    unresolved_.push_back(std::move(u));
                    ++hole_;
                    break;
                case IopResolve::NoProvider:
                    u.category = IopResolve::NoProvider;
                    u.reason   = reason_text(IopResolve::NoProvider);
                    ++noprovider_lib_[imp.name];
                    unresolved_.push_back(std::move(u));
                    ++noprovider_;
                    break;
                case IopResolve::OutOfRange:
                    u.category = IopResolve::OutOfRange;
                    u.reason   = reason_text(IopResolve::OutOfRange);
                    unresolved_.push_back(std::move(u));
                    ++oorange_;
                    break;
            }
        }
    }
    return bound_;
}

// -----------------------------------------------------------------------------
//  IopHeap
// -----------------------------------------------------------------------------

IopHeap::IopHeap(u8* ram, u32 base, u32 size)
    : ram_(ram), base_(base), size_(size) {
    reset();
}

bool IopHeap::in_window(u32 heap_off, u32 bytes) const {
    return heap_off <= size_ && bytes <= size_ - heap_off;
}

IopHeap::Header* IopHeap::header_at(u32 heap_off) const {
    return reinterpret_cast<Header*>(ram_ + heap_off);
}

bool IopHeap::is_used(const Header* h) {
    return (h->block_size & kUsedBit) != 0;
}

void IopHeap::set_used(Header* h, bool used) {
    if (used) h->block_size |= kUsedBit;
    else      h->block_size &= ~kUsedBit;
}

u32 IopHeap::block_size(const Header* h) {
    return h->block_size & kSizeMask;
}

void IopHeap::reset() {
    if (ram_ == nullptr || size_ < sizeof(Header)) return;
    Header* h = header_at(0);
    h->magic      = kBlockMagic;
    h->user_size  = 0;
    h->block_size = size_;
    h->next       = 0;
    set_used(h, false);
}

u32 IopHeap::alloc(u32 user_size) {
    if (ram_ == nullptr) return 0;

    const u32 payload = align_up(user_size);
    u32 need = sizeof(Header) + payload;
    if (need < sizeof(Header)) return 0;                 // overflow guard

    u32 cur = 0;
    while (true) {
        if (!in_window(cur, sizeof(Header))) break;
        Header* h = header_at(cur);
        if (h->magic != kBlockMagic) break;

        if (!is_used(h) && block_size(h) >= need) {
            const u32 remain = block_size(h) - need;
            if (remain >= sizeof(Header) + kAlign) {
                // Split the free block: carve `need` for the new allocation.
                Header* nh = header_at(cur + need);
                nh->magic      = kBlockMagic;
                nh->user_size  = 0;
                nh->block_size = remain;
                nh->next       = h->next;
                set_used(nh, false);

                h->block_size = need;
                h->next       = cur + need;
            }
            h->user_size = user_size;
            set_used(h, true);
            return base_ + cur + static_cast<u32>(sizeof(Header));
        }

        if (h->next == 0) break;
        cur = h->next;
    }
    return 0;
}

void IopHeap::free(u32 handle) {
    if (ram_ == nullptr || handle == 0) return;
    if (handle < base_ + static_cast<u32>(sizeof(Header))) return;

    const u32 off = handle - base_ - static_cast<u32>(sizeof(Header));
    if (!in_window(off, sizeof(Header))) return;

    Header* h = header_at(off);
    if (h->magic != kBlockMagic || !is_used(h)) return;

    set_used(h, false);
    h->user_size = 0;

    // Coalesce with the immediately following free block.
    if (h->next != 0) {
        const u32 nxt = h->next;
        if (in_window(nxt, sizeof(Header))) {
            Header* nh = header_at(nxt);
            if (nh->magic == kBlockMagic && !is_used(nh)) {
                h->block_size = (h->block_size & kSizeMask) + block_size(nh);
                h->next       = nh->next;
            }
        }
    }
}

u32 IopHeap::max_free() const {
    u32 best = 0;
    u32 cur = 0;
    while (in_window(cur, sizeof(Header))) {
        Header* h = header_at(cur);
        if (h->magic != kBlockMagic) break;
        if (!is_used(h)) {
            const u32 bs = block_size(h);
            if (bs > best) best = bs;
        }
        if (h->next == 0) break;
        cur = h->next;
    }
    return best;
}

u32 IopHeap::total_free() const {
    u32 sum = 0;
    u32 cur = 0;
    while (in_window(cur, sizeof(Header))) {
        Header* h = header_at(cur);
        if (h->magic != kBlockMagic) break;
        if (!is_used(h)) sum += block_size(h);
        if (h->next == 0) break;
        cur = h->next;
    }
    return sum;
}

u32 IopHeap::used_bytes() const {
    const u32 free = total_free();
    return free >= size_ ? 0 : size_ - free;
}

} // namespace vsr
