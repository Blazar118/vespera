// =============================================================================
//  VESPERA PS2 emulator - IOP-side CDVDMAN / CDVDSTM semantic layer
//  File: src/iop_cdvd.cpp
// =============================================================================
#include "vsr/iop_cdvd.h"
#include "vsr/platform.h"
#include "vsr/logger.h"
#include <cstring>
#include <cstdio>
#include <algorithm>

namespace vsr {

namespace {

// Local ISO9660 path normalization (ISOFileSystem::normalize is private).
std::string normalize_path(std::string s) {
    for (char& c : s) {
        if (c == '\\') c = '/';
        else if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
    }
    const size_t semi = s.find(';');
    if (semi != std::string::npos) s = s.substr(0, semi);
    while (!s.empty() && s.front() == '/') s.erase(s.begin());
    while (!s.empty() && (s.back() == ' ' || s.back() == '\0')) s.pop_back();
    return s;
}

} // namespace

// =============================================================================
//  Construction / lifecycle
// =============================================================================

IopCdvd::IopCdvd() = default;

IopCdvd::~IopCdvd() { shutdown(); }

bool IopCdvd::init(const std::string& iso_path) {
    shutdown();
    iso_path_ = iso_path;

    if (!fs_.open(iso_path)) {
        VSR_ERROR(CDVD, "cdvd init: cannot open ISO '%s'", iso_path.c_str());
        return false;
    }
    if (!open_raw(iso_path)) {
        VSR_ERROR(CDVD, "cdvd init: raw sector stream unavailable for '%s'", iso_path.c_str());
        fs_.close();
        return false;
    }

    // Size from the file length; 2352 bytes per raw sector.
    if (std::fseek(raw_fp_, 0, SEEK_END) == 0) {
        const long end = std::ftell(raw_fp_);
        if (end > 0) {
            sector_count_ = static_cast<u32>(static_cast<u64>(end) / RAW_SECTOR_SIZE);
        }
        std::fseek(raw_fp_, 0, SEEK_SET);
    }

    // CD-sized Mode2 rip => PS2 CD; larger image => PS2 DVD.
    const u64 volume_bytes = static_cast<u64>(fs_.volume_sectors()) * USER_SECTOR_SIZE;
    disc_type_ = (volume_bytes > 800ull * 1024 * 1024) ? IOP_CDVD_PS2_DVD : IOP_CDVD_PS2_CD;

    VSR_INFO(CDVD, "cdvd init: '%s' type=0x%02X sectors=%u volume='%s'",
             iso_path.c_str(), disc_type_, sector_count_, fs_.volume_id().c_str());
    return true;
}

bool IopCdvd::open_raw(const std::string& iso_path) {
    raw_fp_ = fopen_utf8(iso_path, "rb");
    return raw_fp_ != nullptr;
}

void IopCdvd::shutdown() {
    streams_.clear();
    next_stream_id_ = 1;
    if (raw_fp_) { std::fclose(raw_fp_); raw_fp_ = nullptr; }
    fs_.close();
    iso_path_.clear();
    disc_type_    = IOP_CDVD_NONE;
    sector_count_ = 0;
    current_lba_  = 0;
}

bool IopCdvd::ready() const { return raw_fp_ != nullptr && fs_.is_open(); }

// =============================================================================
//  cdvdman: raw sector access
// =============================================================================

bool IopCdvd::seek(u32 lba) {
    if (!raw_fp_) return false;
    if (lba >= sector_count_) {
        VSR_WARN(CDVD, "cdvd seek: LBA %u out of range (%u sectors)", lba, sector_count_);
        return false;
    }
    current_lba_ = lba;
    return true;
}

u32 IopCdvd::read_sector(u32 lba, u8* dst) {
    if (!raw_fp_ || !dst) return 0;
    if (lba >= sector_count_) {
        VSR_ERROR(CDVD, "cdvd read: LBA %u out of range", lba);
        return 0;
    }
    const u64 off = static_cast<u64>(lba) * RAW_SECTOR_SIZE;
    if (std::fseek(raw_fp_, static_cast<long>(off), SEEK_SET) != 0) {
        VSR_ERROR(CDVD, "cdvd read: seek failed at sector %u", lba);
        return 0;
    }
    const size_t n = std::fread(dst, 1, RAW_SECTOR_SIZE, raw_fp_);
    if (n != RAW_SECTOR_SIZE) {
        VSR_ERROR(CDVD, "cdvd read: short read at sector %u (%zu bytes)", lba, n);
        return 0;
    }
    current_lba_ = lba;
    VSR_INFO(CDVD, "cdvd read sector=%u bytes=%u", lba, RAW_SECTOR_SIZE);
    return RAW_SECTOR_SIZE;
}

u32 IopCdvd::read_sectors(u32 lba, u32 count, u8* dst) {
    if (!raw_fp_ || !dst || count == 0) return 0;
    u32 done = 0;
    for (u32 i = 0; i < count; ++i) {
        if (read_sector(lba + i, dst + static_cast<size_t>(i) * RAW_SECTOR_SIZE) != RAW_SECTOR_SIZE) break;
        ++done;
    }
    return done * RAW_SECTOR_SIZE;
}

bool IopCdvd::get_toc(IopCdvdToc& out) const {
    if (!ready()) return false;
    out.disc_type    = disc_type_;
    out.first_lba    = 0;
    out.last_lba     = sector_count_ ? sector_count_ - 1 : 0;
    out.sector_count = sector_count_;
    out.track_count  = 1;
    return true;
}

bool IopCdvd::get_dir(const std::string& path, std::vector<ISOFileEntry>& out) const {
    out.clear();
    if (!fs_.is_open()) return false;

    const auto& all = fs_.root();
    const std::string key = normalize_path(path);
    if (key.empty() || key == "/") { out = all; return true; }

    for (const auto& e : all) {
        const std::string full = normalize_path(e.full_path);
        if (full == key || full.rfind(key + "/", 0) == 0) out.push_back(e);
    }
    return true;
}

bool IopCdvd::find_file(const std::string& path, ISOFileEntry& out) const {
    return fs_.find(path, out);
}

// =============================================================================
//  cdvdstm: ring-buffered synchronous stream
// =============================================================================

IopCdvd::Stream* IopCdvd::find_stream(u32 id) {
    for (auto& s : streams_) if (s.open && s.id == id) return &s;
    return nullptr;
}

const IopCdvd::Stream* IopCdvd::find_stream(u32 id) const {
    for (const auto& s : streams_) if (s.open && s.id == id) return &s;
    return nullptr;
}

int IopCdvd::stream_open(u32 lba, u32 bytes, u32& out_id) {
    if (!ready()) return IOP_STREAM_ERR_INVALID;
    if (bytes == 0) return IOP_STREAM_ERR_INVALID;

    const u32 sectors = (bytes + USER_SECTOR_SIZE - 1) / USER_SECTOR_SIZE;
    if (lba >= sector_count_ || sectors > sector_count_ - lba) {
        VSR_ERROR(CDVD, "cdvdstm stream open: LBA %u + %u sectors out of range", lba, sectors);
        return IOP_STREAM_ERR_RANGE;
    }

    Stream s;
    s.id         = next_stream_id_++;
    s.start_lba  = lba;
    s.size       = bytes;
    s.open       = true;
    streams_.push_back(std::move(s));
    out_id = streams_.back().id;

    VSR_INFO(CDVD, "cdvdstm stream open id=%u lba=%u bytes=%u", out_id, lba, bytes);
    return IOP_STREAM_OK;
}

int IopCdvd::stream_open_file(const std::string& path, u32& out_id) {
    ISOFileEntry e;
    if (!fs_.find(path, e) || e.is_dir) {
        VSR_ERROR(CDVD, "cdvdstm stream open: file not found '%s'", path.c_str());
        return IOP_STREAM_ERR_INVALID;
    }
    return stream_open(e.lba, e.size, out_id);
}

bool IopCdvd::stream_refill(Stream& s, u32 want_bytes) {
    if (!s.open) return false;
    while ((static_cast<u32>(s.ring.size()) - s.ring_head) < want_bytes && s.fetched < s.size) {
        const u32 sec = s.fetched / USER_SECTOR_SIZE;
        const u32 off = s.fetched % USER_SECTOR_SIZE;
        u8 raw[RAW_SECTOR_SIZE];
        if (read_sector(s.start_lba + sec, raw) != RAW_SECTOR_SIZE) return false;
        const u32 avail = USER_SECTOR_SIZE - off;
        const u32 take = std::min(avail, s.size - s.fetched);
        s.ring.insert(s.ring.end(), raw + 24 + off, raw + 24 + off + take);
        s.fetched += take;
    }
    return true;
}

u32 IopCdvd::stream_read(u32 id, u8* dst, u32 max_bytes) {
    Stream* s = find_stream(id);
    if (!s || !dst) return 0;
    if (s->pos >= s->size) return 0; // EOF: never replay consumed data.

    if (!stream_refill(*s, std::min(max_bytes, s->size - s->pos))) return 0;

    const u32 buffered = static_cast<u32>(s->ring.size()) - s->ring_head;
    const u32 take = std::min(buffered, max_bytes);
    if (take == 0) return 0;

    std::memcpy(dst, s->ring.data() + s->ring_head, take);
    s->ring_head += take;
    s->pos       += take;

    // Compact the ring once it has been fully drained.
    if (s->ring_head == s->ring.size()) {
        s->ring.clear();
        s->ring_head = 0;
    }
    return take;
}

int IopCdvd::stream_close(u32 id) {
    for (auto it = streams_.begin(); it != streams_.end(); ++it) {
        if (it->open && it->id == id) {
            streams_.erase(it);
            VSR_INFO(CDVD, "cdvdstm stream close id=%u", id);
            return IOP_STREAM_OK;
        }
    }
    return IOP_STREAM_ERR_INVALID;
}

bool IopCdvd::stream_info(u32 id, IopCdvdStreamInfo& out) const {
    const Stream* s = find_stream(id);
    if (!s) return false;
    out.id        = s->id;
    out.start_lba = s->start_lba;
    out.size      = s->size;
    out.pos       = s->pos;
    out.buffered  = static_cast<u32>(s->ring.size()) - s->ring_head;
    out.open      = true;
    return true;
}

u32 IopCdvd::stream_remaining(u32 id) const {
    const Stream* s = find_stream(id);
    return s ? (s->size - s->pos) : 0;
}

// =============================================================================
//  Raw sector header helpers
// =============================================================================

bool IopCdvd::check_sync(const u8* raw) {
    if (!raw) return false;
    static const u8 sync[12] = {
        0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
        0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00
    };
    return std::memcmp(raw, sync, 12) == 0;
}

u8 IopCdvd::sector_mode(const u8* raw) {
    return raw ? raw[15] : 0;
}

} // namespace vsr
