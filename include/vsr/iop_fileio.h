// =============================================================================
//  VESPERA PS2 emulator — generic IOMAN/FILEIO IOP file service (backup path)
//  File: include/vsr/iop_fileio.h
//
//  This is the plain IOMAN/FILEIO semantic layer. On RenderWare titles the
//  game normally talks to the rtfs service (see iop_rtfs.h); this implementation
//  stays as a fallback for any plain fileio RPC that reaches the IOP.
//
//  Read-only against the ISO: write/truncate/create paths are rejected with
//  EPERM. SIF packet marshalling belongs to the SIF wrapper, not this layer.
// =============================================================================
#pragma once

#include "vsr/common.h"
#include "vsr/isofs.h"
#include <string>

namespace vsr {

// FILEIO status codes (subset of the PS2 iomanX error set).
enum FileIoError : s32 {
    FILEIO_OK      =  0,
    FILEIO_EIO     = -5,
    FILEIO_ENOENT  = -2,
    FILEIO_EBADFD  = -9,
    FILEIO_EINVAL  = -22,
    FILEIO_EPERM   = -13,
};

// open() flag bits, kept compatible with the PS2 kernel open flags.
enum FileOpenFlags : u32 {
    FIO_O_RDONLY  = 0x0000,
    FIO_O_WRONLY  = 0x0001,
    FIO_O_RDWR    = 0x0002,
    FIO_O_MODEMASK= 0x0003,
    FIO_O_CREAT   = 0x0100,
    FIO_O_TRUNC   = 0x0200,
};

struct FileIoDirEntry {
    std::string name;
    u32  size   = 0;
    bool is_dir = false;
};

class FileIoServer {
public:
    explicit FileIoServer(ISOFileSystem& iso);
    ~FileIoServer();

    // Regular file open. Returns fd >= 0, or a negative FileIoError.
    s32 open(const std::string& path, u32 flags, u32 mode = 0);
    // Directory open for readdir / dread enumeration.
    s32 dopen(const std::string& path, u32 flags = 0);
    s32 close(s32 fd);

    s32 read(s32 fd, u8* dst, u32 size);
    // Read-only FS: always FILEIO_EPERM.
    s32 write(s32 fd, const u8* src, u32 size);
    s32 lseek(s32 fd, s32 offset, u32 whence);
    s32 ioctl(s32 fd, u32 cmd, void* arg);

    // Enumerate one directory entry. 0 = entry returned, 1 = EOF, <0 = error.
    s32 readdir(s32 fd, FileIoDirEntry& out);
    // iomanX naming alias of readdir.
    s32 dread(s32 fd, FileIoDirEntry& out);

    // Evidence counters (one unit = one successful call).
    u32 open_count()  const { return open_count_;  }
    u32 read_count()  const { return read_count_;  }
    u32 close_count() const { return close_count_; }

    static std::string normalize_path(const std::string& ps2_path);

private:
    static constexpr u32 kMaxHandles = 16;

    struct Handle {
        bool         in_use = false;
        bool         is_dir = false;
        ISOFileEntry entry;
        u32          offset   = 0;
        u32          dir_index = 0;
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
