// =============================================================================
//  VESPERA PS2 emulator —— SIFMAN / SIFCMD IOP-side RPC server
//  File: include/vsr/sif_iop.h
//
//  This module is the IOP-side counterpart of the EE-side SIF link. It owns
//  the SIF1 (EE -> IOP) request FIFO and produces the SIF0 (IOP -> EE) reply
//  packets for the system RPC commands the game actually sends during boot
//  (observed on Nexus.iso, fast_boot path):
//
//    0x80000000  generic Ack / SIFCMD init handshake
//    0x80000002  SIFCMD Init (EE publishes its receive buffer)
//    0x80000009  RPC Bind    (bind an rpc_id to a server handle)
//    0x8000000A  RPC Call    (invoke the bound server function)
//
//  Packet layout (PS2 SIF, mirrored from the real traffic captured in the
//  probe logs):
//
//    DMA tag (4 words, drained by this module from fifo1):
//      word0 = dest (IOP RAM address, low 24 bits)
//      word1 = size in words (masked to 4-byte alignment)
//      word2 = tag id
//      word3 = tag2 / chain continuation
//
//    Command packet (the `size` words that follow the tag):
//      hdr0 / hdr1 : SIF command header words
//                    hdr0 bits: psize:8 | dsize:24
//                    hdr1 bits: mode:8  | dest:24 | src:8 | tcode:8
//      cid         : command id (bit31 set), sits at word 2 or 3
//      opt         : command option word
//    RPC extension (after the cid word):
//      rec_id, pkt_addr, rpc_id, client, func (fno for Call / sid for Bind),
//      send_size, receive (EE receive buffer phys), recv_size, rmode, server
//
//  Reply packet pushed to fifo0:
//      hdr0, hdr1, cid, opt,
//      rec_id, rpc_id, function, result, server
//
//  Load-bearing contract for the Call path: after a Bind succeeded, the first
//  Call must write a non-zero rpc_result into the EE receive buffer. Writing
//  back zero makes the guest treat the call as failed and re-bind forever.
//
//  Integration seam (to be wired by the frame loop owner): the Emulator frame
//  chunk currently drains fifo1 through IOP::sif_process_rpc(). Replace that
//  call with SifIop::process_pending(); this module then owns the whole
//  SIF1 request / SIF0 reply lifecycle.
// =============================================================================
#pragma once

#include "vsr/common.h"
#include "vsr/sif.h"
#include <vector>
#include <unordered_map>

namespace vsr {

class Bus;

// RPC command ids observed on the EE->IOP link (Nexus.iso).
enum SifIopCid : u32 {
    kSifIopAck   = 0x80000000u,
    kSifIopInit  = 0x80000002u,
    kSifIopBind  = 0x80000009u,
    kSifIopCall  = 0x8000000Au,
    // Commands inside the 0x80000000..0x8000000F system RPC range are all
    // answered by a generic success ack unless specialized above.
    kSifIopRangeLo = 0x80000000u,
    kSifIopRangeHi = 0x8000000Fu,
};

// Probe counters consumed by the G3 probe / NOTES report.
struct SifIopStats {
    u64 packets    = 0;  // SIF command packets parsed
    u64 initAck   = 0;  // Init / generic ack answers
    u64 bind      = 0;  // Bind commands handled
    u64 call      = 0;  // Call commands handled
    u64 realReply = 0;  // Call replies written to a live EE receive buffer
    u64 replyWords= 0;  // words pushed to fifo0
    u64 bad       = 0;  // packets dropped as malformed
};

class SifIop {
public:
    SifIop(Bus* bus, Sif* sif);
    ~SifIop() = default;

    void reset();

    // Drain every pending EE->IOP packet from fifo1 and answer each one.
    // Returns the number of packets handled.
    u32 process_pending();

    // Parse and answer one packet from explicit words (unit-test friendly).
    // Returns true when a reply packet was produced.
    bool handle_packet(const std::vector<u32>& words);

    const SifIopStats& stats() const { return stats_; }

private:
    struct Parsed {
        bool valid = false;
        u32 hdr0 = 0, hdr1 = 0;
        u32 cid = 0, opt = 0;
        u32 recId = 0, pktAddr = 0, rpcId = 0, client = 0;
        u32 func = 0;         // fno (Call) or sid (Bind)
        u32 sendSize = 0, receive = 0, recvSize = 0, rmode = 0, server = 0;
        // Decoded SIF header fields.
        u32 psize = 0, dsize = 0, mode = 0, dest = 0, src = 0, tcode = 0;
    };

    bool parse(const std::vector<u32>& w, Parsed& out) const;
    void push_reply(const Parsed& p, s32 result, u32 replyBody0, u32 replyBody1);
    void answer_init(const Parsed& p);
    void answer_bind(const Parsed& p);
    // Write the rpc_result into the EE receive buffer; returns bytes written.
    u32 answer_call(const Parsed& p);

    Bus* bus_ = nullptr;
    Sif* sif_ = nullptr;
    // rpc_id -> server handle published by a successful Bind.
    std::unordered_map<u32, u32> server_by_rpc_;
    SifIopStats stats_;
};

} // namespace vsr
