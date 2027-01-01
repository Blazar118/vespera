// =============================================================================
//  VESPERA PS2 模拟器 —— 内存总线 (Bus)
//  文件: include/vsr/bus.h
//
//  【角色】所有 CPU/DMA 的内存访问都必须经过这里。
//  这是整个模拟器唯一的内存出口，好处是：
//    * 可以集中实现地址译码，避免每个模块各写一遍
//    * 可以集中实现 TLB / 地址错误 / 只读保护
//    * 可以集中做“访问日志”，排查死循环与野指针
//
//  【性能考量】PS2 的 EE 是 294MHz，模拟器不可能真的跑到那个频率。
//  所以 Bus 的读写在 release 下走内联快路径（EE RAM 直接查指针），
//  慢路径（MMIO）走虚函数分派。
// =============================================================================
#pragma once

#include "vsr/common.h"
#include "vsr/memmap.h"

namespace vsr {

class EE;
class IOP;
class GS;
class SPU2;
class CDVD;
class Pad;
class MemoryCard;
class VU;
class DMAC;
class Sif;

// -----------------------------------------------------------------------------
// MMIO 设备接口：任何需要暴露寄存器空间的设备都实现它。
// 返回 true 表示“已处理”，false 交还给默认处理（返回 0 / 忽略写）。
// -----------------------------------------------------------------------------
class MMIODevice {
public:
    virtual ~MMIODevice() = default;
    virtual bool mmio_read32(u32 offset, u32& out) { (void)offset; (void)out; return false; }
    virtual bool mmio_write32(u32 offset, u32 val) { (void)offset; (void)val; return false; }
    virtual bool mmio_read16(u32 offset, u16& out)   { (void)offset; (void)out; return false; }
    virtual bool mmio_write16(u32 offset, u16 val)   { (void)offset; (void)val; return false; }
    virtual bool mmio_read8(u32 offset, u8& out)     { (void)offset; (void)out; return false; }
    virtual bool mmio_write8(u32 offset, u8 val)     { (void)offset; (void)val; return false; }
    virtual const char* mmio_name() const = 0;
};

// -----------------------------------------------------------------------------
// 访问类型（用于总线上的异常与日志）
// -----------------------------------------------------------------------------
enum class AccessType : u8 { Read = 0, Write = 1, Exec = 2 };

// -----------------------------------------------------------------------------
// Bus —— 总线的“调度中心”
//  它不自己存数据（RAM 由各 CPU 模块持有），只负责按地址把请求转发过去。
//  why：EE 和 IOP 共享物理内存视图但映射不同，把 RAM 指针注册进来最灵活。
// -----------------------------------------------------------------------------
class Bus {
public:
    Bus();
    ~Bus();

    // ---- 注册设备 ----
    void attach_ee(EE* ee)           { ee_ = ee; }
    void attach_iop(IOP* iop)        { iop_ = iop; }
    void attach_gs(GS* gs)           { gs_ = gs; }
    void attach_spu2(SPU2* spu2)     { spu2_ = spu2; }
    void attach_cdvd(CDVD* cdvd)     { cdvd_ = cdvd; }
    void attach_pad(Pad* pad)        { pad_ = pad; }
    void attach_mc(MemoryCard* mc)   { mc_ = mc; }
    void attach_vu0(VU* v)           { vu0_ = v; }
    void attach_vu1(VU* v)           { vu1_ = v; }
    void attach_dmac(DMAC* d)        { dmac_ = d; }
    void attach_sif(Sif* s)          { sif_ = s; }
    Sif* sif()                       { return sif_; }

    // ---- 物理内存指针（由各模块在 reset 时提供） ----
    void set_ee_ram(u8* p, u32 size)   { ee_ram_ = p; ee_ram_size_ = size; }
    void set_iop_ram(u8* p, u32 size)  { iop_ram_ = p; iop_ram_size_ = size; }
    void set_bios(const u8* p, u32 size) { bios_ = p; bios_size_ = size; }

    // ---- EE ScratchPad（16KB 独立 SRAM，虚拟 0x70000000 经 SPR TLB 映射） ----
    u8*  scratchpad() { return scratch_; }
    static constexpr u32 SCRATCH_SIZE = 16u * 1024;
    // scratchpad 的物理哨兵地址（主 RAM 32MB 之后，绝不与真实物理地址冲突）
    static constexpr u32 SCRATCH_PHYS_BASE = 0x02000000u;

    // ---- 通用宽度访问（EE 侧使用，地址为虚拟地址） ----
    u8  read8 (u32 vaddr);
    u16 read16(u32 vaddr);
    u32 read32(u32 vaddr);
    u64 read64(u32 vaddr);
    void write8 (u32 vaddr, u8  v);
    void write16(u32 vaddr, u16 v);
    void write32(u32 vaddr, u32 v);
    void write64(u32 vaddr, u64 v);

    // 128 位访问（EE 的 LQ/SQ，地址必须 16 字节对齐）
    Reg128 read128(u32 vaddr);
    void   write128(u32 vaddr, const Reg128& v);

    // ---- IOP 侧访问（IOP 有自己的一套地址映射，0x1F80_xxxx 才是外设） ----
    u8  iop_read8 (u32 paddr);
    u16 iop_read16(u32 paddr);
    u32 iop_read32(u32 paddr);
    void iop_write8 (u32 paddr, u8 v);
    void iop_write16(u32 paddr, u16 v);
    void iop_write32(u32 paddr, u32 v);

    // ---- 错误统计（用于诊断） ----
    u64 unmapped_reads  = 0;
    u64 unmapped_writes = 0;
    u32 last_bad_addr   = 0;

    // 是否开启了指令追踪（GUI 里可以开，会非常慢）
    bool trace_mem = false;

    // ---- 热路径快速断言 ----
    bool in_ee_ram(u32 paddr) const { return paddr < ee_ram_size_; }

private:
    // MMIO 分发
    bool mmio_read (u32 paddr, AccessType t, int width, u64& out);
    bool mmio_write(u32 paddr, AccessType t, int width, u64  val);

    EE*         ee_   = nullptr;
    IOP*        iop_  = nullptr;
    GS*         gs_   = nullptr;
    SPU2*       spu2_ = nullptr;
    CDVD*       cdvd_ = nullptr;
    Pad*        pad_  = nullptr;
    MemoryCard* mc_   = nullptr;
    VU*         vu0_  = nullptr;
    VU*         vu1_  = nullptr;
    DMAC*       dmac_ = nullptr;
    Sif*        sif_   = nullptr;

    u8*  ee_ram_       = nullptr;
    u32  ee_ram_size_  = 0;
    u8*  iop_ram_      = nullptr;
    u32  iop_ram_size_ = 0;

    // ---- IOP (R3000A) cache ----
    // CCR at 0xFFFE0130 (phys 0x1FFE0130). When bit 2 (isolate cache) is set the
    // CPU routes accesses to 0x0-0xFFF into this 4KB scratchpad instead of RAM.
    // The BIOS uses isolated stores to flush the cache; without it every cache
    // line write lands in main RAM and wipes the freshly loaded kernel image.
    u32  iop_ccr_ = 0;
    u8   iop_cache_[0x1000] = {};
    const u8* bios_    = nullptr;
    u32  bios_size_    = 0;
    u8   scratch_[SCRATCH_SIZE] = {};
};

} // namespace vsr
