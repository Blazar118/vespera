// =============================================================================
//  VESPERA PS2 模拟器 —— 金手指（作弊码）
//  文件: include/vsr/cheats.h
//
//  支持 PCSX2 风格的 .pnach 文本作弊文件，例如：
//      gametitle=Naruto Shippuden
//      [Infinite Money]
//      patch=1,EE,204A5F70,word,000F423F
//      patch=1,EE,0012AC34,byte,00000063
//
//  处理方式：把每条 patch 的值直接写进 EE 的 32MB 主内存（物理地址 =
//  虚拟地址 & 0x1FFFFFFF），每帧重写一次，所以是「一直生效」的作弊。
//  暂不支持：
//    * 条件/joker 码（extended 类型）
//    * IOP 侧的码
//    * Action Replay MAX 的 .max 加密格式
// =============================================================================
#pragma once

#include "vsr/common.h"
#include <string>
#include <vector>

namespace vsr {

class EE;

struct CheatEntry {
    u32 addr  = 0;      // 虚拟地址（.pnach 里写的那个）
    u8  size  = 4;      // 1 / 2 / 4 / 8 字节
    u64 value = 0;      // 小端写入的值
    std::string section;  // 所属 [小节] 名字
};

struct CheatApplyResult {
    u32 written  = 0;   // 成功写入的条数
    u32 skipped  = 0;   // 地址不在 EE 主内存里，跳过
    u32 mismatch = 0;   // 写完回读对不上的条数（说明被别的东西盖了）
};

class Cheats {
public:
    // 读入一个 .pnach 文件（覆盖之前的列表）
    bool load_pnach(const std::string& path, std::string* err);
    void clear();

    bool   empty()   const { return entries_.empty(); }
    size_t total()   const { return entries_.size(); }
    const std::string& path() const { return path_; }
    const std::string& title() const { return title_; }
    const std::vector<CheatEntry>& entries() const { return entries_; }

    // 把全部 patch 写进 EE 主内存，并回读校验
    CheatApplyResult apply(EE& ee) const;

private:
    std::vector<CheatEntry> entries_;
    std::string path_;
    std::string title_;   // gametitle= 那一行
};

} // namespace vsr
