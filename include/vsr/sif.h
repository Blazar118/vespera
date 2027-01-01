// =============================================================================
//  VESPERA PS2 emulator —— SIF (Subsystem Interface) EE <-> IOP link
//  File: include/vsr/sif.h
//
//  The EE and IOP have separate RAM and exchange data through three SIF FIFOs:
//    SIF0 : IOP -> EE  (CDVD sectors, pad/memcard state, RPC replies) -> fifo0_
//    SIF1 : EE  -> IOP (commands, RPC requests)                    -> fifo1_
//    SIF2 : bidirectional, debug only                               -> fifo2_
//
//  Mailboxes / flags (EE-side physical MMIO 0x1000F200..0x1000F3FF, layout
//  verified against pcsx2-ref Hw.h / HwRead.cpp / HwWrite.cpp):
//    0x200 MSCOM  EE->IOP mailbox word, plain R/W
//    0x210 SMCOM  IOP->EE mailbox word, plain R/W
//    0x220 MSFLG  EE-side flags, write = OR mask (set bits)
//    0x230 SMFLG  IOP-side flags, write = AND-NOT mask (clear bits)
//    0x240 CTRL/stat, read-back ORed with fixed mask 0xF0000102
//    0x260 spare status word, plain R/W
//    0x300 SIF0 (fifo0) occupancy status, 0x310 SIF1 (fifo1) occupancy status
//    0x380 FIFO0 single-word data port (EE reads IOP->EE words)
//    0x3C0 FIFO1 single-word data port (EE writes EE->IOP words; read kept for
//          compatibility with the old bus.cpp hack)
//
//  RPC completion mailbox: the game's generated stub reuses timer3 COMP
//  (0xB0001820 / physical 0x10001820) as the "RPC finished" mailbox.
//  SifWaitRpc polls it until it equals the request rec_id. Before the IOP
//  answers it must NOT match, so rpc_mailbox() returns ~0 while pending and
//  returns the published rec_id after complete_rpc(). This behaviour is
//  load-bearing for the existing SifWaitRpc path and must not change.
// =============================================================================
#pragma once

#include "vsr/common.h"
#include "vsr/logger.h"
#include <deque>
#include <mutex>
#include <unordered_map>
#include <functional>
#include <vector>

namespace vsr {

// RPC command numbers (PS2 standard)
enum class SifRpcCmd : u32 {
    // System
    Bind        = 0x80000000,
    Call        = 0x80000001,
    Exit        = 0x80000002,
    // File system
    Open        = 0x00000001,
    Close       = 0x00000002,
    Read        = 0x00000003,
    Write       = 0x00000004,
    Lseek       = 0x00000005,
    Ioctl       = 0x00000006,
    Remove      = 0x00000007,
    Mkdir       = 0x00000008,
    Rmdir       = 0x00000009,
    GetStat     = 0x0000000A,
    GetDir      = 0x0000000B,
    // CDVD
    CdvdInit    = 0x10000001,
    CdvdRead    = 0x10000002,
    CdvdSeek    = 0x10000003,
    CdvdStop    = 0x10000004,
    CdvdGetType = 0x10000005,
    CdvdGetToc  = 0x10000006,
    CdvdGetDisc = 0x10000007,
    // SPU2
    Spu2Init    = 0x20000001,
    Spu2SetVol  = 0x20000002,
    Spu2Play    = 0x20000003,
    // PAD
    PadInit     = 0x30000001,
    PadRead     = 0x30000002,
    // Memory card
    McInit      = 0x40000001,
    McRead      = 0x40000002,
    McWrite     = 0x40000003,
    McFormat    = 0x40000003,
};

struct SifRpcRequest {
    u32 cmd;
    u32 rpc_id;
    std::vector<u32> args;
};

struct SifRpcResponse {
    u32 rpc_id;
    s32 result;
    std::vector<u32> data;
};

// EE-side SBUS register offsets (relative to 0x1000F200), see header comment.
enum SifReg : u32 {
    kRegMscom   = 0x00,
    kRegSmcom   = 0x10,
    kRegMsflg   = 0x20,
    kRegSmflg   = 0x30,
    kRegCtrl    = 0x40,
    kRegF260    = 0x60,
    kRegStat0   = 0x100,  // SIF0 fifo0 occupancy
    kRegStat1   = 0x110,  // SIF1 fifo1 occupancy
    kRegFifo0   = 0x180,  // FIFO0 data (EE reads)
    kRegFifo1   = 0x1C0,  // FIFO1 data (EE writes)
};

// Fixed bits ORed into every F240 CTRL/status read-back (pcsx2 HwRead.cpp).
constexpr u32 kCtrlReadMask = 0xF0000102u;
// F240 status bits maintained by DMA start/end hooks.
constexpr u32 kCtrlSif0End   = 0x00000020u;
constexpr u32 kCtrlSif1End   = 0x00000040u;
constexpr u32 kCtrlSif0Busy  = 0x00002000u;
constexpr u32 kCtrlSif1Busy  = 0x00004000u;

class Sif {
public:
    // Probe counters consumed by the unit test and NOTES report.
    struct ProbeStats {
        u64 ee_write   = 0;  // words pushed fifo1 (EE->IOP)
        u64 iop_write  = 0;  // words pushed fifo0 (IOP->EE)
        u64 ee_read    = 0;  // words popped fifo0 by EE side
        u64 iop_read   = 0;  // words popped fifo1 by IOP side
        u64 bulk_in    = 0;  // bulk words into fifo0
        u64 bulk_out   = 0;  // bulk words out of fifo1
        u64 rpc_request= 0;  // request_rpc() calls
        u64 rpc_done   = 0;  // complete_rpc() calls
        u64 drops      = 0;  // words dropped because a FIFO was full
    };

    Sif() = default;
    void reset();

    // Optional hook used by probes to report the caller EE PC. The bus.cpp
    // integration installs it; left null the probe records PC = 0.
    using PcHook = u32 (*)();
    void set_pc_hook(PcHook h) { pc_hook_ = h; }

    // ---- Mailbox / flag raw accessors (used by IOP module + old bus paths) ----
    u32 mscom() const { std::lock_guard<std::mutex> lk(m_); return mscom_; }
    u32 smcom() const { std::lock_guard<std::mutex> lk(m_); return smcom_; }
    void set_mscom(u32 v);
    void set_smcom(u32 v);

    // ---- Single-word FIFO ports (probed) ----
    // EE -> IOP: push fifo1.
    void ee_write(u32 v);
    // IOP -> EE: push fifo0.
    void iop_write(u32 v);
    // Bidirectional debug channel.
    void sif2_write(u32 v);

    // EE reads a word IOP pushed to fifo0; false when empty.
    bool ee_read(u32& out);
    // IOP reads a word EE pushed to fifo1; false when empty.
    bool iop_read(u32& out);
    bool sif2_read(u32& out);

    // ---- DMA bulk transfers ----
    // SIF0: IOP -> fifo0 (EE reads later). Returns words actually stored.
    u32  iop_write_bulk(const u32* src, u32 words);
    // SIF0: drain fifo0 into dst; returns words copied.
    u32  ee_read_bulk(u32* dst, u32 words);
    // SIF1: EE -> fifo1 (IOP reads later). Returns words actually stored.
    u32  ee_write_bulk(const u32* src, u32 words);
    // SIF1: drain fifo1 into dst; returns words copied.
    u32  iop_read_bulk(u32* dst, u32 words);

    // ---- Unified MMIO entry (bus.cpp forwards 0x1000F2xx here) ----
    // Returns true if the offset belongs to SIF; false leaves the value to the
    // bus (e.g. MCH registers 0x430/0x440 are owned by bus.cpp).
    bool mmio_read32(u32 ofs, u32& out);
    bool mmio_write32(u32 ofs, u32 val);

    // DMA lifecycle hooks: DMAC channel 5/6 notify busy/end status into F240.
    void notify_dma_start(int ch);
    void notify_dma_end(int ch);

    // ---- RPC compat mailbox (behaviour preserved) ----
    // Pending: 0xFFFFFFFF. Completed: the rec_id published by complete_rpc().
    u32 rpc_mailbox() const { std::lock_guard<std::mutex> lk(m_); return rpc_completed_ ? rpc_mailbox_ : 0xFFFFFFFFu; }
    bool rpc_completed() const { std::lock_guard<std::mutex> lk(m_); return rpc_completed_; }
    void complete_rpc(u32 rec_id);
    void request_rpc(u32 rec_id);

    // ---- FIFO introspection ----
    size_t fifo0_size() { std::lock_guard<std::mutex> lk(m_); return fifo0_.size(); }
    size_t fifo1_size() { std::lock_guard<std::mutex> lk(m_); return fifo1_.size(); }
    size_t fifo2_size() { std::lock_guard<std::mutex> lk(m_); return fifo2_.size(); }
    bool   fifo0_empty() { std::lock_guard<std::mutex> lk(m_); return fifo0_.empty(); }
    bool   fifo1_empty() { std::lock_guard<std::mutex> lk(m_); return fifo1_.empty(); }
    u32    fifo0_occupancy();
    u32    fifo1_occupancy();

    // RPC processing: real packet parsing stays in the IOP module; this stub
    // exists so the interface is complete and linkable.
    bool process_rpc();

    // Register an RPC handler (IOP side, reserved).
    using RpcHandler = std::function<SifRpcResponse(const SifRpcRequest&)>;
    void register_rpc_handler(u32 cmd, RpcHandler handler) {
        std::lock_guard<std::mutex> lk(m_);
        rpc_handlers_[cmd] = std::move(handler);
    }

    // Probe stats snapshot (locked).
    ProbeStats probe_stats() const;
    // Emit a probe summary line through the logger (for the NOTES report).
    void dump_probe_stats(const char* tag) const;

private:
    bool push(std::deque<u32>& q, u32 v);
    bool pop(std::deque<u32>& q, u32& out);
    u32  push_bulk(std::deque<u32>& q, const u32* src, u32 words);
    u32  pop_bulk(std::deque<u32>& q, u32* dst, u32 words);

    mutable std::mutex m_;
    std::deque<u32> fifo0_, fifo1_, fifo2_;

    u32 mscom_  = 0, smcom_ = 0;
    u32 msflg_  = 0x00010000u;  // MSFLG bit16 = ready
    u32 smflg_  = 0x00010000u;  // SMFLG bit16 = ready
    u32 ctrl_   = 0;
    u32 f260_   = 0x00010000u;

    u32 rpc_mailbox_ = 0;
    bool rpc_completed_ = false;

    PcHook pc_hook_ = nullptr;

    mutable ProbeStats stats_;

    std::unordered_map<u32, RpcHandler> rpc_handlers_;

    static constexpr size_t kFifoCapacity = 1024;
};

} // namespace vsr
