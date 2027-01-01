// =============================================================================
//  VESPERA PS2 模拟器 —— ISO9660 解析实现
//  文件: src/isofs.cpp
// =============================================================================
#include "vsr/isofs.h"
#include "vsr/platform.h"
#include "vsr/logger.h"
#include <cstring>
#include <algorithm>

namespace vsr {

// -----------------------------------------------------------------------------
// 规范化路径：全部大写、统一反斜杠、去掉 ";1" 版本后缀、去掉前后空白
// -----------------------------------------------------------------------------
std::string ISOFileSystem::normalize(std::string s) {
    for (char& c : s) {
        if (c == '\\') c = '/';
        else if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
    }
    // 去掉 ;1
    const size_t semi = s.find(';');
    if (semi != std::string::npos) s = s.substr(0, semi);
    // 去掉前导 '/'
    while (!s.empty() && s.front() == '/') s.erase(s.begin());
    // 去掉尾部空白
    while (!s.empty() && (s.back() == ' ' || s.back() == '\0')) s.pop_back();
    return s;
}

void ISOFileSystem::close() {
    if (fp_) { std::fclose(fp_); fp_ = nullptr; }
    entries_.clear();
    index_.clear();
    path_.clear();
    error_.clear();
    volume_sectors_ = 0;
}

bool ISOFileSystem::open(const std::string& iso_path) {
    close();
    path_ = iso_path;
    fp_ = fopen_utf8(iso_path, "rb");
    if (!fp_) {
        error_ = "无法打开 ISO 文件: " + iso_path;
        VSR_ERROR(ISOFS, "%s", error_.c_str());
        return false;
    }
    if (!detect_sector_size()) {
        error_ = "不是有效的 ISO9660 镜像（找不到 CD001 卷描述符）";
        VSR_ERROR(ISOFS, "%s", error_.c_str());
        close();
        return false;
    }
    if (!parse_pvd()) {
        error_ = "无法解析主卷描述符 (PVD)";
        VSR_ERROR(ISOFS, "%s", error_.c_str());
        close();
        return false;
    }
    parse_dir(root_lba_, root_size_, "", 0);
    VSR_INFO(ISOFS, "ISO 打开成功: 卷标='%s' 扇区=%u 目录项=%zu",
             volume_id_.c_str(), sector_size_, entries_.size());
    return true;
}

// -----------------------------------------------------------------------------
// 探测扇区大小：PVD 固定在第 16 个扇区，标志是 "CD001"。
// 常见物理扇区：2048 (MODE1)、2352 (MODE2 Form1/2 raw)、2336、2324。
// 用户数据偏移：2048 -> 0，2352 -> 16(Mode2 头 24 里取 16)，2336 -> 8，2324 -> 8。
// -----------------------------------------------------------------------------
bool ISOFileSystem::detect_sector_size() {
    static const u32 sizes[]  = { 2048, 2352, 2336, 2324 };
    static const u32 offsets[]= { 0,    24,   16,   8   };
    u8 buf[4096];

    for (int i = 0; i < 4; ++i) {
        const u32 ss = sizes[i];
        const u64 off = static_cast<u64>(16) * ss + offsets[i];
        std::fseek(fp_, static_cast<long>(off), SEEK_SET);
        if (std::fread(buf, 1, 8, fp_) != 8) continue;
        // 卷描述符：type(1)=1, id(5)="CD001", version(1)=1
        if (buf[0] == 1 && std::memcmp(buf + 1, "CD001", 5) == 0) {
            sector_size_ = ss;
            data_offset_ = offsets[i];
            VSR_INFO(ISOFS, "探测到扇区大小=%u 用户数据偏移=%u", ss, offsets[i]);
            return true;
        }
        // 有些镜像前面有 16 个空扇区的偏移或由 CDVD 从 LBA0 开始
    }
    // 兜底：全盘扫前 64KB 找 "CD001"
    std::fseek(fp_, 0, SEEK_SET);
    const size_t n = std::fread(buf, 1, sizeof(buf), fp_);
    for (size_t p = 0; p + 6 < n; ++p) {
        if (buf[p] == 1 && std::memcmp(buf + p + 1, "CD001", 5) == 0) {
            // 反推：p 应该在 16*ss + off 处
            for (int i = 0; i < 4; ++i) {
                if (p == static_cast<size_t>(16) * sizes[i] + offsets[i]) {
                    sector_size_ = sizes[i]; data_offset_ = offsets[i];
                    VSR_INFO(ISOFS, "扫描兜底命中: 扇区=%u 偏移=%u", sizes[i], offsets[i]);
                    return true;
                }
            }
        }
    }
    return false;
}

bool ISOFileSystem::read_raw_sector(u32 lba, u8* buf) const {
    if (!fp_) return false;
    const u64 off = static_cast<u64>(lba) * sector_size_;
    if (std::fseek(fp_, static_cast<long>(off), SEEK_SET) != 0) return false;
    return std::fread(buf, 1, sector_size_, fp_) == sector_size_;
}

bool ISOFileSystem::parse_pvd() {
    u8 raw[4096];
    if (!read_raw_sector(16, raw)) return false;
    const u8* p = raw + data_offset_;
    if (p[0] != 1 || std::memcmp(p + 1, "CD001", 5) != 0) return false;

    system_id_  = std::string(reinterpret_cast<const char*>(p + 8), 32);
    volume_id_  = std::string(reinterpret_cast<const char*>(p + 40), 32);
    publisher_  = std::string(reinterpret_cast<const char*>(p + 318), 128);
    auto trim = [](std::string& s) {
        while (!s.empty() && (s.back() == ' ' || s.back() == '\0' || s.back() == '\r')) s.pop_back();
    };
    trim(system_id_); trim(volume_id_); trim(publisher_);

    // PVD 的目录记录：偏移 156，长度 34 字节（根记录）
    const u8* r = p + 156;
    root_lba_  = rd32(r + 2);           // extent LBA (little endian)
    root_size_ = rd32(r + 10);          // data length
    volume_sectors_ = rd32(p + 80);     // volume space size

    VSR_INFO(ISOFS, "PVD: 系统='%s' 卷标='%s' 根LBA=%u 根大小=%u 卷扇区=%u",
             system_id_.c_str(), volume_id_.c_str(), root_lba_, root_size_, volume_sectors_);
    return root_lba_ != 0 || root_size_ != 0;
}

// -----------------------------------------------------------------------------
// 目录记录格式（ISO9660）：
//   +0 长度(1)  +1 扩展属性长度(1)  +2..5 extent LBA(4 LE)  +6..9 LBA BE
//   +10..13 数据长度 LE  +14..17 BE  +18..24 时间(7)
//   +25 文件标志(1) bit1=目录  +26.. 文件标识长度(1) + 名字
// -----------------------------------------------------------------------------
void ISOFileSystem::parse_dir(u32 lba, u32 size, const std::string& prefix, int depth) {
    if (depth > 8 || size > 16u * 1024 * 1024) return;   // 防坏镜像死循环
    const u32 sectors = (size + 2047) / 2048;
    std::vector<u8> buf(static_cast<size_t>(sectors) * 2048, 0);
    read_sectors(lba, sectors, buf.data());

    u32 off = 0;
    while (off + 33 <= buf.size()) {
        const u8 len = buf[off];
        if (len == 0) {
            // 填充到下一个 2048 边界
            off = (off + 2047) & ~2047u;
            continue;
        }
        if (off + len > buf.size()) break;

        const u32 reclba  = rd32(buf.data() + off + 2);
        const u32 recsize = rd32(buf.data() + off + 10);
        const u8  flags   = buf[off + 25];
        const u8  namelen = buf[off + 32];
        std::string name(reinterpret_cast<const char*>(buf.data() + off + 33), namelen);

        // 跳过 "." 和 ".."
        if (name != std::string(1, '\0') && name != std::string(1, '\1') && !name.empty()) {
            ISOFileEntry e;
            e.name      = name;
            e.full_path = prefix.empty() ? normalize(name) : (prefix + "/" + normalize(name));
            e.lba       = reclba;
            e.size      = recsize;
            e.is_dir    = (flags & 2) != 0;
            index_[e.full_path] = static_cast<u32>(entries_.size());
            entries_.push_back(e);

            if (e.is_dir && depth < 8)
                parse_dir(reclba, recsize, e.full_path, depth + 1);
        }
        off += len;
    }
}

bool ISOFileSystem::find(const std::string& path, ISOFileEntry& out) const {
    const std::string key = normalize(path);
    auto it = index_.find(key);
    if (it != index_.end()) { out = entries_[it->second]; return true; }

    // 兜底：按文件名匹配（有些镜像路径层级不一致）
    for (const auto& e : entries_) {
        if (normalize(e.name) == key) { out = e; return true; }
    }
    return false;
}

u32 ISOFileSystem::read_sectors(u32 lba, u32 count, u8* dst) const {
    if (!fp_) return 0;
    u32 done = 0;
    u8 raw[4096];
    for (u32 i = 0; i < count; ++i) {
        if (!read_raw_sector(lba + i, raw)) break;
        std::memcpy(dst + static_cast<size_t>(i) * 2048, raw + data_offset_, 2048);
        ++done;
    }
    return done * 2048;   // 返回字节数
}

u32 ISOFileSystem::read_file(const std::string& path, u8* dst, u32 buf_size) const {
    ISOFileEntry e;
    if (!find(path, e) || e.is_dir) return 0;
    const u32 want = std::min<u32>(buf_size, e.size);
    if (want == 0) return 0;
    const u32 sectors = (want + 2047) / 2048;
    // 用一个临时缓冲（避免越界写），再裁到 want
    std::vector<u8> tmp(static_cast<size_t>(sectors) * 2048, 0);
    read_sectors(e.lba, sectors, tmp.data());
    std::memcpy(dst, tmp.data(), want);
    return want;
}

// -----------------------------------------------------------------------------
// 找启动 ELF：读 SYSTEM.CNF，解析 "BOOT2 = cdrom0:\SLUS_XXX.XX;1"
// -----------------------------------------------------------------------------
bool ISOFileSystem::find_boot_elf(std::string& out_path) const {
    u8 cnf[4096] = {0};
    const u32 n = read_file("SYSTEM.CNF", cnf, sizeof(cnf) - 1);
    if (n == 0) return false;
    cnf[n] = 0;
    std::string text(reinterpret_cast<char*>(cnf), n);
    // 找 "BOOT2" 或 "BOOT"
    auto find_key = [&](const char* key) -> std::string {
        const size_t p = text.find(key);
        if (p == std::string::npos) return {};
        const size_t eq = text.find('=', p);
        if (eq == std::string::npos) return {};
        std::string v = text.substr(eq + 1);
        // 截到行尾
        const size_t nl = v.find_first_of("\r\n");
        if (nl != std::string::npos) v = v.substr(0, nl);
        // 去掉空白
        while (!v.empty() && (v.front() == ' ' || v.front() == '\t')) v.erase(v.begin());
        while (!v.empty() && (v.back() == ' ' || v.back() == '\t')) v.pop_back();
        // 去掉 cdrom0: 前缀
        if (v.rfind("cdrom0:", 0) == 0) v = v.substr(7);
        return normalize(v);
    };
    std::string boot = find_key("BOOT2");
    if (boot.empty()) boot = find_key("BOOT");
    if (boot.empty()) return false;

    ISOFileEntry e;
    if (find(boot, e)) { out_path = boot; return true; }
    // 有些 CNF 写的是小写或带 ";1"，find 内部已 normalize，再试一次
    if (find(e.name, e)) { out_path = e.full_path; return true; }
    out_path = boot;
    return true;   // 交给调用方按需处理
}

} // namespace vsr
