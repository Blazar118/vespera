// =============================================================================
//  VESPERA PS2 模拟器 —— 公共基础层
//  文件: include/vsr/common.h
//
//  这里只放“不依赖任何业务逻辑”的最底层设施：
//    * 定宽整数类型与位操作
//    * 大小端读写（PS2 是小端，但 GS/VU 内部有大量 128bit 打包，需要大量位运算）
//    * 128 位通用寄存器类型（EE 的 GPR / VU 的 VF 都是 128bit）
//    * 轻量计时器（用于 60Hz / 50Hz 帧节拍与 EE:IOP 时钟比）
//
//  【设计原则】
//    1) 整个工程不依赖任何第三方库，Windows API 只出现在 src/gui 目录下。
//    2) 核心仿真层（除 gui 外）保持纯 C++17，可被单元测试直接驱动。
//    3) 所有大块内存（EE 32MB RAM / GS 4MB VRAM / IOP 2MB RAM）都是 struct
//       里的普通数组，整体放在堆上，避免栈溢出。
// =============================================================================
#pragma once

#include <cstdint>
#include <cstddef>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>
#include <memory>
#include <algorithm>
#include <type_traits>

namespace vsr {

// -----------------------------------------------------------------------------
// 基础类型别名
// -----------------------------------------------------------------------------
using u8  = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
using s8  = std::int8_t;
using s16 = std::int16_t;
using s32 = std::int32_t;
using s64 = std::int64_t;
using f32 = float;
using f64 = double;

// -----------------------------------------------------------------------------
// 128 位整数（VU 的整数运算、EE 的 128bit 载入需要）
// GCC / Clang 提供 __int128；MSVC 没有，用结构体替代（仅用于非热点路径）。
// -----------------------------------------------------------------------------
#if defined(__SIZEOF_INT128__)
using u128 = unsigned __int128;
using s128 = __int128;
#define VSR_HAS_INT128 1
#else
struct u128 {
    u64 lo = 0, hi = 0;
    u128() = default;
    u128(u64 v) : lo(v), hi(0) {}
};
struct s128 { s64 lo = 0, hi = 0; };
#define VSR_HAS_INT128 0
#endif

// -----------------------------------------------------------------------------
// 128 位通用寄存器：EE 的 GPR 与 VU 的 VF 都是这种布局。
//   * lo  / hi   : 低 64 位 / 高 64 位
//   * v[0..3]    : 四个 32 位槽（VU 里是 x / y / z / w）
//   * w[0..7]    : 八个 16 位半字
//   * b[0..15]   : 十六个字节
//   * f[0..3]    : 四个单精度浮点（VU 的浮点视角）
// 强制 16 字节对齐，方便将来换 SSE/AVX 做 SIMD 加速而不改布局。
// -----------------------------------------------------------------------------
union alignas(16) Reg128 {
    struct { u64 lo, hi; };
    u32 v[4];
    u16 w[8];
    u8  b[16];
    f32 f[4];
    s32 sv[4];
    s16 sw[8];
    s8  sb[16];

    Reg128() = default;
    Reg128(u64 l, u64 h) : lo(l), hi(h) {}
    explicit Reg128(u32 x) : lo(x), hi(0) {}

    // 以 32 位槽读写
    u32 getv(int i) const { return v[i & 3]; }
    void setv(int i, u32 x) { v[i & 3] = x; }

    // 以浮点槽读写
    f32 getf(int i) const { return f[i & 3]; }
    void setf(int i, f32 x) { f[i & 3] = x; }
};

static_assert(sizeof(Reg128) == 16, "Reg128 必须是 16 字节（PS2 的 128bit 寄存器宽度）");

// -----------------------------------------------------------------------------
// 位操作工具
// -----------------------------------------------------------------------------
constexpr u32 bit(u32 n) { return 1u << n; }
constexpr bool testbit(u32 v, u32 n) { return ((v >> n) & 1u) != 0; }

// 提取 [hi:lo] 位段
constexpr u32 bits(u32 v, int lo, int hi) {
    const u32 mask = (hi - lo >= 31) ? 0xFFFFFFFFu : ((1u << (hi - lo + 1)) - 1u);
    return (v >> lo) & mask;
}

// 符号扩展：把 width 位的数扩展成 32 位有符号
inline s32 sext32(u32 v, int width) {
    const u32 sign = 1u << (width - 1);
    return static_cast<s32>((v ^ sign) - sign);
}
inline s64 sext64(u64 v, int width) {
    const u64 sign = 1ull << (width - 1);
    return static_cast<s64>((v ^ sign) - sign);
}

// 旋转
inline u32 rotl32(u32 v, int n) { n &= 31; return n ? (v << n) | (v >> (32 - n)) : v; }
inline u32 rotr32(u32 v, int n) { n &= 31; return n ? (v >> n) | (v << (32 - n)) : v; }
inline u64 rotl64(u64 v, int n) { n &= 63; return n ? (v << n) | (v >> (64 - n)) : v; }
inline u64 rotr64(u64 v, int n) { n &= 63; return n ? (v >> n) | (v << (64 - n)) : v; }

// 前导零 / 尾随零（MIPS 没有这两条指令，但 VU 归一化需要）
inline u32 clz32(u32 v) { if (!v) return 32; u32 n = 0; while (!(v & 0x80000000u)) { v <<= 1; ++n; } return n; }
inline u32 ctz32(u32 v) { if (!v) return 32; u32 n = 0; while (!(v & 1u)) { v >>= 1; ++n; } return n; }

// -----------------------------------------------------------------------------
// 小端读写（PS2 全平台小端；x86 上直接 memcpy 即可，但显式写出来更清晰）
// 使用 std::memcpy 而不是指针强转，避免严格别名（strict aliasing）优化陷阱。
// -----------------------------------------------------------------------------
inline u16 rd16(const void* p) { u16 v; std::memcpy(&v, p, 2); return v; }
inline u32 rd32(const void* p) { u32 v; std::memcpy(&v, p, 4); return v; }
inline u64 rd64(const void* p) { u64 v; std::memcpy(&v, p, 8); return v; }
inline void wr16(void* p, u16 v) { std::memcpy(p, &v, 2); }
inline void wr32(void* p, u32 v) { std::memcpy(p, &v, 4); }
inline void wr64(void* p, u64 v) { std::memcpy(p, &v, 8); }

// 大小端转换
inline u16 bswap16(u16 v) { return static_cast<u16>((v >> 8) | (v << 8)); }
inline u32 bswap32(u32 v) {
    return ((v & 0xFF000000u) >> 24) | ((v & 0x00FF0000u) >> 8) |
           ((v & 0x0000FF00u) << 8)  | ((v & 0x000000FFu) << 24);
}
inline u64 bswap64(u64 v) {
    return (static_cast<u64>(bswap32(static_cast<u32>(v))) << 32) |
            static_cast<u64>(bswap32(static_cast<u32>(v >> 32)));
}

// -----------------------------------------------------------------------------
// 地址工具：PS2 的物理地址通常在 0x00000000 ~ 0x1FFFFFFF（512MB 空间）。
// 我们统一把“虚拟地址”归一化到物理地址再做查表。
// -----------------------------------------------------------------------------
inline u32 phys_addr(u32 vaddr) {
    // EE 的 KSEG0 = 0x8000_0000，KSEG1 = 0xA000_0000，KUSEG = 0x0~0x1FFF_FFFF
    // 物理地址映射规则：取低 29 位（512MB）。
    if (vaddr >= 0x20000000u) {
        if (vaddr >= 0x80000000u) return vaddr & 0x1FFFFFFFu;  // KSEG0 / KSEG1
        return vaddr & 0x1FFFFFFFu;
    }
    return vaddr;
}

// -----------------------------------------------------------------------------
// 固定步长计时器
//   PS2 的主时钟：
//     EE 核心    294.912 MHz
//     EE 倍频    294.912 MHz
//     GS         147.456 MHz
//     IOP        36.864 MHz  (EE 频率 / 8)
//     SPU2       36.864 MHz
//   一帧 NTSC = 1/59.94s ≈ 4921875 个 EE 周期
// -----------------------------------------------------------------------------
struct CycleTimer {
    u64 cycles = 0;     // 累计周期
    void reset() { cycles = 0; }
    void add(u64 n) { cycles += n; }
};

// EE 主频
constexpr u64 EE_CLOCK       = 294912000ull;   // 294.912 MHz
constexpr u64 GS_CLOCK       = 147456000ull;   // 147.456 MHz
constexpr u64 IOP_CLOCK      = 36864000ull;    // 36.864 MHz
constexpr u64 SPU2_CLOCK     = 36864000ull;    // 36.864 MHz
// NTSC 一帧的 EE 周期数
constexpr u64 EE_CYCLES_PER_FRAME_NTSC = EE_CLOCK / 60;   // 4,915,200
// PAL 一帧
constexpr u64 EE_CYCLES_PER_FRAME_PAL  = EE_CLOCK / 50;   // 5,898,240

// -----------------------------------------------------------------------------
// 日志级别（由 logger.h 使用，这里先声明，避免循环包含）
// -----------------------------------------------------------------------------
enum class LogLevel : int {
    Trace = 0,
    Debug = 1,
    Info  = 2,
    Warn  = 3,
    Error = 4,
    Fatal = 5,
    Off   = 6,
};

} // namespace vsr
