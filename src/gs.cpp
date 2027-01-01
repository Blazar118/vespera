// =============================================================================
//  VESPERA PS2 模拟器 —— GS 实现：GIF 解析 / 软件光栅 / CRT 时序
//  文件: src/gs.cpp
//
//  §1  显存与复位
//  §2  GIF 数据流解析（GIFtag + PACKED / REGLIST / IMAGE）
//  §3  A+D 寄存器写入（把 64bit 数据拆进 GSContext）
//  §4  顶点装配与图元渲染（点/线/三角/精灵）
//  §5  软件光栅：重心坐标插值、纹理采样、Alpha 混合、Z 测试
//  §6  帧缓存读写（PSMCT32/24/16/8/4）
//  §7  CRT 时序：VBLANK、DISPFB 合成到 RGBA8、VSYNC 中断
//  §8  特权寄存器 MMIO
// =============================================================================
#include "vsr/gs.h"
#include "vsr/ee.h"
#include "vsr/logger.h"
#include <cmath>
#include <cstring>
#include <algorithm>

namespace vsr {

GS::GS() {
    vram_ = static_cast<u8*>(std::calloc(VRAM_SIZE, 1));
    zram_ = static_cast<u32*>(std::calloc(VRAM_WORDS, sizeof(u32)));
}

GS::~GS() {
    std::free(vram_);
    std::free(zram_);
}

void GS::init(EE* ee) { ee_ = ee; reset(); }

void GS::reset() {
    std::memset(vram_, 0, VRAM_SIZE);
    std::memset(zram_, 0xFF, VRAM_WORDS * sizeof(u32));   // Z 初值最大
    ctx_[0] = GSContext{};
    ctx_[1] = GSContext{};
    active_ctx_ = 0;
    pmode_ = smode1_ = smode2_ = srfsh_ = synch1_ = synch2_ = syncv_ = 0;
    dispfb1_ = display1_ = dispfb2_ = display2_ = 0;
    extbuf_ = extdata_ = extwrite_ = bgcolor_ = 0;
    csr_ = imr_ = busdir_ = siglblid_ = 0;
    tag_ = GIFtag{};
    in_gif_packet_ = false;
    tag_loop_left_ = 0;
    tag_reg_idx_ = 0;
    gif_qword_lo_ = 0;
    pending_is_ad_ = false;
    vert_count_ = 0;
    prim_type_ = PRIM_TRI;
    prim_flat_ = false;
    cycles_ = line_acc_ = 0;
    current_line_ = 0;
    in_vblank_ = false;
    vsync_pending_ = false;
    frame_ready_ = false;
    prim_drawn_ = pixels_written_ = 0;
    probe_ = GsProbeStats{};
    disp_w_ = 640; disp_h_ = 480;
    rgba_out_.assign(disp_w_ * disp_h_ * 4, 0);
    VSR_INFO(GS, "GS 复位: 4MB 显存, 软件光栅器就绪");
}

// =============================================================================
// §2  GIF 数据流
//   DMAC 的 CH2 把 EE RAM 里的 GIF 包按 128bit 送进来。
//   每个包以 GIFtag 开头，后面跟 NLOOP × (NREG 或 1) 个 qword。
// =============================================================================
void GS::gif_write(const u8* data, u32 size) {
    static u64 gif_calls = 0, gif_bytes = 0;
    gif_calls++; gif_bytes += size;
    if (gif_calls <= 10 || (gif_calls % 500) == 0)
        VSR_INFO(GS, "GIF write #%llu size=%u total_bytes=%llu prims=%llu", (unsigned long long)gif_calls, size, (unsigned long long)gif_bytes, (unsigned long long)prim_drawn_);
    u32 off = 0;
    while (off + 16 <= size) {
        gif_write_qword(data + off);
        off += 16;
    }
}

void GS::apply_packed_reg(u32 reg, u64 data) {
    // reg 来自 GIFtag.regs[]：
    //   - 普通寄存器 -> 直接应用
    //   - GIF_AD -> data 低 8 位是真正的寄存器号（A+D 格式），apply_ad 内部递归解析
    //   - GIF_NOP -> 忽略
    if (reg == GIF_NOP) { ++probe_.nop_reg; return; }
    apply_ad(reg, data);
}

void GS::gif_write_qword(const u8* qw) {
    ++probe_.gif_qwords;
    // 第一件事：如果不在包里，这个 qword 就是 GIFtag
    if (!in_gif_packet_) {
        parse_giftag(qw);
        if (tag_.nloop == 0) { finish_gif_packet(); return; }
        in_gif_packet_ = true;
        tag_loop_left_ = tag_.nloop;
        tag_reg_idx_ = 0;
        // PRE 位：紧跟 tag 后有一个 PRIM 值
        if (tag_.pre) {
            // 下一 qword 的低 64 位是 PRIM，这里简化为直接应用 tag.prim
            apply_ad(GIF_PRIM, static_cast<u64>(tag_.prim));
        } else if (tag_.flg == 0) {
            // PACKED 模式：每个 qword 里有一个 reg（由 tag.regs 指定）
        }
        return;
    }

    // 处理数据 qword
    const u64 lo = rd64(qw);
    const u64 hi = rd64(qw + 8);

    if (tag_.flg == 2 || tag_.flg == 3) {
        // IMAGE 模式：整个 qword 都是像素数据，写本地显存（host -> local 传送）
        if (pending_is_ad_) {
            // 上一个 A+D 指定了 BITBLTBUF，这里做简化：顺序写入显存
            const u32 dbp = C().bitbltbuf_dbp * 256;
            if (dbp + 16 <= VRAM_SIZE) {
                std::memcpy(vram_ + dbp, qw, 16);
                C().bitbltbuf_dbp += 16 / 256;   // 近似推进
            }
        }
    } else if (tag_.flg == 0) {
        // PACKED：qword 里是 2 个 64bit 字段，按 GIFtag.regs[] 顺序循环填充。
        // 关键修正：寄存器号来自 tag.regs[]，NOT 内嵌在数据里（旧代码把高 64 位
        // 误当 A+D 地址，导致所有 PACKED 包解析错乱 -> 游戏画不出东西）。
        // 例：NREG=2 regs={RGBAQ,XYZ2} -> 低64->RGBAQ, 高64->XYZ2, 交替往复。
        const u32 nreg = std::max<u32>(1, tag_.nreg);
        const u32 r0 = tag_.regs[tag_reg_idx_ % nreg];
        apply_packed_reg(r0, lo);
        if (nreg == 1) {
            tag_reg_idx_ = 0;   // NREG=1：每 qword 只有低 64 位有效
        } else {
            const u32 r1 = tag_.regs[(tag_reg_idx_ + 1) % nreg];
            apply_packed_reg(r1, hi);
            tag_reg_idx_ = (tag_reg_idx_ + 2) % nreg;
        }
    } else {
        // REGLIST (flg=1)：与 PACKED 同样按 regs[] 顺序。
        const u32 nreg = std::max<u32>(1, tag_.nreg);
        const u32 r0 = tag_.regs[tag_reg_idx_ % nreg];
        apply_packed_reg(r0, lo);
        if (nreg == 1) {
            tag_reg_idx_ = 0;
        } else {
            const u32 r1 = tag_.regs[(tag_reg_idx_ + 1) % nreg];
            apply_packed_reg(r1, hi);
            tag_reg_idx_ = (tag_reg_idx_ + 2) % nreg;
        }
    }

    if (--tag_loop_left_ == 0) finish_gif_packet();
}

void GS::parse_giftag(const u8* qw) {
    const u64 lo = rd64(qw);
    const u64 hi = rd64(qw + 8);
    tag_ = GIFtag{};
    tag_.nloop = static_cast<u32>(lo & 0x7FFF);
    tag_.eop   = ((lo >> 15) & 1) != 0;
    tag_.pre   = ((lo >> 16) & 1) != 0;
    tag_.prim  = static_cast<u32>((lo >> 47) & 0x7FF);
    tag_.flg   = static_cast<u32>((lo >> 58) & 3);
    tag_.nreg  = static_cast<u32>((lo >> 60) & 0xF);
    for (int i = 0; i < 16; ++i)
        tag_.regs[i] = static_cast<u32>((hi >> (i * 4)) & 0xF);
    ++probe_.gif_packets;
    if (tag_.flg == 2 || tag_.flg == 3) ++probe_.image_pkt;
    VSR_TRACE(GS, "GIFtag nloop=%u flg=%u nreg=%u prim=0x%X eop=%d",
              tag_.nloop, tag_.flg, tag_.nreg, tag_.prim, tag_.eop ? 1 : 0);
}

void GS::finish_gif_packet() {
    if (vert_count_ > 0) render_primitive();
    in_gif_packet_ = false;
    pending_is_ad_ = false;
    if (tag_.eop) {
        // EOP：包结束，触发 GS 的 FINISH 信号（游戏等这个做同步）
        siglblid_ |= 0x80000000u;
    }
}

void GS::gif_flush() {
    if (vert_count_ > 0) render_primitive();
    in_gif_packet_ = false;
}

// =============================================================================
// §3  A+D 寄存器写入 —— 把 64bit 数据拆进 GSContext
// =============================================================================
void GS::apply_ad(u32 reg, u64 data) {
    switch (reg) {
    case GIF_PRIM: {
        ++probe_.prim_reg;
        prim_type_   = data & 7;
        prim_flat_   = ((data >> 3) & 1) == 0;     // IIP=0 是 flat shading
        C().prim_iip = (data >> 3) & 1;
        C().prim_tme = (data >> 4) & 1;
        C().prim_fge = (data >> 5) & 1;
        C().prim_abe = (data >> 6) & 1;
        C().prim_aa1 = (data >> 7) & 1;
        C().prim_fst = (data >> 8) & 1;
        C().prim_ctxt= (data >> 9) & 1;
        C().prim_fix = (data >> 10) & 1;
        active_ctx_  = C().prim_ctxt;
        vert_count_  = 0;
        break;
    }
    case GIF_RGBAQ: {
        C().rgbaq_r = static_cast<u32>(data & 0xFF);
        C().rgbaq_g = static_cast<u32>((data >> 8) & 0xFF);
        C().rgbaq_b = static_cast<u32>((data >> 16) & 0xFF);
        C().rgbaq_a = static_cast<u32>((data >> 24) & 0xFF);
        C().rgbaq_q = static_cast<u32>((data >> 32) & 0xFFFFFFFFu);
        break;
    }
    case GIF_ST: {
        f32 s, t;
        const u32 sl = static_cast<u32>(data & 0xFFFFFFFFu);
        const u32 tl = static_cast<u32>(data >> 32);
        std::memcpy(&s, &sl, 4);
        std::memcpy(&t, &tl, 4);
        C().st_s = s; C().st_t = t;
        break;
    }
    case GIF_UV: {
        C().uv_u = static_cast<u32>(data & 0x3FFF);
        C().uv_v = static_cast<u32>((data >> 16) & 0x3FFF);
        break;
    }
    case GIF_XYZ2: case GIF_XYZF2: case GIF_XYZ3: case GIF_XYZF3: {
        // XYZ 是 16.0 定点，X/Y 各 16bit，Z 是 32bit（在 data 高 32）
        const u32 x = static_cast<u32>(data & 0xFFFF);
        const u32 y = static_cast<u32>((data >> 16) & 0xFFFF);
        const u32 z = static_cast<u32>((data >> 32) & 0xFFFFFFFFu);
        GSVertex v;
        // 减去 XYOFFSET 并转成像素（PS2 的 16 单位 = 1 像素）
        v.x = static_cast<f32>(x - C().xyoffset_ofx) / 16.0f;
        v.y = static_cast<f32>(y - C().xyoffset_ofy) / 16.0f;
        v.z = static_cast<f32>(z) / 4294967296.0f;
        v.rgba[0] = C().rgbaq_r; v.rgba[1] = C().rgbaq_g;
        v.rgba[2] = C().rgbaq_b; v.rgba[3] = C().rgbaq_a;
        if (C().prim_fst) {
            v.s = static_cast<f32>(C().uv_u) / 16.0f;
            v.t = static_cast<f32>(C().uv_v) / 16.0f;
            v.q = 1.0f;
        } else {
            v.s = C().st_s; v.t = C().st_t;
            std::memcpy(&v.q, &C().rgbaq_q, 4);
        }
        v.fog = C().fog;
        if (prim_flat_ && vert_count_ > 0) {
            // flat shading：全部顶点用第一个顶点的颜色
            for (int i = 0; i < 4; ++i) v.rgba[i] = verts_[0].rgba[i];
        }
        push_vertex(v);
        break;
    }
    case GIF_TEX0_1: case GIF_TEX0_2: {
        C().tex0_tbp0 = static_cast<u32>(data & 0x3FFF);
        C().tex0_tbw  = static_cast<u32>((data >> 14) & 0x3F);
        C().tex0_psm  = static_cast<u32>((data >> 20) & 0x3F);
        C().tex0_tw   = static_cast<u32>((data >> 26) & 0xF);
        C().tex0_th   = static_cast<u32>((data >> 30) & 0xF);
        C().tex0_tcc  = static_cast<u32>((data >> 34) & 1);
        C().tex0_tfx  = static_cast<u32>((data >> 35) & 3);
        C().tex0_cbp  = static_cast<u32>((data >> 37) & 0x3FFF);
        C().tex0_cpsm = static_cast<u32>((data >> 51) & 0xF);
        C().tex0_csm  = static_cast<u32>((data >> 55) & 1);
        C().tex0_csa  = static_cast<u32>((data >> 56) & 0xF);
        C().tex0_cld  = static_cast<u32>((data >> 60) & 7);
        break;
    }
    case GIF_CLAMP_1: case GIF_CLAMP_2: {
        C().clamp_wms = static_cast<u32>(data & 3);
        C().clamp_wmt = static_cast<u32>((data >> 2) & 3);
        C().clamp_minu= static_cast<u32>((data >> 4) & 0x3FF);
        C().clamp_maxu= static_cast<u32>((data >> 14) & 0x3FF);
        C().clamp_minv= static_cast<u32>((data >> 24) & 0x3FF);
        C().clamp_maxv= static_cast<u32>((data >> 34) & 0x3FF);
        break;
    }
    case GIF_ALPHA_1: case GIF_ALPHA_2: {
        C().alpha_a = static_cast<u32>(data & 3);
        C().alpha_b = static_cast<u32>((data >> 2) & 3);
        C().alpha_c = static_cast<u32>((data >> 4) & 3);
        C().alpha_d = static_cast<u32>((data >> 6) & 3);
        C().alpha_fix = static_cast<u32>((data >> 8) & 0xFF);
        break;
    }
    case GIF_TEST_1: case GIF_TEST_2: {
        C().test_ate   = static_cast<u32>(data & 1);
        C().test_atst  = static_cast<u32>((data >> 1) & 7);
        C().test_aref  = static_cast<u32>((data >> 4) & 0xFF);
        C().test_afail = static_cast<u32>((data >> 12) & 3);
        C().test_date  = static_cast<u32>((data >> 14) & 1);
        C().test_datmd = static_cast<u32>((data >> 15) & 1);
        C().test_zte   = static_cast<u32>((data >> 16) & 1);
        C().test_ztst  = static_cast<u32>((data >> 17) & 3);
        break;
    }
    case GIF_FRAME_1: case GIF_FRAME_2: {
        C().frame_fbp   = static_cast<u32>(data & 0x1FF);
        C().frame_fbw   = static_cast<u32>((data >> 16) & 0x3F);
        C().frame_psm   = static_cast<u32>((data >> 24) & 0x3F);
        C().frame_fbmsk = static_cast<u32>((data >> 32) & 0xFFFFFFFFu);
        break;
    }
    case GIF_ZBUF_1: case GIF_ZBUF_2: {
        C().zbuf_zbp  = static_cast<u32>(data & 0x1FF);
        C().zbuf_psm  = static_cast<u32>((data >> 24) & 0xF);
        C().zbuf_zmsk = static_cast<u32>((data >> 32) & 1);
        break;
    }
    case GIF_SCISSOR_1: case GIF_SCISSOR_2: {
        C().scissor_scax0 = static_cast<u32>(data & 0x7FF);
        C().scissor_scax1 = static_cast<u32>((data >> 16) & 0x7FF);
        C().scissor_scay0 = static_cast<u32>((data >> 32) & 0x7FF);
        C().scissor_scay1 = static_cast<u32>((data >> 48) & 0x7FF);
        break;
    }
    case GIF_XYOFFSET_1: case GIF_XYOFFSET_2: {
        C().xyoffset_ofx = static_cast<u32>(data & 0xFFFF);
        C().xyoffset_ofy = static_cast<u32>((data >> 32) & 0xFFFF);
        break;
    }
    case GIF_TEX1_1: case GIF_TEX1_2: {
        C().tex1_lcm = static_cast<u32>(data & 1);
        C().tex1_mxl = static_cast<u32>((data >> 2) & 7);
        C().tex1_mmag= static_cast<u32>((data >> 5) & 1);
        C().tex1_mmin= static_cast<u32>((data >> 6) & 7);
        C().tex1_mtba= static_cast<u32>((data >> 9) & 1);
        C().tex1_l   = static_cast<u32>((data >> 19) & 3);
        C().tex1_k   = static_cast<u32>((data >> 32) & 0x1FFF);
        break;
    }
    case GIF_TEXA: {
        C().texa_ta0 = static_cast<u32>(data & 0xFF);
        C().texa_aem = static_cast<u32>((data >> 15) & 1);
        C().texa_ta1 = static_cast<u32>((data >> 32) & 0xFF);
        break;
    }
    case GIF_FOGCOL: {
        C().fogcol_r = static_cast<u32>(data & 0xFF);
        C().fogcol_g = static_cast<u32>((data >> 8) & 0xFF);
        C().fogcol_b = static_cast<u32>((data >> 16) & 0xFF);
        break;
    }
    case GIF_DTHE:      C().dthe = static_cast<u32>(data & 1); break;
    case GIF_COLCLAMP:  C().colclamp = static_cast<u32>(data & 1); break;
    case GIF_PABE:      C().pabe = static_cast<u32>(data & 1); break;
    case GIF_FBA_1: case GIF_FBA_2: C().fba = static_cast<u32>(data & 1); break;
    case GIF_PRMODECONT: C().prmodecont = static_cast<u32>(data & 1); break;
    case GIF_SCANMSK:   break;
    case GIF_BITBLTBUF: {
        ++probe_.transfer_cmd;
        C().bitbltbuf_sbp  = static_cast<u32>(data & 0x3FFF);
        C().bitbltbuf_sbw  = static_cast<u32>((data >> 16) & 0x3F);
        C().bitbltbuf_spsm = static_cast<u32>((data >> 24) & 0x3F);
        C().bitbltbuf_dbp  = static_cast<u32>((data >> 32) & 0x3FFF);
        C().bitbltbuf_dbw  = static_cast<u32>((data >> 48) & 0x3F);
        C().bitbltbuf_dpsm = static_cast<u32>((data >> 56) & 0x3F);
        pending_is_ad_ = true;
        break;
    }
    case GIF_TRXPOS: {
        ++probe_.transfer_cmd;
        C().trxpos_ssax = static_cast<u32>(data & 0x7FF);
        C().trxpos_ssay = static_cast<u32>((data >> 16) & 0x7FF);
        C().trxpos_dsax = static_cast<u32>((data >> 32) & 0x7FF);
        C().trxpos_dsay = static_cast<u32>((data >> 48) & 0x7FF);
        C().trxpos_dir  = static_cast<u32>((data >> 59) & 3);
        break;
    }
    case GIF_TRXREG: {
        ++probe_.transfer_cmd;
        C().trxreg_rrw = static_cast<u32>(data & 0xFFF);
        C().trxreg_rrh = static_cast<u32>((data >> 32) & 0xFFF);
        break;
    }
    case GIF_TRXDIR: ++probe_.transfer_cmd; C().trxdir_xdir = static_cast<u32>(data & 3); break;
    case GIF_SIGNAL: siglblid_ = (siglblid_ & 0xFFFF0000u) | static_cast<u32>(data & 0xFFFF); break;
    case GIF_FINISH: csr_ |= 1u << 1; break;
    case GIF_LABEL:  siglblid_ = (siglblid_ & 0x0000FFFFu) | (static_cast<u32>(data & 0xFFFF) << 16); break;
    case GIF_TEXFLUSH: break;
    case GIF_NOP: break;
    case GIF_AD: {
        // A+D 格式：低 8 位是寄存器地址，其余是数据（已在 gif_write_qword 里拆开）
        apply_ad(static_cast<u32>(data & 0xFF), data >> 8);
        break;
    }
    default:
        VSR_TRACE(GS, "未处理的 GIF 寄存器 0x%02X", reg);
        break;
    }
}

// =============================================================================
// §4  顶点装配
// =============================================================================
void GS::push_vertex(const GSVertex& v) {
    // 攒够一个图元所需的顶点就立即绘制，避免缓冲溢出丢弃几何数据。
    // SPRITE/线 需要 2 个，三角形需要 3 个，点需要 1 个。
    if (vert_count_ < 4) {
        verts_[vert_count_++] = v;
    } else {
        for (int i = 0; i < 3; ++i) verts_[i] = verts_[i + 1];
        verts_[3] = v;
        vert_count_ = 4;
    }

    int need = 3;
    switch (prim_type_) {
    case PRIM_POINT:     need = 1; break;
    case PRIM_LINE: case PRIM_LINESTRIP: case PRIM_SPRITE: need = 2; break;
    case PRIM_TRI: case PRIM_TRISTRIP: case PRIM_TRIFAN:  need = 3; break;
    default: break;
    }
    if (vert_count_ >= need) {
        render_primitive();   // 内部会把 TRISTRIP/FAN 保留最后 1~2 个顶点
    }
}

// =============================================================================
// §4b  图元渲染（由 finish_gif_packet / gif_flush / 顶点满时调用）
// =============================================================================
void GS::render_primitive() {
    if (!enable_render) { vert_count_ = 0; return; }
    const int n = vert_count_;
    if (n == 0) return;
    prim_drawn_++;
    ++probe_.prim_drawn;

    switch (prim_type_) {
    case PRIM_POINT:
        for (int i = 0; i < n; ++i) draw_point(verts_[i]);
        vert_count_ = 0;
        break;
    case PRIM_LINE:
        for (int i = 0; i + 1 < n; i += 2) draw_line(verts_[i], verts_[i + 1]);
        vert_count_ = 0;
        break;
    case PRIM_LINESTRIP:
        for (int i = 0; i + 1 < n; ++i) draw_line(verts_[i], verts_[i + 1]);
        verts_[0] = verts_[n - 1]; vert_count_ = 1;
        break;
    case PRIM_TRI:
        for (int i = 0; i + 2 < n; i += 3) draw_triangle(verts_[i], verts_[i + 1], verts_[i + 2]);
        vert_count_ = 0;
        break;
    case PRIM_TRISTRIP:
        for (int i = 0; i + 2 < n; ++i)
            draw_triangle(verts_[i], verts_[i + 1], verts_[i + 2]);
        verts_[0] = verts_[n - 2]; verts_[1] = verts_[n - 1]; vert_count_ = 2;
        break;
    case PRIM_TRIFAN:
        for (int i = 1; i + 1 < n; ++i)
            draw_triangle(verts_[0], verts_[i], verts_[i + 1]);
        verts_[1] = verts_[n - 1]; vert_count_ = 2;
        break;
    case PRIM_SPRITE:
        for (int i = 0; i + 1 < n; i += 2) draw_sprite(verts_[i], verts_[i + 1]);
        vert_count_ = 0;
        break;
    default:
        vert_count_ = 0;
        break;
    }
}

void GS::draw_point(const GSVertex& v) {
    plot_pixel(static_cast<int>(v.x), static_cast<int>(v.y), v.z, v);
}

void GS::draw_line(const GSVertex& a, const GSVertex& b) {
    int x0 = static_cast<int>(a.x), y0 = static_cast<int>(a.y);
    int x1 = static_cast<int>(b.x), y1 = static_cast<int>(b.y);
    const int dx = std::abs(x1 - x0), dy = -std::abs(y1 - y0);
    const int sx = (x0 < x1) ? 1 : -1, sy = (y0 < y1) ? 1 : -1;
    int err = dx + dy;
    const int steps = std::max(dx, -dy) + 1;
    for (int i = 0; i <= steps; ++i) {
        const f32 t = (steps > 0) ? static_cast<f32>(i) / steps : 0.0f;
        GSVertex v = a;
        v.z = a.z + (b.z - a.z) * t;
        for (int c = 0; c < 4; ++c)
            v.rgba[c] = static_cast<u32>(a.rgba[c] + (b.rgba[c] - a.rgba[c]) * t);
        v.s = a.s + (b.s - a.s) * t; v.t = a.t + (b.t - a.t) * t;
        plot_pixel(x0, y0, v.z, v);
        if (x0 == x1 && y0 == y1) break;
        const int e2 = 2 * err;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
}

// -----------------------------------------------------------------------------
// 三角形光栅：重心坐标 + 包围盒扫描
// -----------------------------------------------------------------------------
void GS::draw_triangle(const GSVertex& v0, const GSVertex& v1, const GSVertex& v2) {
    const int minx = std::max<int>(0, static_cast<int>(std::floor(std::min({v0.x, v1.x, v2.x}))));
    const int maxx = std::min<int>(static_cast<int>(disp_w_) - 1,
                                   static_cast<int>(std::ceil(std::max({v0.x, v1.x, v2.x}))));
    const int miny = std::max<int>(0, static_cast<int>(std::floor(std::min({v0.y, v1.y, v2.y}))));
    const int maxy = std::min<int>(static_cast<int>(disp_h_) - 1,
                                   static_cast<int>(std::ceil(std::max({v0.y, v1.y, v2.y}))));
    if (minx > maxx || miny > maxy) return;

    const f32 area = (v1.x - v0.x) * (v2.y - v0.y) - (v2.x - v0.x) * (v1.y - v0.y);
    if (std::fabs(area) < 1e-6f) return;
    const f32 inv = 1.0f / area;

    for (int y = miny; y <= maxy; ++y) {
        for (int x = minx; x <= maxx; ++x) {
            const f32 px = static_cast<f32>(x) + 0.5f;
            const f32 py = static_cast<f32>(y) + 0.5f;
            const f32 w0 = ((v1.x - px) * (v2.y - py) - (v2.x - px) * (v1.y - py)) * inv;
            const f32 w1 = ((v2.x - px) * (v0.y - py) - (v0.x - px) * (v2.y - py)) * inv;
            const f32 w2 = 1.0f - w0 - w1;
            if (w0 < 0 || w1 < 0 || w2 < 0) continue;

            GSVertex v{};
            v.x = px; v.y = py;
            v.z = w0 * v0.z + w1 * v1.z + w2 * v2.z;
            for (int c = 0; c < 4; ++c)
                v.rgba[c] = static_cast<u32>(w0 * v0.rgba[c] + w1 * v1.rgba[c] + w2 * v2.rgba[c]);
            // 透视校正纹理坐标
            if (std::fabs(v0.q - 1.0f) > 1e-6f || std::fabs(v1.q - 1.0f) > 1e-6f) {
                const f32 iq = w0 / std::max(v0.q, 1e-6f) + w1 / std::max(v1.q, 1e-6f) + w2 / std::max(v2.q, 1e-6f);
                v.s = (w0 * v0.s / std::max(v0.q, 1e-6f) + w1 * v1.s / std::max(v1.q, 1e-6f) + w2 * v2.s / std::max(v2.q, 1e-6f)) / std::max(iq, 1e-9f);
                v.t = (w0 * v0.t / std::max(v0.q, 1e-6f) + w1 * v1.t / std::max(v1.q, 1e-6f) + w2 * v2.t / std::max(v2.q, 1e-6f)) / std::max(iq, 1e-9f);
            } else {
                v.s = w0 * v0.s + w1 * v1.s + w2 * v2.s;
                v.t = w0 * v0.t + w1 * v1.t + w2 * v2.t;
            }
            plot_pixel(x, y, v.z, v);
        }
    }
}

void GS::draw_sprite(const GSVertex& a, const GSVertex& b) {
    const int x0 = static_cast<int>(std::min(a.x, b.x)), x1 = static_cast<int>(std::max(a.x, b.x));
    const int y0 = static_cast<int>(std::min(a.y, b.y)), y1 = static_cast<int>(std::max(a.y, b.y));
    const int w = std::max(1, x1 - x0), h = std::max(1, y1 - y0);
    for (int y = y0; y <= y1; ++y) {
        for (int x = x0; x <= x1; ++x) {
            GSVertex v = a;
            v.x = static_cast<f32>(x); v.y = static_cast<f32>(y);
            v.s = (w > 0) ? static_cast<f32>(x - x0) / w : 0.0f;
            v.t = (h > 0) ? static_cast<f32>(y - y0) / h : 0.0f;
            v.q = 1.0f;
            plot_pixel(x, y, a.z, v);
        }
    }
}

// =============================================================================
// §5  像素管线：scissor -> 纹理 -> Alpha -> Z -> 写帧缓存
// =============================================================================
void GS::plot_pixel(int x, int y, f32 z, const GSVertex& attrib) {
    // ---- Scissor ----
    if (x < static_cast<int>(C().scissor_scax0) || x > static_cast<int>(C().scissor_scax1) ||
        y < static_cast<int>(C().scissor_scay0) || y > static_cast<int>(C().scissor_scay1))
        return;

    u32 r = attrib.rgba[0], g = attrib.rgba[1], b = attrib.rgba[2], a = attrib.rgba[3];

    // ---- 纹理采样 ----
    if (C().prim_tme) {
        u32 texel_alpha = 0xFF;
        const u32 texel = sample_texture(attrib.s, attrib.t, texel_alpha);
        const u32 tr = texel & 0xFF, tg = (texel >> 8) & 0xFF, tb = (texel >> 16) & 0xFF;
        const u32 ta = (texel >> 24) & 0xFF;
        if (C().tex0_tcc == 1) {
            // RGBA 纹理： modulate
            r = (r * tr) / 255; g = (g * tg) / 255; b = (b * tb) / 255;
        } else {
            r = tr; g = tg; b = tb;
        }
        a = (a * ta) / 255;
    }

    // ---- Alpha Test ----
    if (C().test_ate) {
        bool pass = false;
        switch (C().test_atst) {
        case 0: pass = false; break;                    // NEVER
        case 1: pass = true; break;                     // ALWAYS
        case 2: pass = (a <  C().test_aref); break;     // LESS
        case 3: pass = (a <= C().test_aref); break;
        case 4: pass = (a == C().test_aref); break;
        case 5: pass = (a >= C().test_aref); break;
        case 6: pass = (a >  C().test_aref); break;
        case 7: pass = (a != C().test_aref); break;
        }
        if (!pass) {
            if (C().test_afail == 0) return;            // KEEP：什么都不做
        }
    }

    // ---- Z Test ----
    const u32 zval = static_cast<u32>(std::min<f32>(1.0f, std::max<f32>(0.0f, z)) * 0xFFFFFFFFu);
    if (C().test_zte) {
        // Z buffer 用帧缓存宽度（frame_fbw），不是显示宽度（disp_w_）
        const u32 zbw = std::max<u32>(1, C().frame_fbw) * 64;
        const u32 zbp = C().zbuf_zbp * 2048;
        const u32 zoff = zbp + (y * zbw + x) * 4;
        const u32 idx = zoff / 4;   // Z buffer 按 32bit 字索引
        if (idx < VRAM_WORDS) {
            const u32 cur = zram_[idx];
            bool pass = false;
            switch (C().test_ztst) {
            case 0: pass = false; break;                // NEVER
            case 1: pass = true; break;                 // ALWAYS
            case 2: pass = (zval >= cur); break;        // GEQUAL
            case 3: pass = (zval >  cur); break;        // GREATER
            }
            if (!pass) return;
            if (!C().zbuf_zmsk) zram_[idx] = zval;
        }
    }

    // ---- Alpha Blend ----
    u32 src[3] = {r, g, b};
    if (C().prim_abe) {
        // 简化实现 ALPHA 公式：(A-B)*C >> 7 + D
        const u32 dst = read_frame_pixel(x, y);
        const u32 dr = dst & 0xFF, dg = (dst >> 8) & 0xFF, db = (dst >> 16) & 0xFF;
        auto pick = [&](u32 sel, u32 s, u32 d) -> s32 {
            switch (sel) {
            case 0: return static_cast<s32>(s);          // Cs
            case 1: return static_cast<s32>(d);          // Cd
            case 2: return 0;                           // 0
            default: return static_cast<s32>(C().alpha_fix);
            }
        };
        const s32 A[3] = {pick(C().alpha_a, r, dr), pick(C().alpha_a, g, dg), pick(C().alpha_a, b, db)};
        const s32 B[3] = {pick(C().alpha_b, r, dr), pick(C().alpha_b, g, dg), pick(C().alpha_b, b, db)};
        s32 Cv = pick(C().alpha_c, a, 0);
        (void)Cv;
        const s32 D[3] = {pick(C().alpha_d, r, dr), pick(C().alpha_d, g, dg), pick(C().alpha_d, b, db)};
        for (int i = 0; i < 3; ++i) {
            s32 v = ((A[i] - B[i]) * a / 128) + D[i];
            src[i] = static_cast<u32>(std::max<s32>(0, std::min<s32>(255, v)));
        }
    }

    // 颜色钳制（PS2 默认开）
    if (C().colclamp) {
        for (int i = 0; i < 3; ++i) src[i] = std::min<u32>(255, src[i]);
    }

    const u32 color = src[0] | (src[1] << 8) | (src[2] << 16) | (a << 24);
    write_frame_pixel(x, y, color, z, a);
    pixels_written_++;
}

// -----------------------------------------------------------------------------
// 纹理采样：从 GS 本地显存按 CLUT / 直接色读取
// -----------------------------------------------------------------------------
u32 GS::sample_texture(f32 s, f32 t, u32& alpha_out) {
    alpha_out = 0xFF;
    const u32 tw = 1u << std::min<u32>(10, C().tex0_tw);
    const u32 th = 1u << std::min<u32>(10, C().tex0_th);
    if (tw == 0 || th == 0) return 0;

    // CLAMP 模式：REPEAT / CLAMP / REGION_CLAMP / REGION_REPEAT
    auto wrap = [&](f32 v, u32 size, u32 wm, u32 minv, u32 maxv) -> int {
        int iv = static_cast<int>(v * size);
        switch (wm & 3) {
        case 0: iv = ((iv % static_cast<int>(size)) + size) % size; break;   // REPEAT
        case 1: iv = std::max<int>(0, std::min<int>(size - 1, iv)); break;   // CLAMP
        case 2: iv = std::max<int>(minv, std::min<int>(maxv, iv)); break;    // REGION_CLAMP
        case 3: { const int r = std::max<int>(1, maxv - minv + 1); iv = minv + ((iv - minv) % r + r) % r; break; }
        }
        return std::max<int>(0, std::min<int>(static_cast<int>(size) - 1, iv));
    };
    const int u = wrap(s, tw, C().clamp_wms, C().clamp_minu, C().clamp_maxu);
    const int v = wrap(t, th, C().clamp_wmt, C().clamp_minv, C().clamp_maxv);

    const u32 psm = C().tex0_psm;
    const u32 tbp = C().tex0_tbp0 * 256;
    const u32 bw  = std::max<u32>(1, C().tex0_tbw) * 64;

    // 显存按 32bit 字寻址；先算出 u,v 对应的字节偏移
    u32 byte_off = tbp + (v * bw + u) * psm_bpp(psm) / 8;
    if (byte_off + 4 > VRAM_SIZE) return 0;   // 越界返回透明黑
    const u32 word = rd32(vram_ + byte_off);

    if (psm == PSMCT32 || psm == PSMZ32) return word;
    if (psm == PSMCT24 || psm == PSMZ24) return word | 0xFF000000u;
    if (psm == PSMCT16 || psm == PSMCT16S || psm == PSMZ16) {
        const u32 h = (word >> ((byte_off & 2) * 8)) & 0xFFFF;
        const u32 r5 = h & 0x1F, g5 = (h >> 5) & 0x1F, b5 = (h >> 10) & 0x1F, a1 = (h >> 15) & 1;
        return (r5 << 3) | ((g5 << 3) << 8) | ((b5 << 3) << 16) | (a1 ? 0xFF000000u : 0u);
    }
    // 索引色：PSMCT8 / PSMCT4，经 CLUT
    if (psm == PSMCT8 || psm == PSMCT4) {
        u32 idx = 0;
        if (psm == PSMCT8) idx = (word >> ((byte_off & 3) * 8)) & 0xFF;
        else idx = (word >> ((byte_off & 3) * 8 + ((v & 1) * 4))) & 0xF;
        const u32 clut = C().tex0_cbp * 256;
        u32 co = clut + idx * 4;
        if (psm == PSMCT4 && C().tex0_csm == 1) co = clut + (idx + C().tex0_csa * 16) * 4;
        if (co + 4 <= VRAM_SIZE) return rd32(vram_ + co);
    }
    return 0;
}

int GS::psm_bpp(u32 psm) const {
    switch (psm) {
    case PSMCT32: case PSMZ32: return 32;
    case PSMCT24: case PSMZ24: return 24;
    case PSMCT16: case PSMCT16S: case PSMZ16: case PSMZ16S: return 16;
    case PSMCT8: return 8;
    case PSMCT4: return 4;
    default: return 32;
    }
}

// =============================================================================
// §6  帧缓存读写
// =============================================================================
u32 GS::read_frame_pixel(int x, int y) {
    if (x < 0 || y < 0) return 0;
    const u32 fbp = C().frame_fbp * 2048;
    const u32 bw  = std::max<u32>(1, C().frame_fbw) * 64;
    const u32 off = fbp + (static_cast<u32>(y) * bw + static_cast<u32>(x)) * 4;
    if (off + 4 > VRAM_SIZE) return 0;
    return rd32(vram_ + off);
}

void GS::write_frame_pixel(int x, int y, u32 color, f32 z, u32) {
    (void)z;
    const u32 fbp = C().frame_fbp * 2048;
    const u32 bw  = std::max<u32>(1, C().frame_fbw) * 64;
    const u32 psm = C().frame_psm;
    const int bpp = psm_bpp(psm);
    u32 off = fbp + (y * bw + x) * bpp / 8;
    if (off + 4 > VRAM_SIZE) return;

    if (psm == PSMCT32 || psm == PSMZ32) {
        wr32(vram_ + (off & ~3u), color);
    } else if (psm == PSMCT24 || psm == PSMZ24) {
        vram_[(off + 0) & (VRAM_SIZE - 1)] = static_cast<u8>(color);
        vram_[(off + 1) & (VRAM_SIZE - 1)] = static_cast<u8>(color >> 8);
        vram_[(off + 2) & (VRAM_SIZE - 1)] = static_cast<u8>(color >> 16);
    } else if (psm == PSMCT16 || psm == PSMCT16S || psm == PSMZ16 || psm == PSMZ16S) {
        const u32 r = color & 0xFF, g = (color >> 8) & 0xFF, b = (color >> 16) & 0xFF, a = (color >> 24) & 0xFF;
        const u16 h = static_cast<u16>(((r >> 3) & 0x1F) | (((g >> 3) & 0x1F) << 5) |
                                      (((b >> 3) & 0x1F) << 10) | ((a > 0 ? 1 : 0) << 15));
        wr16(vram_ + (off & ~1u), h);
    } else {
        // 索引色：取高字节当索引
        vram_[off & (VRAM_SIZE - 1)] = static_cast<u8>(color >> 24);
    }
}

u32 GS::unpack_psm(u32 psm, u32 word, u32 sub) const {
    (void)sub;
    switch (psm) {
    case PSMCT32: return word;
    case PSMCT24: return word | 0xFF000000u;
    case PSMCT16: case PSMCT16S: {
        const u32 h = word & 0xFFFF;
        return ((h & 0x1F) << 3) | (((h >> 5) & 0x1F) << 11) | (((h >> 10) & 0x1F) << 19) |
               (((h >> 15) & 1) ? 0xFF000000u : 0u);
    }
    default: return word;
    }
}

void GS::pack_psm(u32 psm, int x, int y, u32 color) {
    (void)psm; (void)x; (void)y; (void)color;   // 由 write_frame_pixel 统一处理
}

u32 GS::color_to_rgba8(u32 c) const { return c; }

// =============================================================================
// §7  CRT 时序
//   GS 147.456MHz；NTSC 每帧 525 行，每行约 4667 个 GS 周期。
//   我们在每帧末把 DISPFB1 指向的矩形拷进 rgba_out_ 并置 frame_ready_。
// =============================================================================
void GS::tick(u64 ee_cycles) {
    cycles_ += ee_cycles / 2;   // GS 是 EE 的半频
    line_acc_ += ee_cycles / 2;

    const u64 cycles_per_line = GS_CLOCK / 60 / 525;   // ≈ 4681
    while (line_acc_ >= cycles_per_line) {
        line_acc_ -= cycles_per_line;
        ++current_line_;
        if (current_line_ == 480) vblank_start();
        if (current_line_ >= 525) {
            current_line_ = 0;
            vblank_end();
        }
    }
}

void GS::vblank_start() {
    in_vblank_ = true;
    vsync_pending_ = true;
    csr_ |= 1u << 3;             // VSYNC 标志
    ++probe_.vblank;
    if (ee_) { ee_->raise_interrupt(INT_VB_ON | INT_GS); ++probe_.irq_raised; }
    present_frame();
}

void GS::vblank_end() {
    in_vblank_ = false;
    csr_ &= ~(1u << 3);
    if (ee_) ee_->raise_interrupt(INT_VB_OFF);
}

void GS::present_frame() {
    // 每帧都合成画面。之前尝试用 prim_drawn_ 跳过无变化的帧，
    // 但游戏初始化阶段会清 VRAM（不经过 PRIM），跳过会导致画面永远不更新。
    ++probe_.frame_presented;
    last_present_prim_ = prim_drawn_;

    // 从 DISPLAY1 读取显示窗口大小。
    // 【兜底】BIOS 引导阶段游戏还没写 DISPLAY1/DISPFB1，寄存器是 0，
    // 若直接算会得到 1×1 的黑块。此时按标准 640×480 输出，窗口不会变小。
    const u32 dw = static_cast<u32>((display1_ >> 0) & 0xFFF);
    const u32 dh = static_cast<u32>((display1_ >> 12) & 0xFFF);
    const u32 magh = static_cast<u32>((display1_ >> 24) & 0xF);
    const u32 magv = static_cast<u32>((display1_ >> 28) & 3);
    u32 w = (dw + 1) / (magh + 1);
    u32 h = (dh + 1) / (magv + 1);
    if (display1_ == 0 || dw == 0 || dh == 0 || w < 64 || h < 64) {
        w = 640; h = 480;   // 尚未配置显示寄存器时的默认输出
    }
    w = std::max<u32>(1, std::min<u32>(1024, w));
    h = std::max<u32>(1, std::min<u32>(1024, h));

    if (w != disp_w_ || h != disp_h_) {
        disp_w_ = w; disp_h_ = h;
        rgba_out_.assign(static_cast<size_t>(w) * h * 4, 0);
    }

    const u32 fbp = static_cast<u32>(dispfb1_ & 0x1FF) * 2048;
    const u32 fbw = std::max<u32>(1, static_cast<u32>((dispfb1_ >> 16) & 0x3F)) * 64;
    const u32 psm = static_cast<u32>((dispfb1_ >> 24) & 0x3F);
    const int bpp = psm_bpp(psm);

    // 【性能】逐像素 rd32 + 函数调用太慢（640×480 每帧 30 万次）。
    // 常见格式 PSMCT32 且行宽与输出一致时，直接按行 memcpy 整块搬。
    // 用 size_t 做溢出安全的大小检查。
    const size_t total_bytes = static_cast<size_t>(fbp) + static_cast<size_t>(disp_h_) * fbw * 4;
    if (psm == PSMCT32 && fbw == disp_w_ && bpp == 32 &&
        total_bytes <= VRAM_SIZE && total_bytes > 0) {
        const size_t row_bytes = static_cast<size_t>(disp_w_) * 4;
        for (u32 y = 0; y < disp_h_; ++y) {
            std::memcpy(rgba_out_.data() + static_cast<size_t>(y) * row_bytes,
                        vram_ + fbp + static_cast<size_t>(y) * fbw * 4,
                        row_bytes);
        }
    } else {
        for (u32 y = 0; y < disp_h_; ++y) {
            for (u32 x = 0; x < disp_w_; ++x) {
                u32 off = fbp + (y * fbw + x) * bpp / 8;
                if (off + 4 > VRAM_SIZE) { off = 0; }
                u32 c;
                if (psm == PSMCT16 || psm == PSMCT16S) {
                    const u16 hv = rd16(vram_ + (off & ~1u));
                    c = ((hv & 0x1F) << 3) | (((hv >> 5) & 0x1F) << 11) |
                        (((hv >> 10) & 0x1F) << 19) | 0xFF000000u;
                } else {
                    c = rd32(vram_ + (off & ~3u));
                    if (psm == PSMCT24) c |= 0xFF000000u;
                }
                const size_t o = (static_cast<size_t>(y) * disp_w_ + x) * 4;
                if (o + 4 <= rgba_out_.size()) wr32(rgba_out_.data() + o, color_to_rgba8(c));
            }
        }
    }
    frame_ready_ = true;
    // 显存未变化时不必每帧重复搬运（prim_drawn_ 未增长 === 没人画东西）。
    // 保留首次输出，之后由 prim_drawn_ 变化触发。
    VSR_DEBUG(GS, "帧输出 %ux%u  fbp=0x%X psm=%u 图元=%llu 像素=%llu",
              disp_w_, disp_h_, fbp, psm,
              (unsigned long long)prim_drawn_, (unsigned long long)pixels_written_);
}

// =============================================================================
// §8  特权寄存器 MMIO
// =============================================================================
bool GS::priv_read32(u32 offset, u32& out) {
    switch (offset) {
    case 0x1000: out = csr_; return true;       // CSR
    case 0x1010: out = imr_; return true;       // IMR
    case 0x1040: out = busdir_; return true;    // BUSDIR
    case 0x1080: out = siglblid_; return true;  // SIGLBLID
    default: return false;
    }
}

bool GS::priv_write32(u32 offset, u32 val) {
    switch (offset) {
    case 0x1000: { // CSR：写 1 清零某些位
        if (val & (1u << 3)) { csr_ &= ~(1u << 3); siglblid_ &= ~0x80000000u; }
        return true;
    }
    case 0x1010: imr_ = val; return true;
    case 0x1040: busdir_ = val; return true;
    case 0x1080: siglblid_ = val; return true;
    default: return false;
    }
}

void GS::priv_write64(u32 offset, u64 val) {
    switch (offset) {
    case 0x00: pmode_ = val; VSR_INFO(GS, "PMODE=0x%016llX", (unsigned long long)val); break;
    case 0x10: smode1_ = val; VSR_INFO(GS, "SMODE1=0x%016llX", (unsigned long long)val); break;
    case 0x20: smode2_ = val; VSR_INFO(GS, "SMODE2=0x%016llX", (unsigned long long)val); break;
    case 0x30: srfsh_ = val; break;
    case 0x40: synch1_ = val; break;
    case 0x50: synch2_ = val; break;
    case 0x60: syncv_ = val; break;
    case 0x70: dispfb1_ = val; VSR_INFO(GS, "DISPFB1=0x%016llX", (unsigned long long)val); break;
    case 0x80: display1_ = val; VSR_INFO(GS, "DISPLAY1=0x%016llX", (unsigned long long)val); break;
    case 0x90: dispfb2_ = val; VSR_INFO(GS, "DISPFB2=0x%016llX", (unsigned long long)val); break;
    case 0xA0: display2_ = val; VSR_INFO(GS, "DISPLAY2=0x%016llX", (unsigned long long)val); break;
    case 0xB0: extbuf_ = val; break;
    case 0xC0: extdata_ = val; break;
    case 0xD0: extwrite_ = val; break;
    case 0xE0: bgcolor_ = val; VSR_INFO(GS, "BGCOLOR=0x%016llX", (unsigned long long)val); break;
    default: break;
    }
}

} // namespace vsr
