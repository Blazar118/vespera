// =============================================================================
//  VESPERA PS2 emulator - IOP-side CDVDMAN / CDVDSTM semantic layer
//  File: include/vsr/iop_cdvd.h
//
//  This class is the server-side semantic layer behind the IOP CDVDMAN,
//  CDVDSTM and CDVDFSV IRX modules. It deliberately does NOT touch SIF, MMIO
//  registers, DMA channels or the EE bus: those belong to the IOP / SIF / DMAC
//  layers. Here we only model the disc itself:
//    * cdvdman : init / disc type / seek / raw 2352 sector read / TOC / dir
//    * cdvdstm : open / read / close a synchronous stream with a ring buffer
//    * cdvdfsv : thin wrapper over cdvdman sector reads (getdir + file lookup)
//
//  Raw sector layout (Mode2 / 2352, confirmed against C:\iso\Nexus.iso):
//    +0   sync[12] : 00 FF FF FF FF FF FF FF FF FF FF 00
//    +12  ID[3]    : minute / second / frame (BCD)
//    +15  mode     : 0x02 for Mode2
//    +16  header[4]
//    +24  user data[2048]
//    +2072 ECC / EDC tail
// =============================================================================
#pragma once

#include "vsr/common.h"
#include "vsr/isofs.h"
#include <string>
#include <vector>

namespace vsr {

// Disc type codes reported by cdGetDiscType (matches the existing CDVD layer).
enum IopCdvdDiscType : u8 {
    IOP_CDVD_NONE    = 0x00,
    IOP_CDVD_PS1_CD  = 0x11,
    IOP_CDVD_PS2_CD  = 0x12,
    IOP_CDVD_PS2_DVD = 0x14,
};

// Snapshot returned by the get-toc RPC handler.
struct IopCdvdToc {
    u8  disc_type    = IOP_CDVD_NONE;
    u32 first_lba    = 0;
    u32 last_lba     = 0;
    u32 sector_count = 0;
    u32 track_count  = 1;
};

// cdvdstm stream result codes (0 = OK, <0 = error, mirrors the IRX contract).
enum IopCdvdStreamResult : int {
    IOP_STREAM_OK          = 0,
    IOP_STREAM_ERR_INVALID  = -1,
    IOP_STREAM_ERR_RANGE    = -2,
    IOP_STREAM_ERR_EOF      = -3,
};

// Visible state of one open stream (for diagnostics / the multi_streamer).
struct IopCdvdStreamInfo {
    u32 id         = 0;
    u32 start_lba  = 0;
    u32 size       = 0;
    u32 pos        = 0;
    u32 buffered   = 0;
    bool open      = false;
};

class IopCdvd {
public:
    IopCdvd();
    ~IopCdvd();

    // Open the ISO read-only and parse the ISO9660 metadata layer.
    bool init(const std::string& iso_path);
    void shutdown();

    bool      ready() const;
    u8        disc_type() const    { return disc_type_; }
    u32       sector_count() const { return sector_count_; }
    u32       current_lba() const { return current_lba_; }
    const std::string& iso_path() const { return iso_path_; }

    // =========================================================================
    //  cdvdman: raw disc access
    // =========================================================================

    // Seek to an absolute LBA. Subsequent reads continue from there.
    bool seek(u32 lba);

    // Read one raw 2352-byte sector. dst must hold >= 2352 bytes.
    // Returns 2352 on success, 0 on failure.
    // Logs: "cdvd read sector=N bytes=2352".
    u32 read_sector(u32 lba, u8* dst);
    // Bulk read count raw sectors; returns bytes copied (count * 2352).
    u32 read_sectors(u32 lba, u32 count, u8* dst);

    // TOC snapshot for the CDVDMAN get-disc-type / get-toc handlers.
    bool get_toc(IopCdvdToc& out) const;

    // Directory listing. path "" or "/" resolves to root. Wraps ISOFileSystem.
    bool get_dir(const std::string& path, std::vector<ISOFileEntry>& out) const;
    // Look up a single file / directory by ISO9660 path.
    bool find_file(const std::string& path, ISOFileEntry& out) const;

    const ISOFileSystem& fs() const { return fs_; }

    // =========================================================================
    //  cdvdstm: synchronous streamed sector reader (ring buffered)
    //
    //  Real hardware streams asynchronously via the CDVD DMA; here every read
    //  is synchronous. The interface and return codes follow the IRX contract:
    //  open returns 0 / negative, read returns bytes consumed (0 at EOF).
    //  A cursor plus a drained ring buffer guarantee that repeated reads
    //  never replay an already consumed segment.
    // =========================================================================

    // Open a stream over `bytes` bytes starting at absolute LBA.
    int  stream_open(u32 lba, u32 bytes, u32& out_id);
    // Open a stream by ISO9660 file name (cdvdfsv path lookup).
    int  stream_open_file(const std::string& path, u32& out_id);
    // Read up to max_bytes from the stream cursor. Returns bytes read,
    // 0 at end-of-stream. Advances the cursor; never replays old data.
    u32  stream_read(u32 id, u8* dst, u32 max_bytes);
    int  stream_close(u32 id);
    bool stream_info(u32 id, IopCdvdStreamInfo& out) const;
    u32  stream_remaining(u32 id) const;
    u32  stream_count() const { return static_cast<u32>(streams_.size()); }

    // Raw sector header helpers (static, usable directly by tests).
    static constexpr u32 RAW_SECTOR_SIZE   = 2352;
    static constexpr u32 USER_SECTOR_SIZE = 2048;
    static bool check_sync(const u8* raw);
    static u8   sector_mode(const u8* raw);

private:
    struct Stream {
        u32 id         = 0;
        u32 start_lba = 0;
        u32 size       = 0;
        u32 pos        = 0;   // bytes consumed by the caller
        u32 fetched    = 0;  // bytes pulled off the disc (consumed + buffered)
        bool open      = false;
        std::vector<u8> ring; // fetched but not yet consumed bytes
        u32 ring_head  = 0;
    };

    bool open_raw(const std::string& iso_path);
    Stream* find_stream(u32 id);
    const Stream* find_stream(u32 id) const;
    bool stream_refill(Stream& s, u32 want_bytes);

    std::FILE*     raw_fp_ = nullptr;
    ISOFileSystem  fs_;
    std::string    iso_path_;
    u8             disc_type_    = IOP_CDVD_NONE;
    u32            sector_count_ = 0;
    u32            current_lba_   = 0;

    std::vector<Stream> streams_;
    u32               next_stream_id_ = 1;
};

} // namespace vsr
