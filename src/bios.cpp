// =============================================================================
//  VESPERA PS2 模拟器 —— BIOS 加载与快速启动实现
//  文件: src/bios.cpp
// =============================================================================
#include "vsr/bios.h"
#include "vsr/bus.h"
#include "vsr/ee.h"
#include "vsr/iop.h"
#include "vsr/isofs.h"
#include "vsr/platform.h"
#include "vsr/logger.h"
#include <cstring>
#include <algorithm>

namespace vsr {

void BIOSLoader::unload() {
    rom_.clear();
    version_.clear();
    error_.clear();
}

// -----------------------------------------------------------------------------
// load() —— 读文件、校验大小、注册到 Bus、通知两个 CPU
// -----------------------------------------------------------------------------
bool BIOSLoader::load(const std::string& path, Bus* bus, EE* ee, IOP* iop) {
    unload();
    std::FILE* f = fopen_utf8(path, "rb");
    if (!f) {
        error_ = "无法打开 BIOS 文件: " + path;
        VSR_ERROR(BIOS, "%s", error_.c_str());
        return false;
    }
    std::fseek(f, 0, SEEK_END);
    const long sz = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    if (sz != 2 * 1024 * 1024 && sz != 4 * 1024 * 1024) {
        error_ = "BIOS 大小不是 2MB 或 4MB";
        std::fclose(f);
        VSR_ERROR(BIOS, "%s (%ld 字节)", error_.c_str(), sz);
        return false;
    }
    rom_.resize(static_cast<size_t>(sz));
    if (std::fread(rom_.data(), 1, rom_.size(), f) != rom_.size()) {
        error_ = "读取 BIOS 失败";
        std::fclose(f);
        return false;
    }
    std::fclose(f);

    // 简单校验：BIOS 开头应该是一条 MIPS 指令（非全 0 / 非全 FF）
    const u32 first = rd32(rom_.data());
    if (first == 0 || first == 0xFFFFFFFFu) {
        VSR_WARN(BIOS, "BIOS 开头内容可疑 (0x%08X)，仍尝试加载", first);
    }

    bus->set_bios(rom_.data(), static_cast<u32>(rom_.size()));
    ee->load_bios(rom_.data(), static_cast<u32>(rom_.size()));
    detect_version();

    VSR_INFO(BIOS, "BIOS 装载完成: %s 大小=%ld 版本='%s' 首指令=0x%08X",
             path.c_str(), sz, version_.c_str(), first);
    VSR_INFO(BIOS, "启动流程: EE/IOP 复位向量 0xBFC00000 -> KSEG0 0x80000000 -> SYSTEM.CNF -> ELF");
    (void)iop;
    return true;
}

// -----------------------------------------------------------------------------
// 从 BIOS 里找 ROMVER 字符串（例如 "0190AC20000714"）
// -----------------------------------------------------------------------------
void BIOSLoader::detect_version() {
    version_ = "未知";
    const char* romver = "ROMVER";
    const size_t n = rom_.size();
    for (size_t i = 0; i + 6 < n; ++i) {
        if (std::memcmp(rom_.data() + i, romver, 6) == 0) {
            // 往后找可打印字符串
            size_t j = i + 6;
            while (j < n && (rom_[j] == 0 || rom_[j] == ' ')) ++j;
            size_t k = j;
            while (k < n && rom_[k] >= 0x20 && rom_[k] < 0x7F && k - j < 32) ++k;
            if (k > j) { version_ = std::string(reinterpret_cast<const char*>(rom_.data() + j), k - j); return; }
        }
    }
}

// -----------------------------------------------------------------------------
// fast_boot_elf() —— 解析 ISO 的 SYSTEM.CNF，找到 ELF，载入 EE RAM，改写 PC
//   ELF 是标准 MIPS little-endian ELF32，程序头里 type=1 (PT_LOAD) 的段
//   依次拷到 vaddr（映射到 KSEG0：0x80000000 -> 物理 0x00000000）。
// -----------------------------------------------------------------------------
bool BIOSLoader::fast_boot_elf(ISOFileSystem& iso, EE* ee, Bus* bus) {
    std::string elf_path;
    if (!iso.find_boot_elf(elf_path)) {
        VSR_WARN(BIOS, "SYSTEM.CNF 里找不到 BOOT2，交给 BIOS 正常引导");
        return false;
    }
    VSR_INFO(BIOS, "快速启动目标: %s", elf_path.c_str());

    // 读整个 ELF（PS2 游戏 ELF 一般 1~5MB）
    ISOFileEntry e;
    if (!iso.find(elf_path, e) || e.is_dir || e.size == 0 || e.size > 32u * 1024 * 1024) {
        VSR_WARN(BIOS, "找不到 ELF 或大小异常 (%u)", e.size);
        return false;
    }
    std::vector<u8> elf(e.size);
    const u32 got = iso.read_file(elf_path, elf.data(), e.size);
    if (got < sizeof(ELF32Header)) return false;

    // 校验 ELF 魔数
    if (!(elf[0] == 0x7F && elf[1] == 'E' && elf[2] == 'L' && elf[3] == 'F')) {
        VSR_WARN(BIOS, "目标不是 ELF 文件，交给 BIOS 正常引导");
        return false;
    }

    ELF32Header h{};
    std::memcpy(&h, elf.data(), sizeof(ELF32Header));
    VSR_INFO(BIOS, "ELF: entry=0x%08X phoff=%u phnum=%u phentsize=%u ehsize=%u machine=0x%04X",
             h.entry, h.phoff, h.phnum, h.phentsize, h.ehsize, h.machine);

    u32 loaded = 0;
    u32 code_lo = 0xFFFFFFFFu, code_hi = 0;
    for (u32 i = 0; i < h.phnum; ++i) {
        const u32 off = h.phoff + i * h.phentsize;
        if (off + sizeof(ELF32ProgramHeader) > elf.size()) break;
        ELF32ProgramHeader ph{};
        std::memcpy(&ph, elf.data() + off, sizeof(ELF32ProgramHeader));
        if (ph.type != 1) continue;   // PT_LOAD
        if (ph.offset + ph.filesz > elf.size()) continue;

        // vaddr 可能是 0x0010_0000 或 0x8001_0000，统一折到物理地址
        u32 paddr = ph.vaddr & 0x1FFFFFFFu;
        for (u32 k = 0; k < ph.filesz; ++k)
            bus->write8(paddr + k, elf[ph.offset + k]);
        // BSS 段（memsz > filesz）清零
        for (u32 k = ph.filesz; k < ph.memsz; ++k)
            bus->write8(paddr + k, 0);
        code_lo = std::min(code_lo, paddr);
        code_hi = std::max(code_hi, paddr + ph.memsz);
        ++loaded;
        VSR_DEBUG(BIOS, "  LOAD 段 %u: 0x%08X <- 文件 0x%X (%u 字节, BSS %u)",
                  i, paddr, ph.offset, ph.filesz, ph.memsz - ph.filesz);
    }
    if (loaded == 0) return false;
    // 记录已载入代码区间：custom syscall handler 落在此区间外一律 HLE 返回，
    // 避免跳进 fast_boot 跳过的 IRX 模块空 RAM 区（0x8007xxxx）滑行跑飞。
    if (ee) ee->set_loaded_code_range(code_lo, code_hi);
    VSR_INFO(BIOS, "已载入代码物理区间 [0x%08X, 0x%08X)", code_lo, code_hi);

    // 把 EE 的 PC 指到 ELF 入口。
    // 注意：EE::pc_ 是私有的，这里通过 reset() + 写 COP0_EPC + ERET 的组合
    // 不方便直接做，所以暴露一个专用方法 set_entry()（见 emulator.cpp 里的实现）。
    // 为了不侵入 EE 内部，我们采用“写 BIOS 重启向量”的等价做法：
    // 把入口地址写进 EE RAM 的 0x00000000 处的一个跳板，然后让 BIOS 自己跳。
    // —— 但更直接的是调用 ee->jump_to()（我们在 ee.h 里补一个 public 方法）。
    ee->set_entry(h.entry);


    VSR_INFO(BIOS, "快速启动完成: %u 个段载入, 入口 0x%08X", loaded, h.entry);
    return true;
}

} // namespace vsr
