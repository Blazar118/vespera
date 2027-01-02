// =============================================================================
//  VESPERA PS2 emulator —— SIFMAN / SIFCMD IOP-side RPC server
//  File: src/sif_iop.cpp
//
//  See include/vsr/sif_iop.h for the packet layout and the integration seam.
//  This module only talks to the Sif FIFO layer and the Bus; it does not run
//  any IOP thread itself.
// =============================================================================
#include "vsr/sif_iop.h"
#include "vsr/bus.h"

namespace vsr {

// Keep the hot probe log readable: first N packets are logged verbatim.
static constexpr u32 kProbeLineLimit = 32;

namespace {

// EE RDRAM window bounds used to validate a Call receive buffer address.
constexpr u32 kRamLo = 0x00200000u;
constexpr u32 kRamHi = 0x02000000u;
constexpr u32 kMaxRecvSize = 0x10000u;

} // namespace

SifIop::SifIop(Bus* bus, Sif* sif) : bus_(bus), sif_(sif) {}

void SifIop::reset() {
    server_by_rpc_.clear();
    stats_ = SifIopStats{};
}

// -----------------------------------------------------------------------------
// Packet parsing
// -----------------------------------------------------------------------------
bool SifIop::parse(const std::vector<u32>& w, Parsed& p) const {
    if (w.size() < 3) return false;

    p.hdr0 = w[0];
    p.hdr1 = w[1];

    // The cid word carries bit31. It sits at index 2 (standard SifCmdHeader)
    // or index 3 (one extra header word precedes it).
    size_t cidPos = 2;
    if ((w[2] & 0x80000000u) != 0) {
        cidPos = 2;
    } else if (w.size() > 3 && (w[3] & 0x80000000u) != 0) {
        cidPos = 3;
    } else {
        return false;
    }
    p.cid = w[cidPos];
    p.opt = (cidPos + 1 < w.size()) ? w[cidPos + 1] : 0u;

    auto field = [&](size_t rel) -> u32 {
        const size_t i = cidPos + rel;
        return (i < w.size()) ? w[i] : 0u;
    };
    p.recId    = field(2);
    p.pktAddr  = field(3);
    p.rpcId    = field(4);
    p.client   = field(5);
    p.func     = field(6);
    p.sendSize = field(7);
    p.receive  = field(8);
    p.recvSize = field(9);
    p.rmode    = field(10);
    p.server   = field(11);

    // SIF header decode (see sif_iop.h header comment).
    p.psize = p.hdr0 & 0xFFu;
    p.dsize = p.hdr0 >> 8;
    p.mode  = p.hdr1 & 0xFFu;
    p.dest  = p.hdr1 & 0x00FFFFFFu;
    p.src   = p.hdr1 >> 24;
    p.tcode = 0; // tcode lives in the DMA tag, not the command payload.

    p.valid = true;
    return true;
}

// -----------------------------------------------------------------------------
// Reply helpers
// -----------------------------------------------------------------------------
void SifIop::push_reply(const Parsed& p, s32 result, u32 body0, u32 body1) {
    if (!sif_) return;

    // Reply SIF header + RPC body:
    //   hdr0, hdr1, cid, opt, rec_id, rpc_id, function, result, cid, server
    const u32 reply[10] = {
        p.hdr0, p.hdr1, p.cid, p.opt,
        p.recId, p.rpcId, p.func, static_cast<u32>(result), p.cid,
        body0,
    };
    for (u32 i = 0; i < 10; ++i) {
        sif_->iop_write(reply[i]);
        ++stats_.replyWords;
    }
    sif_->iop_write(body1);
    ++stats_.replyWords;

    // Publish the RPC completion mailbox so the EE SifWaitRpc stub stops
    // spinning on timer3 COMP (0x10001820).
    sif_->complete_rpc(p.recId);
}

void SifIop::answer_init(const Parsed& p) {
    // SIFCMD Init: acknowledge and keep the SMCOM ready handshake bit set.
    if (sif_) sif_->set_smcom(0x00010000u);
    push_reply(p, 0, 0, 0);
    ++stats_.initAck;
}

void SifIop::answer_bind(const Parsed& p) {
    // Record the rpc_id -> server handle mapping. The guest's libcdvd / libpad
    // polling code watches client.server != 0 (struct offset +0x24).
    const u32 handle = p.server ? p.server : 0x00000101u;
    server_by_rpc_[p.rpcId] = handle;

    if (bus_ && p.client >= kRamLo && p.client < kRamHi) {
        bus_->write32(p.client + 0x00u, 0x00000101u); // hdr.pkt_addr area
        bus_->write32(p.client + 0x04u, p.rpcId);     // hdr.rpc_id
        bus_->write32(p.client + 0x24u, handle);     // server handle
    }
    push_reply(p, 0, p.rpcId, handle);
    ++stats_.bind;
}

u32 SifIop::answer_call(const Parsed& p) {
    const u32 phys = p.receive & 0x1FFFFFFFu;
    const bool valid = (phys >= kRamLo && phys < kRamHi &&
                        p.recvSize > 0 && p.recvSize < kMaxRecvSize);

    u32 bytesWritten = 0;
    if (valid && bus_) {
        // Zero-fill the receive buffer first, then publish the rpc_result.
        for (u32 k = 0; k < p.recvSize; ++k) bus_->write8(phys + k, 0);
        // Most services return 1 (success) in the first result word; the
        // second word carries the server handle / id.
        bus_->write32(phys + 0x00u, 1u);
        if (p.recvSize >= 8) bus_->write32(phys + 0x04u, p.func);
        bytesWritten = p.recvSize;

        ++stats_.realReply;
        if (stats_.realReply <= kProbeLineLimit) {
            VSR_INFO(IOP,
                     "SIF-IOP 真应答 cid=0x%08X rpc_id=0x%08X function=0x%08X bytes=%u",
                     p.cid, p.rpcId, p.func, bytesWritten);
        }
    } else {
        VSR_WARN(IOP,
                 "SIF-IOP Call dropped: recv=0x%08X size=%u out of EE RAM",
                 p.receive, p.recvSize);
    }

    const u32 server = server_by_rpc_.count(p.rpcId) ? server_by_rpc_[p.rpcId]
                                                     : p.server;
    push_reply(p, 1, p.rpcId, server);
    ++stats_.call;
    return bytesWritten;
}

// -----------------------------------------------------------------------------
// Public entry
// -----------------------------------------------------------------------------
bool SifIop::handle_packet(const std::vector<u32>& w) {
    Parsed p;
    if (!parse(w, p)) {
        ++stats_.bad;
        return false;
    }

    if (stats_.packets < kProbeLineLimit) {
        VSR_INFO(IOP,
                 "SIF-IOP recv #%llu cid=0x%08X rpc_id=0x%08X function=0x%08X "
                 "client=0x%08X recv=0x%08X:%u",
                 (unsigned long long)stats_.packets, p.cid, p.rpcId, p.func,
                 p.client, p.receive, p.recvSize);
    }
    ++stats_.packets;

    switch (p.cid) {
    case kSifIopInit:
    case kSifIopAck:
        answer_init(p);
        return true;
    case kSifIopBind:
        answer_bind(p);
        return true;
    case kSifIopCall:
        answer_call(p);
        return true;
    default:
        // Generic system-RPC ack: anything in 0x80000000..0x8000000F gets a
        // success reply so the guest does not spin on an unanswered command.
        if (p.cid >= kSifIopRangeLo && p.cid <= kSifIopRangeHi) {
            push_reply(p, 0, p.rpcId, 0);
            ++stats_.initAck;
            return true;
        }
        ++stats_.bad;
        return false;
    }
}

u32 SifIop::process_pending() {
    if (!sif_) return 0;

    u32 handled = 0;
    for (;;) {
        // Drain the 4-word IOP DMA tag first:
        //   dest, words, tag, tag2.
        u32 tag[4] = {0, 0, 0, 0};
        if (!sif_->iop_read(tag[0])) break;
        sif_->iop_read(tag[1]);
        sif_->iop_read(tag[2]);
        sif_->iop_read(tag[3]);

        u32 words = tag[1] & 0xFFFFCu;
        if (words > 0x10000u) words = 0x10000u; // sanity clamp

        std::vector<u32> pkt;
        pkt.reserve(words ? words : 1);
        for (u32 i = 0; i < words; ++i) {
            u32 v = 0;
            if (!sif_->iop_read(v)) break;
            pkt.push_back(v);
        }

        if (pkt.empty()) {
            ++stats_.bad;
            continue;
        }
        if (handle_packet(pkt)) ++handled;
    }
    return handled;
}

} // namespace vsr
