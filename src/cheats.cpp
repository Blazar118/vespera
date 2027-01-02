// =============================================================================
//  VESPERA PS2 模拟器 —— 金手指（作弊码）实现
//  文件: src/cheats.cpp
// =============================================================================
#include "vsr/cheats.h"
#include "vsr/ee.h"
#include "vsr/platform.h"
#include "vsr/logger.h"
#include <cstdio>
#include <cstring>
#include <cstdlib>

namespace vsr {

namespace {

std::string trim(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return s.substr(a, b - a);
}

// Parse a hex string ("000F423F") into a value; false on bad digits.
bool parse_hex(const std::string& s, u64& out) {
    if (s.empty() || s.size() > 16) return false;
    u64 v = 0;
    for (char c : s) {
        int d;
        if (c >= '0' && c <= '9')      d = c - '0';
        else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
        else return false;
        v = (v << 4) | static_cast<u64>(d);
    }
    out = v;
    return true;
}

void split_csv(const std::string& line, std::vector<std::string>& out) {
    out.clear();
    std::string cur;
    for (char c : line) {
        if (c == ',') { out.push_back(trim(cur)); cur.clear(); }
        else cur.push_back(c);
    }
    out.push_back(trim(cur));
}

} // namespace

bool Cheats::load_pnach(const std::string& path, std::string* err) {
    entries_.clear();
    path_.clear();
    title_.clear();

    std::FILE* f = fopen_utf8(path, "rb");
    if (!f) { if (err) *err = "打不开这个文件"; return false; }

    std::string text;
    char buf[4096];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0) text.append(buf, n);
    std::fclose(f);

    // strip UTF-8 BOM
    if (text.size() >= 3 && static_cast<unsigned char>(text[0]) == 0xEF &&
        static_cast<unsigned char>(text[1]) == 0xBB &&
        static_cast<unsigned char>(text[2]) == 0xBF) {
        text.erase(0, 3);
    }

    std::string section;
    u32 bad_lines = 0, unsupported = 0;
    std::vector<std::string> parts;

    size_t pos = 0;
    while (pos <= text.size()) {
        size_t nl = text.find('\n', pos);
        if (nl == std::string::npos) nl = text.size();
        const std::string raw = text.substr(pos, nl - pos);
        pos = nl + 1;

        const std::string line = trim(raw);
        if (line.empty()) continue;
        if (line[0] == ';') continue;
        if (line.size() >= 2 && line[0] == '/' && line[1] == '/') continue;

        if (line.compare(0, 9, "gametitle") == 0) {
            const size_t eq = line.find('=');
            if (eq != std::string::npos) title_ = trim(line.substr(eq + 1));
            continue;
        }
        if (line[0] == '[') {          // [section name]
            const size_t close = line.find(']');
            section = (close == std::string::npos) ? line.substr(1) : line.substr(1, close - 1);
            section = trim(section);
            continue;
        }
        if (line.compare(0, 5, "patch") != 0) continue;   // unknown key

        split_csv(line, parts);
        // patch=<place>,<cpu>,<addr>,<type>,<value>
        if (parts.size() < 5) { ++bad_lines; continue; }

        const std::string& cpu  = parts[1];
        const std::string& atxt = parts[2];
        const std::string& type = parts[3];
        const std::string& vtxt = parts[4];

        if (cpu != "EE") { ++unsupported; continue; }     // IOP codes not handled

        CheatEntry e;
        e.section = section;

        u64 addr64 = 0;
        if (!parse_hex(atxt, addr64)) { ++bad_lines; continue; }
        e.addr = static_cast<u32>(addr64);

        if (type == "byte")       e.size = 1;
        else if (type == "short") e.size = 2;
        else if (type == "word")  e.size = 4;
        else if (type == "dword") e.size = 8;
        else { ++unsupported; continue; }                  // extended / double / joker

        u64 val = 0;
        if (!parse_hex(vtxt, val)) { ++bad_lines; continue; }
        e.value = val;
        entries_.push_back(e);
    }

    path_ = path;
    VSR_INFO(CHEATS, "读入金手指: %s  条数=%u  跳过=%u  坏行=%u",
             path.c_str(), static_cast<unsigned>(entries_.size()), unsupported, bad_lines);

    if (entries_.empty()) {
        if (err) *err = unsupported ? "这个文件只有条件码/IOP码，暂不支持"
                                    : "文件里没有可用的 patch= 行";
        return false;
    }
    return true;
}

void Cheats::clear() {
    entries_.clear();
    path_.clear();
    title_.clear();
}

CheatApplyResult Cheats::apply(EE& ee) const {
    CheatApplyResult r;
    u8* ram = ee.ram();
    const u32 ram_size = ee.ram_size();
    if (!ram || ram_size == 0) return r;

    for (const CheatEntry& e : entries_) {
        const u32 phys = e.addr & 0x1FFFFFFFu;
        if (static_cast<u64>(phys) + e.size > ram_size) { ++r.skipped; continue; }

        for (u8 i = 0; i < e.size; ++i) {
            ram[phys + i] = static_cast<u8>((e.value >> (8 * i)) & 0xFF);
        }
        ++r.written;

        // read back and compare
        u64 got = 0;
        for (u8 i = 0; i < e.size; ++i) got |= static_cast<u64>(ram[phys + i]) << (8 * i);
        const u64 mask = (e.size >= 8) ? ~0ull : ((1ull << (8 * e.size)) - 1ull);
        if (got != (e.value & mask)) ++r.mismatch;
    }
    return r;
}

} // namespace vsr
