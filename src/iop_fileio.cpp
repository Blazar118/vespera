// =============================================================================
//  VESPERA PS2 emulator — generic IOMAN/FILEIO IOP file service (backup path)
//  File: src/iop_fileio.cpp
//
//  See include/vsr/iop_fileio.h for the layer contract. Bytes come from the
//  read-only ISOFileSystem library; this file does not touch SIF packets.
// =============================================================================
#include "vsr/iop_fileio.h"
#include "vsr/logger.h"
#include <cstring>
#include <algorithm>

namespace vsr {

std::string FileIoServer::normalize_path(const std::string& ps2_path) {
    std::string s = ps2_path;

    const size_t colon = s.find(':');
    const size_t first_sep = s.find_first_of("/\\");
    if (colon != std::string::npos && (first_sep == std::string::npos || colon < first_sep))
        s.erase(0, colon + 1);

    for (char& c : s) {
        if (c == '\\') c = '/';
        else if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
    }

    const size_t semi = s.find(';');
    if (semi != std::string::npos) s.erase(semi);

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

FileIoServer::FileIoServer(ISOFileSystem& iso) : iso_(iso) {}
FileIoServer::~FileIoServer() = default;

FileIoServer::Handle* FileIoServer::handle_for(s32 fd, s32& status) {
    if (fd < 0 || static_cast<u32>(fd) >= kMaxHandles) {
        status = FILEIO_EBADFD;
        return nullptr;
    }
    Handle& h = handles_[static_cast<u32>(fd)];
    if (!h.in_use) {
        status = FILEIO_EBADFD;
        return nullptr;
    }
    status = FILEIO_OK;
    return &h;
}

s32 FileIoServer::read_from_entry(const ISOFileEntry& e, u32 offset, u8* dst, u32 size) {
    if (offset >= e.size) return 0;
    const u32 remaining = e.size - offset;
    const u32 want = std::min(size, remaining);
    if (want == 0) return 0;

    const u32 start_sec = offset / 2048u;
    const u32 end_sec   = (offset + want - 1) / 2048u;
    const u32 sectors   = end_sec - start_sec + 1;

    std::vector<u8> tmp(static_cast<size_t>(sectors) * 2048u, 0);
    iso_.read_sectors(e.lba + start_sec, sectors, tmp.data());
    const u32 local_off = offset % 2048u;
    std::memcpy(dst, tmp.data() + local_off, want);
    return static_cast<s32>(want);
}

s32 FileIoServer::open(const std::string& path, u32 flags, u32 /*mode*/) {
    if (flags & (FIO_O_CREAT | FIO_O_TRUNC)) {
        VSR_LOG(IOP, Warn, "[FILEIO] open rejected: ISO is read-only (%s)", path.c_str());
        return FILEIO_EPERM;
    }
    const std::string key = normalize_path(path);
    ISOFileEntry e;
    if (!iso_.find(key, e)) {
        VSR_LOG(IOP, Warn, "[FILEIO] open miss: %s", path.c_str());
        return FILEIO_ENOENT;
    }
    if (e.is_dir) {
        VSR_LOG(IOP, Warn, "[FILEIO] open on directory: %s", path.c_str());
        return FILEIO_EINVAL;
    }
    for (u32 i = 0; i < kMaxHandles; ++i) {
        if (!handles_[i].in_use) {
            Handle& h = handles_[i];
            h.in_use  = true;
            h.is_dir  = false;
            h.entry   = e;
            h.offset  = 0;
            ++open_count_;
            VSR_LOG(IOP, Info, "[FILEIO] open fd=%u path=%s size=%u", i, path.c_str(), e.size);
            return static_cast<s32>(i);
        }
    }
    return FILEIO_EIO;
}

s32 FileIoServer::dopen(const std::string& path, u32 /*flags*/) {
    const std::string key = normalize_path(path);
    ISOFileEntry e;
    if (!iso_.find(key, e)) return FILEIO_ENOENT;
    if (!e.is_dir) return FILEIO_EINVAL;
    for (u32 i = 0; i < kMaxHandles; ++i) {
        if (!handles_[i].in_use) {
            Handle& h = handles_[i];
            h.in_use   = true;
            h.is_dir   = true;
            h.entry    = e;
            h.offset   = 0;
            h.dir_index = 0;
            VSR_LOG(IOP, Info, "[FILEIO] dopen fd=%u path=%s", i, path.c_str());
            return static_cast<s32>(i);
        }
    }
    return FILEIO_EIO;
}

s32 FileIoServer::close(s32 fd) {
    s32 status;
    Handle* h = handle_for(fd, status);
    if (!h) return status;
    h->in_use = false;
    ++close_count_;
    VSR_LOG(IOP, Info, "[FILEIO] close fd=%u", fd);
    return FILEIO_OK;
}

s32 FileIoServer::read(s32 fd, u8* dst, u32 size) {
    s32 status;
    Handle* h = handle_for(fd, status);
    if (!h) return status;
    if (h->is_dir) return FILEIO_EINVAL;
    if (!dst || size == 0) return FILEIO_EINVAL;

    const s32 got = read_from_entry(h->entry, h->offset, dst, size);
    if (got > 0) h->offset += static_cast<u32>(got);
    ++read_count_;
    VSR_LOG(IOP, Info, "[FILEIO] read fd=%u bytes=%d off=%u", fd, got, h->offset);
    return got;
}

s32 FileIoServer::write(s32 /*fd*/, const u8* /*src*/, u32 /*size*/) {
    return FILEIO_EPERM;
}

s32 FileIoServer::lseek(s32 fd, s32 offset, u32 whence) {
    s32 status;
    Handle* h = handle_for(fd, status);
    if (!h) return status;

    u32 target = 0;
    if (whence == 0) {
        target = static_cast<u32>(std::max<s32>(offset, 0));
    } else if (whence == 1) {
        target = static_cast<u32>(std::max<s32>(static_cast<s32>(h->offset) + offset, 0));
    } else if (whence == 2) {
        target = static_cast<u32>(std::max<s32>(static_cast<s32>(h->entry.size) + offset, 0));
    } else {
        return FILEIO_EINVAL;
    }
    if (target > h->entry.size) target = h->entry.size;
    h->offset = target;
    VSR_LOG(IOP, Info, "[FILEIO] lseek fd=%u off=%u", fd, target);
    return FILEIO_OK;
}

s32 FileIoServer::ioctl(s32 fd, u32 cmd, void* /*arg*/) {
    s32 status;
    Handle* h = handle_for(fd, status);
    if (!h) return status;
    VSR_LOG(IOP, Warn, "[FILEIO] ioctl fd=%u cmd=0x%X (unimplemented)", fd, cmd);
    return FILEIO_EINVAL;
}

s32 FileIoServer::readdir(s32 fd, FileIoDirEntry& out) {
    s32 status;
    Handle* h = handle_for(fd, status);
    if (!h) return status;
    if (!h->is_dir) return FILEIO_EINVAL;

    const std::string prefix = h->entry.full_path + "/";
    const auto& entries = iso_.root();
    u32 matched = 0;
    for (const ISOFileEntry& e : entries) {
        if (e.full_path.size() <= prefix.size()) continue;
        if (e.full_path.compare(0, prefix.size(), prefix) != 0) continue;
        if (matched == h->dir_index) {
            out.name  = e.name;
            out.size  = e.size;
            out.is_dir = e.is_dir;
            ++h->dir_index;
            return 0;
        }
        ++matched;
    }
    return 1; // EOF
}

s32 FileIoServer::dread(s32 fd, FileIoDirEntry& out) {
    return readdir(fd, out);
}

} // namespace vsr
