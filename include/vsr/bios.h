// =============================================================================
//  VESPERA PS2 模拟器 —— BIOS 加载器与启动流程
//  文件: include/vsr/bios.h
//
//  PS2 上电后的真实流程：
//    1) EE 与 IOP 同时从 0xBFC00000 (KSEG1 BIOS) 取第一条指令
//    2) EE 初始化 COP0/TLB，然后跳到 KSEG0 的 0x80000000 继续执行
//    3) EE 通过 SIF 给 IOP 发 "boot IOP" 命令，IOP 加载自己的 IOPBTCONF
//    4) EE 读 OSD / 检测光盘，解析 SYSTEM.CNF，加载 ELF 到 RAM 并跳转
//
//  本加载器负责：
//    * 把 BIOS 文件（2MB / 4MB）读进内存，交给 Bus 做只读映射
//    * 校验开头魔数（PS2 BIOS 开头是 MIPS 跳转指令 0x3C1A... 之类）
//    * 可选 fast_boot：跳过 BIOS logo，直接把 ELF 入口写进 EE 的 EPC，
//      让 CPU 从游戏入口开始（很多自制程序/测试镜像需要这个）
// =============================================================================
#pragma once

#include "vsr/common.h"
#include <string>
#include <vector>

namespace vsr {

class Bus;
class EE;
class IOP;
class ISOFileSystem;

class BIOSLoader {
public:
    bool load(const std::string& path, Bus* bus, EE* ee, IOP* iop);
    void unload();

    const u8* data() const { return rom_.data(); }
    u32  size() const { return static_cast<u32>(rom_.size()); }
    bool loaded() const { return !rom_.empty(); }
    const std::string& version() const { return version_; }
    const std::string& error() const { return error_; }

    // 从 BIOS 里提取版本字符串（"ROMVER" 之类），给 GUI 显示
    void detect_version();

    // 快速启动：把 ISO 里的 ELF 载入 EE RAM 并把 PC 指过去
    //  返回 true 表示成功接管（此时不需要 BIOS 自己走完引导）
    bool fast_boot_elf(ISOFileSystem& iso, EE* ee, Bus* bus);

private:
    std::vector<u8> rom_;
    std::string version_;
    std::string error_;
};

// ELF32 头（MIPS little-endian），只解析我们需要的字段
struct ELF32Header {
    u8  ident[16];
    u16 type, machine;
    u32 version, entry, phoff, shoff, flags;
    u16 ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
};

struct ELF32ProgramHeader {
    u32 type, offset, vaddr, paddr, filesz, memsz, flags, align;
};

} // namespace vsr
