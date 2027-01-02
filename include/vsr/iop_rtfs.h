// =============================================================================
//  VESPERA PS2 emulator — RenderWare rtfs (RtSkyIOPFSystem) IOP file service
//  File: include/vsr/iop_rtfs.h
//
//  RenderWare titles do file I/O over their own IOP RPC service ("rtfs")
//  instead of the generic IOMAN/FILEIO RPC. The service behind the EE-side
//  RtSkyIOPFSystem* wrappers lives in the IRXS.BIN module `rtfsiop`
//  (IRXS index 13, ELF @ 0x62400, entry 0x2CC).
//
//  This module is the semantic layer only:
//    * it owns the rtfs-facing request/reply vocabulary and open handle table;
//    * the actual disc bytes are served read-only by ISOFileSystem (isofs.cpp
//      is treated as a library and is never modified);
//    * SIF RPC packet marshalling/unmarshalling stays with the SIF wrapper
//      (G3 / sif_iop.cpp) — this layer does not touch SIF packets.
//
//  Method names accepted by dispatch() are case-insensitive. The short names
//  mirror the RtSkyIOPFSystemOpen / Read / Seek / Close / GetFileSize family;
//  the fully qualified RW names are aliases for the same handlers.
// =============================================================================
#pragma once

#include "vsr/common.h"
#include "vsr/isofs.h"
#include <string>

namespace vsr {

// rtfs status codes. Negative values mirror the PS2 iomanX-style error set so
// the SIF wrapper can forward them unchanged to the EE.
enum RtfsStatus : s32 {
    RTFS_OK       =  0,
    RTFS_EIO      = -5,
    RTFS_ENOENT   = -2,
    RTFS_EBADFD   = -9,
    RTFS_EINVAL   = -22,
    RTFS_EPERM    = -13,
};

// Minimal descriptor returned by get_file_size / open reply.
struct RtfsFileInfo {
    std::string path;
    u32 size   = 0;
    u32 lba    = 0;
    bool is_dir = false;
};

// RPC request passed from the SIF wrapper to the semantic layer.
struct RtfsRequest {
    std::string path;      // PS2-style path (open / stat / initialize targets)
    s32  fd     = -1;      // handle for read / seek / close
    s32  offset = 0;       // seek argument
    u32  whence = 0;       // seek mode: 0 SET, 1 CUR, 2 END
    u8*  out    = nullptr; // reply scratch buffer, caller owned
    u32  out_size = 0;
};

// RPC reply filled by the semantic layer.
struct RtfsReply {
    u32 out_len = 0;       // valid bytes in out
    u32 value   = 0;       // handler-specific scalar result (fd / size / count)
};

class RtfsServer {
public:
    explicit RtfsServer(ISOFileSystem& iso);
    ~RtfsServer();

    // ---- RPC dispatch (semantic entry used by the SIF wrapper) ----
    // method : one of the registered rtfs method names (see .cpp table).
    // req    : request arguments; reply is written into reply.
    // Returns RTFS_OK or a negative RtfsStatus.
    s32 dispatch(const std::string& method, const RtfsRequest& req, RtfsReply& reply);

    // ---- RtSkyIOPFSystem* semantic handlers ----
    // Open a regular file. Returns fd >= 0, or a negative RtfsStatus.
    s32 open(const std::string& path);
    // Read up to size bytes from the current handle offset. Returns bytes read.
    s32 read(s32 fd, u8* dst, u32 size);
    // Reposition the handle. whence: 0 = SET, 1 = CUR, 2 = END.
    s32 seek(s32 fd, s32 offset, u32 whence);
    // Release a handle. Returns RTFS_OK or negative status.
    s32 close(s32 fd);
    // Stat a path without opening it. Fills size/is_dir on success.
    s32 get_file_size(const std::string& path, RtfsFileInfo& info);
    // HDD init stub: this title has no HDD partition; report success so the
    // service can register its cdrom/host devices without blocking on an HDD.
    s32 initialize_hdd();

    // ---- evidence counters (one unit = one successful call) ----
    u32 open_count()  const { return open_count_;  }
    u32 read_count()  const { return read_count_;  }
    u32 close_count() const { return close_count_; }

    // Public so the SIF layer and tests can normalise paths the same way.
    static std::string normalize_path(const std::string& ps2_path);

private:
    static constexpr u32 kMaxHandles = 16;

    struct Handle {
        bool        in_use = false;
        ISOFileEntry entry;
        u32         offset = 0;
    };

    Handle* handle_for(s32 fd, s32& status);
    s32  read_from_entry(const ISOFileEntry& e, u32 offset, u8* dst, u32 size);

    ISOFileSystem& iso_;
    Handle         handles_[kMaxHandles];
    u32 open_count_  = 0;
    u32 read_count_  = 0;
    u32 close_count_ = 0;
};

} // namespace vsr
