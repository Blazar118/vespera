// =============================================================================
//  VESPERA PS2 emulator — RenderWare rtfs (RtSkyIOPFSystem) IOP file service
//  File: src/iop_rtfs.cpp
//
//  See include/vsr/iop_rtfs.h for the layer contract. This file only builds on
//  the read-only ISOFileSystem library; it does not implement SIF packets.
// =============================================================================
#include "vsr/iop_rtfs.h"
#include "vsr/logger.h"
#include <cstring>
#include <algorithm>
#include <cctype>

namespace vsr {

namespace {

// Lowercase an ASCII copy for case-insensitive method matching.
std::string to_lower(const std::string& s) {
    std::string out = s;
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

} // namespace

// -----------------------------------------------------------------------------
// Normalise a PS2-style path into the key ISOFileSystem::find() expects.
//   "cdrom0:\\SLPS_204.20;1"  ->  "SLPS_204.20"
//   "MPEG/OP.PSS"             ->  "MPEG/OP.PSS"
// Rules: strip "<device>:" prefix, backslash -> slash, uppercase, drop the
// ";version" suffix, collapse repeated slashes, trim leading slashes/spaces.
// -----------------------------------------------------------------------------
std::string RtfsServer::normalize_path(const std::string& ps2_path) {
    std::string s = ps2_path;

    // Drop an optional device prefix such as "cdrom0:", "host:", "hdd0:".
    const size_t colon = s.find(':');
    const size_t first_sep = s.find_first_of("/\\");
    if (colon != std::string::npos && (first_sep == std::string::npos || colon < first_sep))
        s.erase(0, colon + 1);

    for (char& c : s) {
        if (c == '\\') c = '/';
        else if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
    }

    // Drop the ISO9660 version suffix ";1".
    const size_t semi = s.find(';');
    if (semi != std::string::npos) s.erase(semi);

    // Collapse repeated slashes and trim leading/trailing slashes/spaces.
    std::string out;
    bool prev_slash = true;
    for (char c : s) {
        if (c == '/') {
            if (!prev_slash) out.push_back('/');
            prev_slash = true;
        } else {
            out.push_back(c);
            prev_slash = false;
        }
    }
    while (!out.empty() && (out.front() == '/' || out.front() == ' ')) out.erase(out.begin());
    while (!out.empty() && (out.back() == '/' || out.back() == ' ')) out.pop_back();
    return out;
}

RtfsServer::RtfsServer(ISOFileSystem& iso) : iso_(iso) {}
RtfsServer::~RtfsServer() = default;

RtfsServer::Handle* RtfsServer::handle_for(s32 fd, s32& status) {
    if (fd < 0 || static_cast<u32>(fd) >= kMaxHandles) {
        status = RTFS_EBADFD;
        return nullptr;
    }
    Handle& h = handles_[static_cast<u32>(fd)];
    if (!h.in_use) {
        status = RTFS_EBADFD;
        return nullptr;
    }
    status = RTFS_OK;
    return &h;
}

// Read `size` bytes of entry starting at `offset`, honouring sector boundaries.
s32 RtfsServer::read_from_entry(const ISOFileEntry& e, u32 offset, u8* dst, u32 size) {
    if (offset >= e.size) return 0;
    const u32 remaining = e.size - offset;
    const u32 want = std::min(size, remaining);
    if (want == 0) return 0;

    const u32 start_sec = offset / 2048u;
    const u32 end_off  = offset + want - 1;
    const u32 end_sec  = end_off / 2048u;
    const u32 sectors  = end_sec - start_sec + 1;

    std::vector<u8> tmp(static_cast<size_t>(sectors) * 2048u, 0);
    iso_.read_sectors(e.lba + start_sec, sectors, tmp.data());
    const u32 local_off = offset % 2048u;
    std::memcpy(dst, tmp.data() + local_off, want);
    return static_cast<s32>(want);
}

// ---- RtSkyIOPFSystem* semantic handlers ----

s32 RtfsServer::open(const std::string& path) {
    const std::string key = normalize_path(path);
    ISOFileEntry e;
    if (!iso_.find(key, e)) {
        VSR_LOG(IOP, Warn, "[RTFS] open miss: %s", path.c_str());
        return RTFS_ENOENT;
    }
    if (e.is_dir) {
        VSR_LOG(IOP, Warn, "[RTFS] open on directory: %s", path.c_str());
        return RTFS_EINVAL;
    }
    for (u32 i = 0; i < kMaxHandles; ++i) {
        if (!handles_[i].in_use) {
            Handle& h = handles_[i];
            h.in_use  = true;
            h.entry   = e;
            h.offset  = 0;
            ++open_count_;
            VSR_LOG(IOP, Info, "[RTFS] open fd=%u path=%s size=%u", i, path.c_str(), e.size);
            return static_cast<s32>(i);
        }
    }
    VSR_LOG(IOP, Warn, "[RTFS] open: handle table full");
    return RTFS_EIO;
}

s32 RtfsServer::read(s32 fd, u8* dst, u32 size) {
    s32 status;
    Handle* h = handle_for(fd, status);
    if (!h) return status;
    if (!dst || size == 0) return RTFS_EINVAL;

    const s32 got = read_from_entry(h->entry, h->offset, dst, size);
    if (got > 0) h->offset += static_cast<u32>(got);
    ++read_count_;
    VSR_LOG(IOP, Info, "[RTFS] read fd=%u bytes=%d off=%u", fd, got, h->offset);
    return got;
}

s32 RtfsServer::seek(s32 fd, s32 offset, u32 whence) {
    s32 status;
    Handle* h = handle_for(fd, status);
    if (!h) return status;

    u32 target = 0;
    if (whence == 0) {            // SEEK_SET
        target = static_cast<u32>(std::max<s32>(offset, 0));
    } else if (whence == 1) {     // SEEK_CUR
        const s32 cur = static_cast<s32>(h->offset);
        target = static_cast<u32>(std::max<s32>(cur + offset, 0));
    } else if (whence == 2) {     // SEEK_END
        const s32 end = static_cast<s32>(h->entry.size);
        target = static_cast<u32>(std::max<s32>(end + offset, 0));
    } else {
        return RTFS_EINVAL;
    }
    if (target > h->entry.size) target = h->entry.size;
    h->offset = target;
    VSR_LOG(IOP, Info, "[RTFS] seek fd=%u off=%u whence=%u", fd, target, whence);
    return RTFS_OK;
}

s32 RtfsServer::close(s32 fd) {
    s32 status;
    Handle* h = handle_for(fd, status);
    if (!h) return status;
    h->in_use = false;
    ++close_count_;
    VSR_LOG(IOP, Info, "[RTFS] close fd=%u", fd);
    return RTFS_OK;
}

s32 RtfsServer::get_file_size(const std::string& path, RtfsFileInfo& info) {
    const std::string key = normalize_path(path);
    ISOFileEntry e;
    if (!iso_.find(key, e)) return RTFS_ENOENT;
    info.path  = e.full_path;
    info.size  = e.size;
    info.lba   = e.lba;
    info.is_dir = e.is_dir;
    return RTFS_OK;
}

s32 RtfsServer::initialize_hdd() {
    // No HDD partition on this title; report success so the rtfs service can
    // register its cdrom/host devices instead of blocking on an HDD handshake.
    VSR_LOG(IOP, Info, "[RTFS] InitializeHDD stub: success (no HDD on this title)");
    return RTFS_OK;
}

// ---- RPC dispatch: method name -> semantic handler ----

s32 RtfsServer::dispatch(const std::string& method, const RtfsRequest& req, RtfsReply& reply) {
    const std::string m = to_lower(method);
    reply.out_len = 0;
    reply.value   = 0;

    if (m == "open" || m == "rtskyiopfsystemopen" || m == "fsopen") {
        const s32 fd = open(req.path);
        reply.value = static_cast<u32>(fd);
        if (fd >= 0 && req.out && req.out_size >= 4) {
            std::memcpy(req.out, &fd, 4);
            reply.out_len = 4;
        }
        return fd >= 0 ? RTFS_OK : fd;
    }
    if (m == "read" || m == "rtskyiopfsystemread") {
        const s32 got = read(req.fd, req.out, req.out_size);
        reply.value = static_cast<u32>(got);
        return got >= 0 ? RTFS_OK : got;
    }
    if (m == "seek" || m == "rtskyiopfsystemseek") {
        return seek(req.fd, req.offset, req.whence);
    }
    if (m == "close" || m == "rtskyiopfsystemclose") {
        return close(req.fd);
    }
    if (m == "getfilesize" || m == "rtskyiopfsystemgetfilesize" || m == "stat") {
        RtfsFileInfo info;
        const s32 st = get_file_size(req.path, info);
        if (st == RTFS_OK) {
            reply.value = info.size;
            if (req.out && req.out_size >= 8) {
                u32 sz = info.size, lb = info.lba;
                std::memcpy(req.out, &sz, 4);
                std::memcpy(req.out + 4, &lb, 4);
                reply.out_len = 8;
            }
        }
        return st;
    }
    if (m == "initializehdd" || m == "rtskyiopfsysteminitializehdd") {
        return initialize_hdd();
    }

    VSR_LOG(IOP, Warn, "[RTFS] unknown method: %s", method.c_str());
    return RTFS_EINVAL;
}

} // namespace vsr
