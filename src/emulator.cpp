// =============================================================================
//  VESPERA PS2 模拟器 —— 主控编排器实现
//  文件: src/emulator.cpp
// =============================================================================
#include "vsr/emulator.h"
#include "vsr/bus.h"
#include "vsr/ee.h"
#include "vsr/iop.h"
#include "vsr/vu.h"
#include "vsr/gs.h"
#include "vsr/spu2.h"
#include "vsr/cdvd.h"
#include "vsr/pad.h"
#include "vsr/memcard.h"
#include "vsr/dmac.h"
#include "vsr/sif.h"
#include "vsr/bios.h"
#include "vsr/logger.h"
#include "vsr/platform.h"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <vector>
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace vsr {

Emulator::Emulator() = default;

Emulator::~Emulator() { shutdown(); }

// =============================================================================
//  init() —— 建对象、连总线、设默认配置、准备记忆卡
// =============================================================================
bool Emulator::init(const std::string& exe_dir, const std::string& iso_arg) {
    // 1) 配置 + 日志
    cfg_.load_defaults(exe_dir);
    Logger::instance().init(cfg_.log_path, cfg_.log_level);
    VSR_INFO(General, "==============================================");
    VSR_INFO(General, " VESPERA PS2 模拟器 启动");
    VSR_INFO(General, " 程序目录: %s", cfg_.app_dir.c_str());
    VSR_INFO(General, " 数据目录: %s", cfg_.data_dir.c_str());
    VSR_INFO(General, "==============================================");

    // 2) 核心对象
    bus_  = new Bus();
    sif_  = new Sif();
    ee_   = new EE();
    iop_  = new IOP();
    vu0_  = new VU(0, bus_);
    vu1_  = new VU(1, bus_);
    gs_   = new GS();
    spu2_ = new SPU2();
    cdvd_ = new CDVD();
    pad_  = new Pad();
    mc0_  = new MemoryCard();
    mc1_  = new MemoryCard();
    dmac_ = new DMAC();
    bios_ = new BIOSLoader();

    // 3) 互相注册（顺序很重要：Bus 要有 RAM 指针，各设备要有邻居）
    bus_->attach_ee(ee_);
    bus_->attach_iop(iop_);
    bus_->attach_gs(gs_);
    bus_->attach_spu2(spu2_);
    bus_->attach_cdvd(cdvd_);
    bus_->attach_pad(pad_);
    bus_->attach_mc(mc0_);
    bus_->attach_vu0(vu0_);
    bus_->attach_vu1(vu1_);
    bus_->attach_dmac(dmac_);
    bus_->attach_sif(sif_);

    ee_->init(bus_, vu0_, vu1_, dmac_);
    iop_->init(bus_, sif_, cdvd_, spu2_, pad_, mc0_);
    vu0_->init(ee_, gs_);
    vu1_->init(ee_, gs_);
    gs_->init(ee_);
    spu2_->init();
    cdvd_->init(sif_, iop_);
    pad_->reset();
    dmac_->init(bus_, ee_, vu0_, vu1_, gs_, sif_);
    sif_->reset();
    // 快速启动/兼容模式：给 SIF 一个“已就绪”的初始握手状态，减少游戏卡在同步等待
    sif_->set_mscom(0x00010000u);
    sif_->set_smcom(0x00010000u);

    cfg_.enable_render = true;
    gs_->enable_render = cfg_.enable_render;

    // 4) 记忆卡（自动创建，开箱即用）
    mc0_->load(cfg_.memcard0_path, 8);
    mc1_->load(cfg_.memcard1_path, 8);

    // 4b) 键位映射（首次启动自动生成 data\keymap.ini，之后可在 GUI 里改）
    pad_->reset_defaults();
    pad_->load_mapping(cfg_.data_dir + "keymap.ini");

    // 启用 PC 热点采样（诊断游戏卡在哪）
    ee_->enable_pc_sampling(true);

    // 4c) 金手指：装回上次导入的 .pnach（开关状态记在 data\cheats\enabled.txt）
    auto_load_cheats();

    // 5) ISO（命令行 / 双击 / 拖放）
    if (!iso_arg.empty()) iso_path_ = iso_arg;

    audio_scratch_.assign(AUDIO_SAMPLES_PER_FRAME * 2, 0);
    fps_t0_ = std::chrono::steady_clock::now();
    VSR_INFO(General, "所有硬件模块初始化完成");
    return true;
}

// =============================================================================
//  load_bios()
// =============================================================================
bool Emulator::load_bios() {
    if (!cfg_.find_bios()) {
        VSR_ERROR(BIOS, "缺少 BIOS，无法启动。把 PS2 BIOS 放到 %s",
                  cfg_.bios_dir.c_str());
        return false;
    }
    return bios_->load(cfg_.bios_path, bus_, ee_, iop_);
}

// =============================================================================
//  mount_iso()
// =============================================================================
bool Emulator::mount_iso(const std::string& iso_path) {
    if (!cdvd_->mount(iso_path)) {
        VSR_ERROR(CDVD, "ISO 装载失败: %s", iso_path.c_str());
        return false;
    }
    iso_path_ = iso_path;
    // 注意：快速启动不在这里做 —— 此时 BIOS 可能还没加载（loaded()==false）。
    // 统一挪到 start() 里，等 BIOS 与 ISO 都就绪后再改写 PC。

    return true;
}

// =============================================================================
//  fast_boot() —— 快速启动：BIOS 与 ISO 就绪后，载入游戏 ELF 并改写 EE 的 PC
//  返回 true 表示已接管（EE 将从 ELF 入口开始执行，不经过 BIOS 引导）。
// =============================================================================
bool Emulator::fast_boot() {
    if (!cfg_.fast_boot) return false;
    if (!bios_ || !bios_->loaded()) return false;
    if (!cdvd_ || !cdvd_->mounted()) return false;

    auto& iso = const_cast<ISOFileSystem&>(cdvd_->fs());
    if (!bios_->fast_boot_elf(iso, ee_, bus_)) {
        VSR_WARN(BIOS, "快速启动失败，交由 BIOS 正常引导");
        return false;
    }
    VSR_INFO(BIOS, "快速启动生效: EE 已跳到游戏 ELF 入口");

    // Bring the IOP side up: the guest's init chain expects the standard IOP
    // services (sifman / threadman / fileio / cdvdman ...) to already exist.
    // The boot package for those lives in IOPRP300.IMG on the disc; map it into
    // IOP RAM here so later rounds can start them as threads.
    if (iop_) {
        const u32 mods = iop_->load_boot_modules(iso);
        VSR_INFO(IOP, "IOP boot package: %u module(s) resident", mods);
    }
    cheats_applied_once_ = false;    // 重新装载后立刻重写一次作弊值
    reapply_cheats();
    return true;
}

// =============================================================================
//  运行控制
// =============================================================================
bool Emulator::start() {
    if (running_.load()) return true;
    if (!bios_->loaded()) {
        if (!load_bios()) return false;
    }
    if (!iso_path_.empty() && !cdvd_->mounted()) mount_iso(iso_path_);

    // ---- 快速启动：BIOS 与 ISO 都就绪后，直接把游戏 ELF 载入并改写 EE 的 PC ----
    // 这一步必须在 BIOS 加载之后（之前 mount_iso 时 BIOS 还没载入，条件不成立），
    // 否则 EE 会一直在 BIOS 里空转（这正是黑屏的根因）。
    fast_boot();

    stop_requested_ = false;
    paused_ = false;
    running_ = true;
    thread_ = std::thread(&Emulator::thread_main, this);
    VSR_INFO(General, "仿真线程启动");
    return true;
}

void Emulator::pause()  { paused_ = true; }
void Emulator::resume() { paused_ = false; }

void Emulator::stop() {
    if (!running_.load()) return;
    stop_requested_ = true;
    running_ = false;
    paused_ = false;
    if (thread_.joinable()) thread_.join();
    VSR_INFO(General, "仿真线程停止, 共渲染 %llu 帧", (unsigned long long)frame_count_);
}

void Emulator::thread_main() {
    VSR_INFO(General, "仿真循环开始 (NTSC 60Hz, EE:IOP=8:1, 帧节流开启)");
    frame_deadline_ = std::chrono::steady_clock::now();
    while (!stop_requested_.load()) {
        if (paused_.load()) { std::this_thread::sleep_for(std::chrono::milliseconds(8)); continue; }

        // ---- 60Hz 帧节流 ----
        const auto before = std::chrono::steady_clock::now();
        if (before < frame_deadline_) {
            std::this_thread::sleep_until(frame_deadline_);
        }
        const u64 frame_period_us = cfg_.pal_mode ? 20000u : 16667u;
        frame_deadline_ = std::chrono::steady_clock::now() + std::chrono::microseconds(frame_period_us);

        run_frame();
    }
    VSR_INFO(General, "仿真循环结束");
}

// =============================================================================
//  run_frame() —— 核心：推进一帧的所有硬件时序
// =============================================================================
void Emulator::run_frame() {
    const u64 ee_cycles = cfg_.pal_mode ? EE_CYCLES_PER_FRAME_PAL
                                        : EE_CYCLES_PER_FRAME_NTSC;
    const u64 iop_cycles = ee_cycles / 8;

    // 0) 金手指：每帧开头把作弊值写回 EE 主内存（一直生效）
    reapply_cheats();

    // 1) EE 主 CPU + IOP 交织推进（8 分片）
    // Split the frame into VBlank-sized chunks and latch INTC bit 2 at every
    // chunk boundary. Guest code (Nexus) waits for vsync by writing 4 to
    // I_STAT (write-1-to-clear) and then polling bit 2; with a single
    // raise-per-frame the bit is cleared again long before the guest reaches
    // the poll, so it spins for the whole frame budget and never advances.
    //
    // EE and IOP must also be interleaved at this granularity: the guest's
    // blocking sceSifBindRpc / sceSifCallRpc only waits for a short timeout
    // (the ~4.3M iteration delay loop at EE 0x2C7A80, far less than one
    // frame). When the IOP side ran once at the end of the frame, every reply
    // landed after the wait had already given up -> Bind timed out forever and
    // the guest never left its RPC init loop. One eighth of a frame (~2 ms) is
    // close enough to real SIF DMA latency for the reply to be visible.
    {
        constexpr int kVblChunks = 8;
        const u64 chunk = ee_cycles / kVblChunks;
        const u64 iop_chunk = iop_cycles / kVblChunks;
        for (int c = 0; c < kVblChunks; ++c) {
            if (c > 0) ee_->raise_interrupt(0x4u);   // INTC bit 2 (vsync / GS)
            ee_->run(c == 0 ? ee_cycles - chunk * (kVblChunks - 1) : chunk);

            // IOP 子系统（帧内等比例切片）
            if (iop_chunk) iop_->run(iop_chunk);

            // 处理 IOP 侧 SIF RPC（兼容模式：快速响应 EE 的模块请求）
            // 兼容桩下 IOP 不会自己消费 FIFO，这里高频轮询直到 fifo1 空，
            // 否则 EE 发出的 RPC 请求会永远得不到响应 -> 游戏死等 -> 黑屏。
            int rpc_processed = 0;
            for (int r = 0; r < 64; ++r) {
                if (!iop_->sif_process_rpc()) break;
                ++rpc_processed;
            }
            // IOP 处理完 RPC 后需要 SignalSema 唤醒 EE 的等待线程。
            // 兼容桩没有真实 IOP RPC 服务端发信号，这里在 EE 侧代劳。
            if (rpc_processed > 0 && ee_) ee_->signal_rpc_semas();
        }
    }

    // 3) VU0 / VU1（若微程序在运行，给等量周期）
    if (cfg_.enable_vu) {
        if (vu0_->running()) vu0_->run(ee_cycles / 2);
        if (vu1_->running()) vu1_->run(ee_cycles / 2);
    }

    // 4) GS 的 CRT 时序（内部按半频处理）
    gs_->tick(ee_cycles);

    // 5) CDVD 机械延迟
    cdvd_->tick(iop_cycles);

    // 6) DMAC 等效周期结算
    dmac_->tick(ee_cycles);

    // 7) SPU2 生成一帧的音频样本（由 GUI 音频线程通过 pull_audio 取走）
    if (cfg_.enable_audio) {
        spu2_->generate(AUDIO_SAMPLES_PER_FRAME);
    }

    // 8) 帧回调（把 GS 的画面交给 GUI）
    dispatch_frame();

    // 9) FPS 统计（真实帧率：窗口内帧数 / 窗口时长，绝不拿累计帧数除）
    ++frame_count_;
    ++fps_frames_;
    const auto now = std::chrono::steady_clock::now();
    const double dt = std::chrono::duration<double>(now - fps_t0_).count();
    if (dt >= 0.5) {
        fps_ = static_cast<double>(fps_frames_) / dt;   // 真实帧率
        fps_frames_ = 0;
        fps_t0_ = now;
        VSR_INFO(General, "FPS=%.1f  EE周期=%llu  指令=%llu  IOP指令=%llu",
                 fps_, (unsigned long long)ee_->cycles(),
                 (unsigned long long)ee_->stats().instructions,
                 (unsigned long long)iop_->instructions());
    }
}

// -----------------------------------------------------------------------------
// dispatch_frame() —— 把 GS 的 RGBA 缓冲交给 GUI
// -----------------------------------------------------------------------------
void Emulator::dispatch_frame() {
    if (!gs_->frame_ready()) return;
    gs_->consume_frame();
    FrameCallback cb;
    {
        std::lock_guard<std::mutex> lk(cb_mutex_);
        cb = frame_cb_;
    }
    if (cb) {
        // 拷贝一份，避免 GUI 线程正在用时被下一帧覆盖
        std::vector<u8> copy = gs_->framebuffer_rgba();
        cb(copy, gs_->display_width(), gs_->display_height());
    }
}

// -----------------------------------------------------------------------------
// pull_audio() —— GUI 的 waveOut 回调线程主动来取样本
// -----------------------------------------------------------------------------
u32 Emulator::pull_audio(s16* dst, u32 max_samples) {
    return spu2_ ? spu2_->drain(dst, max_samples) : 0;
}

void Emulator::key_down(u32 vk) { if (pad_) pad_->key_down(vk); }
void Emulator::key_up(u32 vk)   { if (pad_) pad_->key_up(vk); }

std::string Emulator::status_line() const {
    char b[512];
    std::snprintf(b, sizeof(b),
        "VESPERA | %s | FPS %.1f | 帧 %llu | EE %llu insn | IOP %llu insn | %s",
        running_.load() ? (paused_.load() ? "暂停" : "运行中") : "已停止",
        fps_, (unsigned long long)frame_count_,
        (unsigned long long)(ee_ ? ee_->stats().instructions : 0),
        (unsigned long long)(iop_ ? iop_->instructions() : 0),
        iso_path_.empty() ? "无光盘" : iso_path_.c_str());
    return b;
}

// =============================================================================
//  记忆卡镜像导入 / 导出
//    A game save found online is almost always a raw 8 MB card image
//    (.ps2 / .mc2 / .mcd). We simply swap it in as the backing store of
//    card 0 (or 1), keeping the previous file as <card>.bak.
// =============================================================================

// Size of a file in bytes, or -1 when it cannot be opened.
static long long file_size_of(const std::string& path) {
    std::FILE* f = fopen_utf8(path, "rb");
    if (!f) return -1;
    if (std::fseek(f, 0, SEEK_END) != 0) { std::fclose(f); return -1; }
    const long sz = std::ftell(f);
    std::fclose(f);
    return static_cast<long long>(sz);
}

// Straight byte copy (no Win32 dependency, works with UTF-8 paths).
static bool copy_file_bytes(const std::string& src, const std::string& dst, std::string* err) {
    std::FILE* in = fopen_utf8(src, "rb");
    if (!in) { if (err) *err = "打不开源文件"; return false; }
    std::FILE* out = fopen_utf8(dst, "wb");
    if (!out) { std::fclose(in); if (err) *err = "无法写入目标文件"; return false; }
    std::vector<u8> buf(1u << 20);
    bool ok = true;
    for (;;) {
        const size_t n = std::fread(buf.data(), 1, buf.size(), in);
        if (n == 0) break;
        if (std::fwrite(buf.data(), 1, n, out) != n) { ok = false; break; }
    }
    std::fflush(out);
    std::fclose(out);
    std::fclose(in);
    if (!ok && err) *err = "写入目标文件失败";
    return ok;
}

std::string Emulator::memcard_path(int slot) const {
    const MemoryCard* mc = (slot == 1) ? mc1_ : mc0_;
    return mc ? mc->path() : std::string();
}

bool Emulator::import_memcard(int slot, const std::string& src, std::string* err) {
    MemoryCard* mc = (slot == 1) ? mc1_ : mc0_;
    if (!mc) { if (err) *err = "记忆卡未初始化"; return false; }

    const long long sz = file_size_of(src);
    if (sz < 0) { if (err) *err = "打不开这个文件"; return false; }
    if (sz != static_cast<long long>(mc->size_bytes())) {
        if (err) *err = "文件大小不是 8 MB，不是记忆卡镜像";
        return false;
    }

    // Only a real card image starts with the Sony magic.
    char magic[29] = {0};
    {
        std::FILE* f = fopen_utf8(src, "rb");
        if (!f) { if (err) *err = "打不开这个文件"; return false; }
        const size_t n = std::fread(magic, 1, 28, f);
        std::fclose(f);
        if (n < 28) { if (err) *err = "文件不完整"; return false; }
    }
    const bool has_magic = (std::memcmp(magic, "Sony PS2 Memory Card Format", 27) == 0);

    const bool was_running = running();
    if (was_running) stop();

    const std::string dst = mc->path();   // 记住路径（close 会清空）
    mc->save();
    mc->close();

    // 旧卡留一份 .bak，导错了还能回去
    std::string dummy;
    if (!copy_file_bytes(dst, dst + ".bak", &dummy)) {
        VSR_WARN(MEMCARD, "旧记忆卡备份失败: %s", dummy.c_str());
    }

    std::string e2;
    bool ok = copy_file_bytes(src, dst, &e2);
    if (ok) {
        ok = mc->load(dst);
        if (!ok) e2 = "导入后无法重新打开记忆卡";
    }
    if (!ok) {
        // 回滚到备份
        std::string e3;
        if (copy_file_bytes(dst + ".bak", dst, &e3)) mc->load(dst);
        if (err) *err = e2;
    }

    if (was_running) start();
    VSR_INFO(MEMCARD, "导入记忆卡: %s -> %s (%s)", src.c_str(), dst.c_str(),
             ok ? (has_magic ? "OK" : "OK, 无标准魔数") : "失败");
    if (ok && !has_magic) {
        VSR_WARN(MEMCARD, "导入的镜像是 8MB 但没有 PS2 记忆卡魔数，游戏可能读不到存档");
    }
    return ok;
}

bool Emulator::export_memcard(int slot, const std::string& dst, std::string* err) {
    MemoryCard* mc = (slot == 1) ? mc1_ : mc0_;
    if (!mc) { if (err) *err = "记忆卡未初始化"; return false; }
    const std::string src = mc->path();
    if (src.empty()) { if (err) *err = "记忆卡还没有文件"; return false; }
    mc->save();                     // 先把未落盘的扇区刷出去
    if (!copy_file_bytes(src, dst, err)) return false;
    VSR_INFO(MEMCARD, "导出记忆卡: %s -> %s", src.c_str(), dst.c_str());
    return true;
}

// =============================================================================
//  金手指（.pnach 作弊码）
// =============================================================================
static void write_text_file(const std::string& path, const std::string& text) {
    std::FILE* f = fopen_utf8(path, "wb");
    if (!f) return;
    std::fwrite(text.data(), 1, text.size(), f);
    std::fclose(f);
}

void Emulator::reapply_cheats() {
    if (!cheats_on_ || cheats_.empty() || !ee_) return;
    const CheatApplyResult r = cheats_.apply(*ee_);
    if (!cheats_applied_once_) {
        cheats_applied_once_ = true;
        VSR_INFO(CHEATS, "金手指生效: 文件=%s 条数=%u 写入=%u 跳过=%u 回读不符=%u",
                 cheats_.path().c_str(), static_cast<unsigned>(cheats_.total()),
                 r.written, r.skipped, r.mismatch);
    }
}

bool Emulator::import_cheats(const std::string& src, std::string* err) {
    Cheats probe;
    if (!probe.load_pnach(src, err)) return false;

    // 拷进 data\cheats\ 方便下次自动装回
    const std::string dir = cheats_dir();
    create_dir_utf8(dir);
    std::string name = src;
    const size_t slash = name.find_last_of("\\/");
    if (slash != std::string::npos) name = name.substr(slash + 1);
    if (name.empty()) name = "imported.pnach";
    const std::string dst = dir + name;

    std::string e2;
    if (!copy_file_bytes(src, dst, &e2)) {
        if (err) *err = e2;
        return false;
    }
    if (!cheats_.load_pnach(dst, err)) {
        if (err) *err = "复制后读取失败";
        return false;
    }
    cheats_on_ = true;
    cheats_applied_once_ = false;
    write_text_file(dir + "enabled.txt", "1\n");
    reapply_cheats();
    VSR_INFO(CHEATS, "已导入金手指: %s (%u 条)", dst.c_str(),
             static_cast<unsigned>(cheats_.total()));
    return true;
}

void Emulator::auto_load_cheats() {
    const std::string dir = cheats_dir();
    create_dir_utf8(dir);

    int flag = -1;   // -1 = 没有标记文件
    {
        std::FILE* f = fopen_utf8(dir + "enabled.txt", "rb");
        if (f) {
            char c = 0;
            if (std::fread(&c, 1, 1, f) == 1) flag = (c == '1') ? 1 : 0;
            std::fclose(f);
        }
    }

    const std::vector<std::string> files = list_files_utf8(dir, ".pnach");
    if (files.empty()) return;

    std::string err;
    if (!cheats_.load_pnach(files.front(), &err)) {
        VSR_WARN(CHEATS, "自动装回金手指失败: %s (%s)", files.front().c_str(), err.c_str());
        return;
    }
    cheats_on_ = (flag != 0);        // 有文件且没被关掉就默认开
    cheats_applied_once_ = false;
    VSR_INFO(CHEATS, "自动装回金手指: %s 条数=%u 开关=%s",
             files.front().c_str(), static_cast<unsigned>(cheats_.total()),
             cheats_on_ ? "开" : "关");
}

void Emulator::set_cheats_enabled(bool on) {
    cheats_on_ = on;
    cheats_applied_once_ = false;
    create_dir_utf8(cheats_dir());
    write_text_file(cheats_dir() + "enabled.txt", on ? "1\n" : "0\n");
    VSR_INFO(CHEATS, "金手指开关: %s (条数=%u)", on ? "开" : "关",
             static_cast<unsigned>(cheats_.total()));
    if (on) reapply_cheats();
}

void Emulator::clear_cheats() {
    cheats_.clear();
    cheats_on_ = false;
    cheats_applied_once_ = false;
    write_text_file(cheats_dir() + "enabled.txt", "0\n");
    VSR_INFO(CHEATS, "金手指已清空");
}

// =============================================================================
//  shutdown()
// =============================================================================
void Emulator::shutdown() {
    stop();
    if (mc0_) mc0_->save();
    if (mc1_) mc1_->save();
    // 按“依赖倒序”释放
    delete bios_;    bios_   = nullptr;
    delete dmac_;    dmac_   = nullptr;
    delete mc1_;     mc1_    = nullptr;
    delete mc0_;     mc0_    = nullptr;
    delete pad_;     pad_    = nullptr;
    delete cdvd_;    cdvd_   = nullptr;
    delete spu2_;    spu2_   = nullptr;
    delete gs_;      gs_     = nullptr;
    delete vu1_;     vu1_    = nullptr;
    delete vu0_;     vu0_    = nullptr;
    delete iop_;     iop_    = nullptr;
    delete ee_;      ee_     = nullptr;
    delete sif_;     sif_    = nullptr;
    delete bus_;     bus_    = nullptr;
    Logger::instance().shutdown();
}

} // namespace vsr
