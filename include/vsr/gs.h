// =============================================================================
//  VESPERA PS2 模拟器 —— 图形合成器 GS (Graphics Synthesizer)
//  文件: include/vsr/gs.h
//
//  ┌────────────────────────────────────────────────────────────────────────┐
//  │  GS 规格                                                               │
//  ├────────────────────────────────────────────────────────────────────────┤
//  │  主频      : 147.456 MHz（EE 的一半）                                  │
//  │  本地显存  : 4 MB (= 2,097,152 × 16bit? 实际按 32bit 字寻址 = 1M 字)  │
//  │  显存组织  : 2048 × 2048 像素 × 32bit（PSMCT32）                        │
//  │  帧缓存    : 由 DISPFB1/DISPFB2 指定基址/宽度/像素格式                  │
//  │  显示输出  : DISPLAY1/DISPLAY2 指定扫描范围，PCRT 合并两路输出          │
//  │  绘图命令  : 通过 GIF（DMA 通道 2）以 GIFtag + A+D 寄存器写入           │
//  │  图元      : 点 / 线 / 三角形 / 精灵(Sprite)，支持 Gouraud / 纹理       │
//  │  像素格式  : PSMCT32/24/16/16S/8/4 / PSMZ32/24/16 等                   │
//  │  测试      : Alpha / Depth(Z) / Scissor / Dither / 颜色钳制             │
//  └────────────────────────────────────────────────────────────────────────┘
//
//  【渲染管线（本工程实现一个软件光栅器）】
//    GIF 解析 -> 顶点装配(PRIM) -> 变换(VU 已做) -> 设置(context/纹理)
//             -> 裁剪(Scissor) -> 光栅化(扫描线/重心坐标)
//             -> 纹理采样 -> Alpha 混合 -> Z 测试 -> 写帧缓存
//    最后 CRT 时序在每帧结束时把 DISPFB 指向的矩形转换成 RGBA8 交给 GUI。
//
//  【CRT 输出时序】
//    NTSC: 60Hz, 每帧 525 行（含消隐）；PAL: 50Hz, 每帧 625 行。
//    我们用 GS_CLOCK 累计周期，达到行/帧阈值时置 VBLANK 并触发 INT_GS。
// =============================================================================
#pragma once

#include "vsr/common.h"
#include "vsr/memmap.h"
#include <vector>
#include <string>

namespace vsr {

class EE;

// -----------------------------------------------------------------------------
// 像素存储格式 (PSM)
// -----------------------------------------------------------------------------
enum PSM : u32 {
    PSMCT32  = 0x00,   // 32bit RGBA
    PSMCT24  = 0x01,   // 24bit RGB
    PSMCT16  = 0x02,   // 16bit RGBA5551
    PSMCT16S = 0x0A,
    PSMCT8   = 0x13,   // 8bit 索引（CLUT）
    PSMCT4   = 0x14,
    PSMZ32   = 0x30,
    PSMZ24   = 0x31,
    PSMZ16   = 0x32,
    PSMZ16S  = 0x3A,
};

// -----------------------------------------------------------------------------
// 图元类型（PRIM 寄存器）
// -----------------------------------------------------------------------------
enum GSPrimitive : u32 {
    PRIM_POINT = 0, PRIM_LINE = 1, PRIM_LINESTRIP = 2,
    PRIM_TRI = 3, PRIM_TRISTRIP = 4, PRIM_TRIFAN = 5,
    PRIM_SPRITE = 6, PRIM_INVALID = 7,
};

// -----------------------------------------------------------------------------
// GIFtag —— GIF 数据流的包头（128bit）
//   NLOOP(15) EOP(1) PRE(1) PRIM(11) FLG(2) NREG(4) REGS(64)
//   FLG: 0=PACKED, 1=REGLIST, 2=IMAGE, 3=IMAGE(禁用)
// -----------------------------------------------------------------------------
struct GIFtag {
    u32 nloop = 0;
    bool eop = false;
    bool pre = false;
    u32 prim = 0;
    u32 flg = 0;
    u32 nreg = 0;
    u32 regs[16] = {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0};
};

// -----------------------------------------------------------------------------
// GIF 寄存器枚举（A+D 里的 reg 编号）
// -----------------------------------------------------------------------------
enum GIFReg : u32 {
    GIF_PRIM    = 0x00, GIF_RGBAQ = 0x01, GIF_ST    = 0x02, GIF_UV = 0x03,
    GIF_XYZF2   = 0x04, GIF_XYZ2  = 0x05, GIF_TEX0_1= 0x06, GIF_TEX0_2 = 0x07,
    GIF_CLAMP_1 = 0x08, GIF_CLAMP_2= 0x09, GIF_FOG  = 0x0A,
    GIF_XYZF3   = 0x0C, GIF_XYZ3  = 0x0D, GIF_AD    = 0x0E, GIF_NOP = 0x0F,
    GIF_TEX1_1  = 0x14, GIF_TEX1_2 = 0x15, GIF_TEX2_1 = 0x16, GIF_TEX2_2 = 0x17,
    GIF_XYOFFSET_1 = 0x18, GIF_XYOFFSET_2 = 0x19,
    GIF_PRMODECONT = 0x1A, GIF_PRMODE = 0x1B, GIF_TEXCLUT = 0x1C,
    GIF_SCANMSK = 0x22, GIF_MIPTBP1_1 = 0x34, GIF_MIPTBP1_2 = 0x35,
    GIF_MIPTBP2_1 = 0x36, GIF_MIPTBP2_2 = 0x37,
    GIF_TEXA = 0x3B, GIF_FOGCOL = 0x3D, GIF_TEXFLUSH = 0x3F,
    GIF_SCISSOR_1 = 0x40, GIF_SCISSOR_2 = 0x41, GIF_ALPHA_1 = 0x42, GIF_ALPHA_2 = 0x43,
    GIF_DIMX = 0x44, GIF_DTHE = 0x45, GIF_COLCLAMP = 0x46,
    GIF_TEST_1 = 0x47, GIF_TEST_2 = 0x48, GIF_PABE = 0x49,
    GIF_FBA_1 = 0x4A, GIF_FBA_2 = 0x4B,
    GIF_FRAME_1 = 0x4C, GIF_FRAME_2 = 0x4D, GIF_ZBUF_1 = 0x4E, GIF_ZBUF_2 = 0x4F,
    GIF_BITBLTBUF = 0x50, GIF_TRXPOS = 0x51, GIF_TRXREG = 0x52, GIF_TRXDIR = 0x53,
    GIF_HWREG = 0x54, GIF_SIGNAL = 0x60, GIF_FINISH = 0x61, GIF_LABEL = 0x62,
};

// -----------------------------------------------------------------------------
// GS 内部渲染上下文（由 PRIM/FRAME/TEX0/ALPHA/TEST 等寄存器组装）
// -----------------------------------------------------------------------------
struct GSContext {
    u32 frame_fbp = 0, frame_fbw = 0, frame_psm = 0, frame_fbmsk = 0;
    u32 zbuf_zbp = 0, zbuf_psm = 0, zbuf_zmsk = 0;
    u32 tex0_tbp0 = 0, tex0_tbw = 0, tex0_psm = 0, tex0_tw = 0, tex0_th = 0;
    u32 tex0_tcc = 0, tex0_tfx = 0, tex0_cbp = 0, tex0_cpsm = 0, tex0_csm = 0, tex0_csa = 0, tex0_cld = 0;
    u32 clamp_wms = 0, clamp_wmt = 0, clamp_minu = 0, clamp_maxu = 0, clamp_minv = 0, clamp_maxv = 0;
    u32 alpha_a = 0, alpha_b = 0, alpha_c = 0, alpha_d = 0, alpha_fix = 0;
    u32 test_ate = 0, test_atst = 0, test_aref = 0, test_afail = 0,
        test_date = 0, test_datmd = 0, test_zte = 0, test_ztst = 0;
    u32 scissor_scax0 = 0, scissor_scax1 = 0, scissor_scay0 = 0, scissor_scay1 = 0;
    u32 xyoffset_ofx = 0, xyoffset_ofy = 0;
    u32 prim_pri = 0, prim_iip = 0, prim_tme = 0, prim_fge = 0,
        prim_abe = 0, prim_aa1 = 0, prim_fst = 0, prim_ctxt = 0, prim_fix = 0;
    u32 rgbaq_r = 0, rgbaq_g = 0, rgbaq_b = 0, rgbaq_a = 0, rgbaq_q = 0;
    f32  st_s = 0, st_t = 0, st_q = 1.0f;
    u32  uv_u = 0, uv_v = 0;
    u32  dthe = 0, colclamp = 1, pabe = 0, fba = 0, prmodecont = 1;
    u32  tex1_lcm = 0, tex1_mxl = 0, tex1_mmag = 0, tex1_mmin = 0, tex1_mtba = 0,
         tex1_l = 0, tex1_k = 0;
    u32  fog = 0, fogcol_r = 0, fogcol_g = 0, fogcol_b = 0;
    u32  texa_ta0 = 0, texa_ta1 = 0, texa_aem = 0;
    u32  bitbltbuf_sbp = 0, bitbltbuf_sbw = 0, bitbltbuf_spsm = 0,
         bitbltbuf_dbp = 0, bitbltbuf_dbw = 0, bitbltbuf_dpsm = 0;
    u32  trxpos_ssax = 0, trxpos_ssay = 0, trxpos_dsax = 0, trxpos_dsay = 0, trxpos_dir = 0;
    u32  trxreg_rrw = 0, trxreg_rrh = 0;
    u32  trxdir_xdir = 0;
};

// -----------------------------------------------------------------------------
// 顶点（VU1 通过 GIF 送过来）
// -----------------------------------------------------------------------------
struct GSVertex {
    f32 x = 0, y = 0, z = 0;      // 屏幕坐标（已由 VU 变换）
    u32 rgba[4] = {255,255,255,128};  // R,G,B,A
    f32 s = 0, t = 0, q = 1.0f;    // 纹理坐标（透视/正交）
    u32 fog = 0;
};

// -----------------------------------------------------------------------------
// Probe-only cumulative counters. Read by tools/vsr_probe_gs.cpp; these do not
// affect any rendering path. Per-frame deltas are computed by the probe.
// -----------------------------------------------------------------------------
struct GsProbeStats {
    u64 gif_packets  = 0;   // GIFtag parsed (one per GIF packet on the GIF channel)
    u64 gif_qwords   = 0;   // 16-byte words fed through the GIF channel
    u64 prim_reg     = 0;   // GIF_PRIM register writes
    u64 nop_reg      = 0;   // GIF_NOP register writes
    u64 transfer_cmd = 0;   // BITBLTBUF / TRXPOS / TRXREG / TRXDIR writes
    u64 image_pkt    = 0;   // IMAGE-mode (flg 2/3) packets
    u64 prim_drawn   = 0;   // render_primitive() dispatch calls (actual draws)
    u64 pixels_written= 0;   // framebuffer pixel writes (plot -> write_frame_pixel)
    u64 frame_presented = 0; // present_frame() invocations
    u64 vblank       = 0;   // vblank_start() invocations
    u64 irq_raised   = 0;   // raise_interrupt() calls issued from GS vblank
};

// =============================================================================
//  GS —— 主类
// =============================================================================
class GS {
public:
    GS();
    ~GS();

    void init(EE* ee);
    void reset();

    // ---- 显存 ----
    u8* vram() { return vram_; }
    const u8* vram() const { return vram_; }
    u32 vram_size() const { return VRAM_SIZE; }
    static constexpr u32 VRAM_SIZE = 4u * 1024 * 1024;   // 4MB
    static constexpr u32 VRAM_WORDS = VRAM_SIZE / 4;

    // ---- GIF 数据流（DMAC CH2 调用） ----
    //  把一段 128bit 对齐的 GIF 打包数据喂进来
    void gif_write(const u8* data, u32 size);
    void gif_write_qword(const u8* qw);   // 单个 16 字节
    void gif_flush();
    // PACKED 模式下按 regs[] 指定的寄存器应用一个 64bit 数据。
    // 若 reg==GIF_AD，则真实寄存器号内嵌在数据低字节（A+D 格式）。
    void apply_packed_reg(u32 reg, u64 data);

    // ---- 特权寄存器 MMIO (0x1200_0000) ----
    bool priv_read32(u32 offset, u32& out);
    bool priv_write32(u32 offset, u32 val);
    // 64 位写（CSR/IMR 等）
    void priv_write64(u32 offset, u64 val);

    // ---- 渲染 ----
    void render_primitive();      // 用当前顶点缓冲画一个图元
    void draw_point(const GSVertex& v);
    void draw_line(const GSVertex& a, const GSVertex& b);
    void draw_triangle(const GSVertex& v0, const GSVertex& v1, const GSVertex& v2);
    void draw_sprite(const GSVertex& a, const GSVertex& b);

    // 软件光栅核心
    void plot_pixel(int x, int y, f32 z, const GSVertex& attrib);
    u32  sample_texture(f32 s, f32 t, u32& alpha_out);
    u32  read_frame_pixel(int x, int y);
    void write_frame_pixel(int x, int y, u32 color, f32 z, u32 src_alpha);

    // ---- CRT 输出 ----
    //  返回可直接给 GUI 贴图用的 RGBA8 缓冲
    const std::vector<u8>& framebuffer_rgba() const { return rgba_out_; }
    u32  display_width()  const { return disp_w_; }
    u32  display_height() const { return disp_h_; }
    bool frame_ready() const { return frame_ready_; }
    void consume_frame() { frame_ready_ = false; }
    u64  prim_drawn() const { return prim_drawn_; }
    u64  pixels_written() const { return pixels_written_; }
    // Probe snapshot: cumulative counters, read-only.
    const GsProbeStats& probe_stats() const { return probe_; }
    u32  display1_reg() const { return static_cast<u32>(display1_ & 0xFFFFFFFFu); }
    u32  dispfb1_reg() const { return static_cast<u32>(dispfb1_ & 0xFFFFFFFFu); }

    // 时序推进（每 EE 周期调用，GS 是半频）
    void tick(u64 ee_cycles);
    void vblank_start();
    void vblank_end();

    // ---- 状态 ----
    u32 csr() const { return csr_; }
    u64 cycles() const { return cycles_; }
    bool vsync_pending() const { return vsync_pending_; }
    void clear_vsync() { vsync_pending_ = false; }

    // 是否启用软件渲染（关掉可加速无画面的 BIOS 引导）
    bool enable_render = true;

private:
    // ---- 内部 ----
    void apply_ad(u32 reg, u64 data);      // 处理 A+D 寄存器写
    void parse_giftag(const u8* qw);
    void finish_gif_packet();
    void push_vertex(const GSVertex& v);   // 装配顶点，攒够后自动触发绘制

    // 显示输出合成
    void present_frame();

    // 像素格式转换
    u32  unpack_psm(u32 psm, u32 word, u32 sub) const;
    void pack_psm(u32 psm, int x, int y, u32 color);
    u32  color_to_rgba8(u32 psm_color) const;

    EE* ee_ = nullptr;
    u8* vram_ = nullptr;
    u32* zram_ = nullptr;    // 深度缓冲（与显存分离，简化实现）

    // 特权寄存器
    u64 pmode_ = 0, smode1_ = 0, smode2_ = 0, srfsh_ = 0,
        synch1_ = 0, synch2_ = 0, syncv_ = 0,
        dispfb1_ = 0, display1_ = 0, dispfb2_ = 0, display2_ = 0,
        extbuf_ = 0, extdata_ = 0, extwrite_ = 0, bgcolor_ = 0;
    u32 csr_ = 0, imr_ = 0, busdir_ = 0, siglblid_ = 0;

    // 渲染上下文（双 context）
    GSContext ctx_[2];
    int       active_ctx_ = 0;
    GSContext& C() { return ctx_[active_ctx_]; }

    // GIF 状态机
    GIFtag   tag_;
    u32      tag_reg_idx_ = 0;
    u32      tag_loop_left_ = 0;
    bool     in_gif_packet_ = false;
    u32      gif_qword_lo_ = 0;         // 累积半 QW（REGLIST 会拆）
    u64      pending_ad_data_ = 0;      // A+D 的数据部分
    bool     pending_is_ad_ = false;

    // 顶点装配
    GSVertex verts_[4];
    int      vert_count_ = 0;
    u32      prim_type_ = PRIM_TRI;
    bool     prim_flat_ = false;
    GSVertex last_flat_color_;

    // 输出缓冲
    std::vector<u8> rgba_out_;
    u32 disp_w_ = 640, disp_h_ = 480;
    bool frame_ready_ = false;

    // CRT 时序
    u64 cycles_ = 0;
    u64 line_acc_ = 0;
    u32 current_line_ = 0;
    bool in_vblank_ = false;
    bool vsync_pending_ = false;

    // 统计
    u64 prim_drawn_ = 0;
    u64 pixels_written_ = 0;
    u64 last_present_prim_ = 0;    // 上次合成时已输出的图元数（用于跳过无变化的帧）

    // Probe counters (observational only, no rendering side effects)
    GsProbeStats probe_;

    // 断言避免在热路径里做除法
    int psm_bpp(u32 psm) const;
};

} // namespace vsr
