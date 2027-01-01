// =============================================================================
//  VESPERA PS2 emulator —— SIF (Subsystem Interface) implementation
//  File: src/sif.cpp
//
//  See include/vsr/sif.h for the register map and FIFO direction table.
//  Every entry point carries a probe: the first N calls are logged with the
//  caller EE PC (when a hook is installed), the value and current fifo0/fifo1
//  depths; aggregate counters live in Sif::ProbeStats for the unit test.
// =============================================================================
#include "vsr/sif.h"

namespace vsr {

// How many individual probe lines each path emits before falling silent.
static constexpr u32 kProbeLineLimit = 32;

void Sif::reset() {
    std::lock_guard<std::mutex> lk(m_);
    fifo0_.clear();
    fifo1_.clear();
    fifo2_.clear();
    mscom_ = 0;
    smcom_ = 0;
    msflg_ = 0x00010000u;
    smflg_ = 0x00010000u;
    ctrl_  = 0;
    f260_  = 0x00010000u;
    rpc_mailbox_ = 0;
    rpc_completed_ = false;
    // pc_hook_ and stats_ survive reset on purpose: the boot handshake must
    // keep working and the probe counters are cumulative for the report.
}

// -----------------------------------------------------------------------------
// Internal FIFO helpers
// -----------------------------------------------------------------------------
bool Sif::push(std::deque<u32>& q, u32 v) {
    if (q.size() >= kFifoCapacity) {
        ++stats_.drops;
        return false;
    }
    q.push_back(v);
    return true;
}

bool Sif::pop(std::deque<u32>& q, u32& out) {
    if (q.empty()) return false;
    out = q.front();
    q.pop_front();
    return true;
}

u32 Sif::push_bulk(std::deque<u32>& q, const u32* src, u32 words) {
    u32 stored = 0;
    for (u32 i = 0; i < words; ++i) {
        if (q.size() >= kFifoCapacity) {
            stats_.drops += (words - stored);
            break;
        }
        q.push_back(src[i]);
        ++stored;
    }
    return stored;
}

u32 Sif::pop_bulk(std::deque<u32>& q, u32* dst, u32 words) {
    u32 n = 0;
    while (n < words && !q.empty()) {
        dst[n++] = q.front();
        q.pop_front();
    }
    return n;
}

// -----------------------------------------------------------------------------
// Mailbox / flag accessors
// -----------------------------------------------------------------------------
void Sif::set_mscom(u32 v) {
    std::lock_guard<std::mutex> lk(m_);
    mscom_ = v;
}

void Sif::set_smcom(u32 v) {
    std::lock_guard<std::mutex> lk(m_);
    smcom_ = v;
}

// -----------------------------------------------------------------------------
// Single-word FIFO ports (probed)
// -----------------------------------------------------------------------------
void Sif::ee_write(u32 v) {
    // Path: EE -> IOP. The EE (syscall 0x77 or DMAC channel 6) posts one word
    // into fifo1; the IOP side drains it through iop_read / iop_read_bulk.
    std::lock_guard<std::mutex> lk(m_);
    const bool ok = push(fifo1_, v);
    ++stats_.ee_write;
    if (stats_.ee_write <= kProbeLineLimit) {
        const u32 pc = pc_hook_ ? pc_hook_() : 0;
        VSR_INFO(EE, "SIF ee_write EE->IOP val=0x%08X fifo0=%zu fifo1=%zu pc=0x%08X%s",
                 v, fifo0_.size(), fifo1_.size(), pc, ok ? "" : " FIFO-FULL-DROP");
    }
}

void Sif::iop_write(u32 v) {
    // Path: IOP -> EE. The IOP module posts one word into fifo0; the EE side
    // drains it through ee_read / ee_read_bulk.
    std::lock_guard<std::mutex> lk(m_);
    const bool ok = push(fifo0_, v);
    ++stats_.iop_write;
    if (stats_.iop_write <= kProbeLineLimit) {
        const u32 pc = pc_hook_ ? pc_hook_() : 0;
        VSR_INFO(IOP, "SIF iop_write IOP->EE val=0x%08X fifo0=%zu fifo1=%zu pc=0x%08X%s",
                 v, fifo0_.size(), fifo1_.size(), pc, ok ? "" : " FIFO-FULL-DROP");
    }
}

void Sif::sif2_write(u32 v) {
    std::lock_guard<std::mutex> lk(m_);
    push(fifo2_, v);
}

bool Sif::ee_read(u32& out) {
    // Path: EE reads fifo0 (IOP -> EE). Empty FIFO is not an error: the old
    // bus.cpp path returned 0, keep that contract for the probe.
    std::lock_guard<std::mutex> lk(m_);
    const bool ok = pop(fifo0_, out);
    if (ok) {
        ++stats_.ee_read;
        if (stats_.ee_read <= kProbeLineLimit) {
            const u32 pc = pc_hook_ ? pc_hook_() : 0;
            VSR_INFO(EE, "SIF ee_read IOP->EE val=0x%08X fifo0=%zu fifo1=%zu pc=0x%08X",
                     out, fifo0_.size(), fifo1_.size(), pc);
        }
    }
    return ok;
}

bool Sif::iop_read(u32& out) {
    // Path: IOP reads fifo1 (EE -> IOP).
    std::lock_guard<std::mutex> lk(m_);
    const bool ok = pop(fifo1_, out);
    if (ok) {
        ++stats_.iop_read;
        if (stats_.iop_read <= kProbeLineLimit) {
            const u32 pc = pc_hook_ ? pc_hook_() : 0;
            VSR_INFO(IOP, "SIF iop_read EE->IOP val=0x%08X fifo0=%zu fifo1=%zu pc=0x%08X",
                     out, fifo0_.size(), fifo1_.size(), pc);
        }
    }
    return ok;
}

bool Sif::sif2_read(u32& out) {
    std::lock_guard<std::mutex> lk(m_);
    return pop(fifo2_, out);
}

// -----------------------------------------------------------------------------
// DMA bulk transfers
// -----------------------------------------------------------------------------
u32 Sif::iop_write_bulk(const u32* src, u32 words) {
    // SIF0: IOP DMA9 copies a block from IOP RAM into fifo0.
    std::lock_guard<std::mutex> lk(m_);
    const u32 stored = push_bulk(fifo0_, src, words);
    stats_.bulk_in += stored;
    if (stats_.bulk_in <= kProbeLineLimit) {
        const u32 pc = pc_hook_ ? pc_hook_() : 0;
        VSR_INFO(IOP, "SIF iop_write_bulk IOP->EE req=%u stored=%u fifo0=%zu fifo1=%zu pc=0x%08X",
                 words, stored, fifo0_.size(), fifo1_.size(), pc);
    }
    return stored;
}

u32 Sif::ee_read_bulk(u32* dst, u32 words) {
    // SIF0: EE DMAC channel 5 drains fifo0 into EE RAM.
    std::lock_guard<std::mutex> lk(m_);
    const u32 got = pop_bulk(fifo0_, dst, words);
    stats_.ee_read += got;
    if (stats_.bulk_out <= kProbeLineLimit) {
        const u32 pc = pc_hook_ ? pc_hook_() : 0;
        VSR_INFO(EE, "SIF ee_read_bulk IOP->EE req=%u got=%u fifo0=%zu fifo1=%zu pc=0x%08X",
                 words, got, fifo0_.size(), fifo1_.size(), pc);
    }
    return got;
}

u32 Sif::ee_write_bulk(const u32* src, u32 words) {
    // SIF1: EE DMAC channel 6 copies a block from EE RAM into fifo1.
    std::lock_guard<std::mutex> lk(m_);
    const u32 stored = push_bulk(fifo1_, src, words);
    stats_.ee_write += stored;
    if (stats_.ee_write <= kProbeLineLimit) {
        const u32 pc = pc_hook_ ? pc_hook_() : 0;
        VSR_INFO(EE, "SIF ee_write_bulk EE->IOP req=%u stored=%u fifo0=%zu fifo1=%zu pc=0x%08X",
                 words, stored, fifo0_.size(), fifo1_.size(), pc);
    }
    return stored;
}

u32 Sif::iop_read_bulk(u32* dst, u32 words) {
    // SIF1: IOP DMA10 drains fifo1 into IOP RAM.
    std::lock_guard<std::mutex> lk(m_);
    const u32 got = pop_bulk(fifo1_, dst, words);
    stats_.bulk_out += got;
    if (stats_.bulk_out <= kProbeLineLimit) {
        const u32 pc = pc_hook_ ? pc_hook_() : 0;
        VSR_INFO(IOP, "SIF iop_read_bulk EE->IOP req=%u got=%u fifo0=%zu fifo1=%zu pc=0x%08X",
                 words, got, fifo0_.size(), fifo1_.size(), pc);
    }
    return got;
}

// -----------------------------------------------------------------------------
// Unified MMIO entry (bus.cpp forwards 0x1000F2xx here)
// -----------------------------------------------------------------------------
bool Sif::mmio_read32(u32 ofs, u32& out) {
    std::lock_guard<std::mutex> lk(m_);
    switch (ofs) {
    case kRegMscom: out = mscom_; return true;
    case kRegSmcom: out = smcom_; return true;
    case kRegMsflg: out = msflg_; return true;
    case kRegSmflg: out = smflg_; return true;
    case kRegCtrl:  out = ctrl_ | kCtrlReadMask; return true;
    case kRegF260:  out = f260_; return true;

    case kRegStat0: {
        // SIF0 (fifo0 IOP->EE): bit31 = non-empty, bits16..23 = occupancy.
        const u32 n = static_cast<u32>(fifo0_.size());
        out = (n ? 0x80000000u : 0u) | ((n & 0xFFu) << 16);
        return true;
    }
    case kRegStat1: {
        // SIF1 (fifo1 EE->IOP): bit31 = non-empty, bits16..23 = occupancy.
        const u32 n = static_cast<u32>(fifo1_.size());
        out = (n ? 0x80000000u : 0u) | ((n & 0xFFu) << 16);
        return true;
    }

    case kRegFifo0: {
        // EE reads the IOP->EE FIFO one word at a time.
        u32 v = 0;
        pop(fifo0_, v);
        out = v;
        return true;
    }
    case kRegFifo1: {
        // Compatibility read: the old bus.cpp drained fifo0 from both ports;
        // real hardware exposes no single-word SIF1 read to the EE.
        u32 v = 0;
        pop(fifo1_, v);
        out = v;
        return true;
    }

    default:
        // Everything else (including MCH_RICM 0x430 / MCH_DRD 0x440) stays
        // owned by bus.cpp.
        out = 0;
        return false;
    }
}

bool Sif::mmio_write32(u32 ofs, u32 val) {
    std::lock_guard<std::mutex> lk(m_);
    switch (ofs) {
    case kRegMscom: mscom_ = val; return true;
    case kRegSmcom: smcom_ = val; return true;

    case kRegMsflg:
        // MSFLG write: OR the mask in (set the requested bits).
        msflg_ |= val;
        return true;
    case kRegSmflg:
        // SMFLG write: AND-NOT the mask in (clear the requested bits).
        smflg_ &= ~val;
        return true;

    case kRegCtrl: {
        // F240: bit 0x100 is software-settable/clearable. Bits 0x20/0x40 and
        // 0x2000/0x4000 are maintained by the DMA start/end hooks. Bit 18
        // requests IOP INTC irq 1 and bit 19 requests an IOP reset; we record
        // them but the actual interrupt/reset dispatch lives outside Sif.
        if (val & 0x100u) ctrl_ |= 0x100u; else ctrl_ &= ~0x100u;
        if (val & 0x40000u) { /* IOP irq1 request: recorded by caller hook later */ }
        if (val & 0x80000u) { /* IOP reset request: ignored here */ }
        return true;
    }

    case kRegF260: f260_ = val; return true;

    case kRegFifo0:
    case kRegFifo1:
        // EE writes a word into the EE->IOP FIFO (fifo1).
        push(fifo1_, val);
        return true;

    default:
        return false;
    }
}

// -----------------------------------------------------------------------------
// DMA lifecycle hooks
// -----------------------------------------------------------------------------
void Sif::notify_dma_start(int ch) {
    std::lock_guard<std::mutex> lk(m_);
    if (ch == 5)      ctrl_ |= kCtrlSif0Busy;
    else if (ch == 6) ctrl_ |= kCtrlSif1Busy;
}

void Sif::notify_dma_end(int ch) {
    std::lock_guard<std::mutex> lk(m_);
    if (ch == 5)      { ctrl_ &= ~kCtrlSif0Busy; ctrl_ |= kCtrlSif0End; }
    else if (ch == 6) { ctrl_ &= ~kCtrlSif1Busy; ctrl_ |= kCtrlSif1End; }
}

// -----------------------------------------------------------------------------
// RPC compat mailbox
// -----------------------------------------------------------------------------
void Sif::complete_rpc(u32 rec_id) {
    std::lock_guard<std::mutex> lk(m_);
    rpc_mailbox_ = rec_id;
    rpc_completed_ = true;
    ++stats_.rpc_done;
}

void Sif::request_rpc(u32 rec_id) {
    std::lock_guard<std::mutex> lk(m_);
    (void)rec_id;
    rpc_completed_ = false;
    ++stats_.rpc_request;
}

// -----------------------------------------------------------------------------
// FIFO introspection
// -----------------------------------------------------------------------------
u32 Sif::fifo0_occupancy() {
    std::lock_guard<std::mutex> lk(m_);
    return static_cast<u32>(fifo0_.size());
}

u32 Sif::fifo1_occupancy() {
    std::lock_guard<std::mutex> lk(m_);
    return static_cast<u32>(fifo1_.size());
}

bool Sif::process_rpc() {
    // Real SIF RPC packet parsing lives in IOP::sif_process_rpc(). This stub
    // keeps the interface complete; it never consumes FIFO data on its own.
    return false;
}

// -----------------------------------------------------------------------------
// Probe statistics
// -----------------------------------------------------------------------------
Sif::ProbeStats Sif::probe_stats() const {
    std::lock_guard<std::mutex> lk(m_);
    return stats_;
}

void Sif::dump_probe_stats(const char* tag) const {
    std::lock_guard<std::mutex> lk(m_);
    VSR_INFO(General,
             "SIF stats[%s]: ee_write=%llu iop_write=%llu ee_read=%llu iop_read=%llu "
             "bulk_in=%llu bulk_out=%llu rpc_req=%llu rpc_done=%llu drops=%llu fifo0=%zu fifo1=%zu",
             tag,
             (unsigned long long)stats_.ee_write,
             (unsigned long long)stats_.iop_write,
             (unsigned long long)stats_.ee_read,
             (unsigned long long)stats_.iop_read,
             (unsigned long long)stats_.bulk_in,
             (unsigned long long)stats_.bulk_out,
             (unsigned long long)stats_.rpc_request,
             (unsigned long long)stats_.rpc_done,
             (unsigned long long)stats_.drops,
             fifo0_.size(), fifo1_.size());
}

} // namespace vsr
