// =============================================================================
//  VESPERA PS2 模拟器 —— 手柄输入系统（可配置键位映射）
//  文件: include/vsr/pad.h
//
//  PS2 DualShock2 的完整按键清单（共 24 个可绑定项）：
//    十字键 4 / 动作键 4 / 肩键 4 / 摇杆按键 2 / Start·Select 2 / 双摇杆 8 方向
//  键位映射不再是硬编码：Pad 内部维护一张 "PS2按键 -> Windows 虚拟键码" 表，
//  可在 GUI 的「按键设置」对话框里即时改绑，程序自动存/读 data\keymap.ini，
//  用户不需要手动编辑任何文件。
//
//  SIO2 协议仍是「命令-响应」：IOP 写 0x01/0x42，手柄回 0xFF/0x73/0x5A +
//  2 字节按钮位图 + 4 字节摇杆（模拟模式）。
// =============================================================================
#pragma once

#include "vsr/common.h"
#include "vsr/bus.h"
#include <mutex>

namespace vsr {

// -----------------------------------------------------------------------------
// PS2 按键位（对应 DualShock 的 16bit 按钮位图，低有效：0 = 按下）
// -----------------------------------------------------------------------------
enum PadButton : u16 {
    PAD_SELECT  = 1u << 0,
    PAD_L3      = 1u << 1,
    PAD_R3      = 1u << 2,
    PAD_START   = 1u << 3,
    PAD_UP      = 1u << 4,
    PAD_RIGHT   = 1u << 5,
    PAD_DOWN    = 1u << 6,
    PAD_LEFT    = 1u << 7,
    PAD_L2      = 1u << 8,
    PAD_R2      = 1u << 9,
    PAD_L1      = 1u << 10,
    PAD_R1      = 1u << 11,
    PAD_TRIANGLE= 1u << 12,
    PAD_CIRCLE  = 1u << 13,
    PAD_CROSS   = 1u << 14,
    PAD_SQUARE  = 1u << 15,
};

// -----------------------------------------------------------------------------
// 可绑定的 24 个项目（GUI 列表按此顺序显示）
// -----------------------------------------------------------------------------
enum PadKey : int {
    PK_UP = 0, PK_DOWN, PK_LEFT, PK_RIGHT,                 // 十字键
    PK_TRIANGLE, PK_CIRCLE, PK_CROSS, PK_SQUARE,           // △ ○ × □
    PK_L1, PK_L2, PK_R1, PK_R2,                            // 肩键
    PK_L3, PK_R3,                                          // 摇杆按下
    PK_START, PK_SELECT,                                   // Start / Select
    PK_LX_MINUS, PK_LX_PLUS, PK_LY_MINUS, PK_LY_PLUS,       // 左摇杆 X/Y
    PK_RX_MINUS, PK_RX_PLUS, PK_RY_MINUS, PK_RY_PLUS,       // 右摇杆 X/Y
    PK_COUNT
};

// PS2 按键名（中文，GUI 显示用）
const char* pad_key_name(int idx);
// PS2 按键对应的按钮位（摇杆轴项返回 0）
u16 pad_key_button_bit(int idx);

// Windows 虚拟键码 -> 可读名称（"↑" / "Enter" / "A" / "小键盘 8" ...）
std::wstring vk_name(u32 vk);

class Pad : public MMIODevice {
public:
    void reset();

    // ---- 键位映射（GUI 按键设置用） ----
    u32  binding(int idx) const;                 // 取当前绑定的 VK（0 = 未绑定）
    void bind(int idx, u32 vk);                  // 绑定（自动清掉占用同一 VK 的其它项）
    void clear_binding(int idx);
    void reset_defaults();                       // 恢复出厂键位
    int  find_conflict(int idx, u32 vk) const;   // 返回占用该 VK 的其它项下标，-1 = 无
    bool load_mapping(const std::string& path);  // 从 ini 读（不存在则用默认）
    bool save_mapping(const std::string& path) const;
    const std::string& mapping_path() const { return mapping_path_; }
    void set_mapping_path(const std::string& p) { mapping_path_ = p; }

    // ---- 键盘状态（GUI 线程调用） ----
    void key_down(u32 vk);
    void key_up(u32 vk);
    void clear_all();

    u16 buttons() const;         // 当前按钮位图（低有效）
    u8  analog(u32 axis) const;  // 0=LX 1=LY 2=RX 3=RY，中值 0x80

    // ---- MMIO ----
    bool mmio_read32(u32 paddr, u32& out) override;
    bool mmio_write32(u32 paddr, u32 val) override;
    const char* mmio_name() const override { return "PAD"; }

    // ---- SIO2 命令序列 ----
    void sio2_write(u8 val);
    u8   sio2_read();

private:
    void process_command();
    // 摇杆轴复位到中值
    void reset_analog_axis(int axis);

    mutable std::mutex m_;
    u16 buttons_ = 0xFFFF;        // 低有效
    u8  analog_[4] = {0x80,0x80,0x80,0x80};
    bool analog_mode_ = true;
    bool config_mode_ = false;

    // 键位映射表：每个 PS2 按键绑定一个 VK
    u32 binding_[PK_COUNT] = {};
    std::string mapping_path_;

    // 命令/响应缓冲
    u8  cmd_[32];
    u8  resp_[32];
    int cmd_n_ = 0, resp_n_ = 0, resp_pos_ = 0;
    u32 sio2_ctrl_ = 0;
};

} // namespace vsr
