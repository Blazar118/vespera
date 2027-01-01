// =============================================================================
//  VESPERA PS2 模拟器 —— 手柄实现（可配置键位）
//  文件: src/pad.cpp
// =============================================================================
#include "vsr/pad.h"
#include "vsr/platform.h"
#include "vsr/logger.h"
#include <cstring>
#include <cstdio>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace vsr {

// -----------------------------------------------------------------------------
// PS2 按键的中文显示名（GUI 列表顺序 = PadKey 枚举顺序）
// -----------------------------------------------------------------------------
// 中文显示名（UTF-8 窄字符串，GUI 里转宽字符显示）
static const char* g_key_names[PK_COUNT] = {
    "十字键 ↑",      "十字键 ↓",      "十字键 ←",      "十字键 →",
    "△ 三角",        "○ 圆圈",        "× 叉",          "□ 方块",
    "L1",             "L2",             "R1",             "R2",
    "L3 (左摇杆按)", "R3 (右摇杆按)",
    "Start",          "Select",
    "左摇杆 ←",      "左摇杆 →",      "左摇杆 ↑",      "左摇杆 ↓",
    "右摇杆 ←",      "右摇杆 →",      "右摇杆 ↑",      "右摇杆 ↓",
};

const char* pad_key_name(int idx) {
    if (idx < 0 || idx >= PK_COUNT) return "";
    return g_key_names[idx];
}

u16 pad_key_button_bit(int idx) {
    switch (idx) {
    case PK_UP: return PAD_UP;
    case PK_DOWN: return PAD_DOWN;
    case PK_LEFT: return PAD_LEFT;
    case PK_RIGHT: return PAD_RIGHT;
    case PK_TRIANGLE: return PAD_TRIANGLE;
    case PK_CIRCLE: return PAD_CIRCLE;
    case PK_CROSS: return PAD_CROSS;
    case PK_SQUARE: return PAD_SQUARE;
    case PK_L1: return PAD_L1;
    case PK_L2: return PAD_L2;
    case PK_R1: return PAD_R1;
    case PK_R2: return PAD_R2;
    case PK_L3: return PAD_L3;
    case PK_R3: return PAD_R3;
    case PK_START: return PAD_START;
    case PK_SELECT: return PAD_SELECT;
    default: return 0;   // 摇杆轴项没有按钮位
    }
}

// -----------------------------------------------------------------------------
// VK -> 可读名称
// -----------------------------------------------------------------------------
std::wstring vk_name(u32 vk) {
    if (vk == 0) return L"（未设置）";
    wchar_t buf[64];
#if defined(_WIN32)
    // 字母 / 数字
    if ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9')) {
        std::swprintf(buf, 64, L"%c", static_cast<wchar_t>(vk));
        return buf;
    }
    // 小键盘
    if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) {
        std::swprintf(buf, 64, L"小键盘 %d", static_cast<int>(vk - VK_NUMPAD0));
        return buf;
    }
    // F1~F12
    if (vk >= VK_F1 && vk <= VK_F12) {
        std::swprintf(buf, 64, L"F%d", static_cast<int>(vk - VK_F1 + 1));
        return buf;
    }
    switch (vk) {
    case VK_UP: return L"↑";          case VK_DOWN: return L"↓";
    case VK_LEFT: return L"←";        case VK_RIGHT: return L"→";
    case VK_RETURN: return L"Enter";  case VK_SPACE: return L"Space";
    case VK_SHIFT: return L"Shift";   case VK_CONTROL: return L"Ctrl";
    case VK_MENU: return L"Alt";      case VK_TAB: return L"Tab";
    case VK_ESCAPE: return L"Esc";    case VK_BACK: return L"Backspace";
    case VK_CAPITAL: return L"CapsLock";
    case VK_LSHIFT: return L"左 Shift";   case VK_RSHIFT: return L"右 Shift";
    case VK_LCONTROL: return L"左 Ctrl";  case VK_RCONTROL: return L"右 Ctrl";
    case VK_LMENU: return L"左 Alt";      case VK_RMENU: return L"右 Alt";
    case VK_INSERT: return L"Insert";     case VK_DELETE: return L"Delete";
    case VK_HOME: return L"Home";         case VK_END: return L"End";
    case VK_PRIOR: return L"PageUp";      case VK_NEXT: return L"PageDown";
    case VK_OEM_1: return L";";           case VK_OEM_PLUS: return L"=";
    case VK_OEM_COMMA: return L",";       case VK_OEM_MINUS: return L"-";
    case VK_OEM_PERIOD: return L".";      case VK_OEM_2: return L"/";
    case VK_OEM_3: return L"`";           case VK_OEM_4: return L"[";
    case VK_OEM_5: return L"\\";          case VK_OEM_6: return L"]";
    case VK_OEM_7: return L"'";
    }
    // 用系统 API 取可打印名
    UINT scan = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC);
    if (GetKeyNameTextW(static_cast<LONG>(scan << 16), buf, 64) > 0) return buf;
#endif
    std::swprintf(buf, 64, L"键码 %u", vk);
    return buf;
}

// -----------------------------------------------------------------------------
// 出厂默认键位
// -----------------------------------------------------------------------------
static const u32 g_default_vk[PK_COUNT] = {
    'W',      'S',      'A',      'D',          // 十字键 / 左摇杆共用 WASD
    'I',      'L',      'K',      'J',          // △ ○ × □
    'U',      'Q',      'O',      'E',          // L1 L2 R1 R2
    'Z',      'X',                             // L3 R3
    VK_RETURN, VK_SPACE,                       // Start / Select
    'A',      'D',      'W',      'S',          // 左摇杆（与十字键同键）
    VK_NUMPAD4, VK_NUMPAD6, VK_NUMPAD8, VK_NUMPAD2,  // 右摇杆（小键盘）
};

void Pad::reset() {
    std::lock_guard<std::mutex> lk(m_);
    buttons_ = 0xFFFF;
    for (auto& a : analog_) a = 0x80;
    analog_mode_ = true;
    config_mode_ = false;
    cmd_n_ = resp_n_ = resp_pos_ = 0;
}

void Pad::reset_defaults() {
    std::lock_guard<std::mutex> lk(m_);
    for (int i = 0; i < PK_COUNT; ++i) binding_[i] = g_default_vk[i];
}

u32 Pad::binding(int idx) const {
    if (idx < 0 || idx >= PK_COUNT) return 0;
    std::lock_guard<std::mutex> lk(m_);
    return binding_[idx];
}

void Pad::bind(int idx, u32 vk) {
    if (idx < 0 || idx >= PK_COUNT) return;
    std::lock_guard<std::mutex> lk(m_);
    // 同一个物理键不允许绑到两个 PS2 按键上：把冲突项清空
    if (vk != 0) {
        for (int i = 0; i < PK_COUNT; ++i)
            if (i != idx && binding_[i] == vk) binding_[i] = 0;
    }
    binding_[idx] = vk;
}

void Pad::clear_binding(int idx) {
    if (idx < 0 || idx >= PK_COUNT) return;
    std::lock_guard<std::mutex> lk(m_);
    binding_[idx] = 0;
}

int Pad::find_conflict(int idx, u32 vk) const {
    if (vk == 0) return -1;
    std::lock_guard<std::mutex> lk(m_);
    for (int i = 0; i < PK_COUNT; ++i)
        if (i != idx && binding_[i] == vk) return i;
    return -1;
}

// -----------------------------------------------------------------------------
// ini 读写：格式极简，每行 "序号=VK十进制"，# 开头是注释
// -----------------------------------------------------------------------------
bool Pad::load_mapping(const std::string& path) {
    set_mapping_path(path);
    reset_defaults();                 // 先用默认值兜底
    std::FILE* f = fopen_utf8(path, "r");
    if (!f) {
        save_mapping(path);            // 第一次运行：自动生成一份可编辑的默认配置
        VSR_INFO(PAD, "生成默认键位配置: %s", path.c_str());
        return true;
    }
    char line[128];
    while (std::fgets(line, sizeof(line), f)) {
        if (line[0] == '#' || line[0] == '\n' || line[0] == '\r' || line[0] == '[') continue;
        int idx = 0; unsigned vk = 0;
        if (std::sscanf(line, "%d=%u", &idx, &vk) == 2 && idx >= 0 && idx < PK_COUNT) {
            std::lock_guard<std::mutex> lk(m_);
            binding_[idx] = vk;
        }
    }
    std::fclose(f);
    VSR_INFO(PAD, "载入键位配置: %s", path.c_str());
    return true;
}

bool Pad::save_mapping(const std::string& path) const {
    std::FILE* f = fopen_utf8(path, "w");
    if (!f) return false;
    std::fputs("# VESPERA 键位映射（由「控制 → 按键设置」自动生成，也可手改）\n", f);
    std::fputs("# 格式: 序号=Windows虚拟键码   每行末尾可用 ; 加注释\n", f);
    std::fputs("[KeyMap]\n", f);
    std::lock_guard<std::mutex> lk(m_);
    for (int i = 0; i < PK_COUNT; ++i)
        std::fprintf(f, "%d=%u  ; %s\n", i, binding_[i], pad_key_name(i));
    std::fclose(f);
    return true;
}

// -----------------------------------------------------------------------------
// 键盘事件 -> PS2 按键
//   一个 VK 可能同时驱动「按钮位」和「摇杆轴」（例如 W 同时是 ↑ 和左摇杆上），
//   所以遍历整张表而不是查一次就返回。
// -----------------------------------------------------------------------------
void Pad::key_down(u32 vk) {
    std::lock_guard<std::mutex> lk(m_);
    bool matched = false;
    for (int i = 0; i < PK_COUNT; ++i) {
        if (binding_[i] == 0 || binding_[i] != vk) continue;
        matched = true;
        const u16 bit = pad_key_button_bit(i);
        if (bit) buttons_ &= ~bit;    // 低有效：清 0 = 按下

        // 摇杆轴：0=LX 1=LY 2=RX 3=RY
        switch (i) {
        case PK_LX_MINUS: analog_[0] = 0x00; break;
        case PK_LX_PLUS:  analog_[0] = 0xFF; break;
        case PK_LY_MINUS: analog_[1] = 0x00; break;
        case PK_LY_PLUS:  analog_[1] = 0xFF; break;
        case PK_RX_MINUS: analog_[2] = 0x00; break;
        case PK_RX_PLUS:  analog_[2] = 0xFF; break;
        case PK_RY_MINUS: analog_[3] = 0x00; break;
        case PK_RY_PLUS:  analog_[3] = 0xFF; break;
        }
    }
    (void)matched;
}

void Pad::key_up(u32 vk) {
    std::lock_guard<std::mutex> lk(m_);
    for (int i = 0; i < PK_COUNT; ++i) {
        if (binding_[i] == 0 || binding_[i] != vk) continue;
        const u16 bit = pad_key_button_bit(i);
        if (bit) buttons_ |= bit;     // 置 1 = 松开
        switch (i) {
        case PK_LX_MINUS: case PK_LX_PLUS: analog_[0] = 0x80; break;
        case PK_LY_MINUS: case PK_LY_PLUS: analog_[1] = 0x80; break;
        case PK_RX_MINUS: case PK_RX_PLUS: analog_[2] = 0x80; break;
        case PK_RY_MINUS: case PK_RY_PLUS: analog_[3] = 0x80; break;
        }
    }
}

void Pad::clear_all() {
    std::lock_guard<std::mutex> lk(m_);
    buttons_ = 0xFFFF;
    for (auto& a : analog_) a = 0x80;
}

u16 Pad::buttons() const {
    std::lock_guard<std::mutex> lk(m_);
    return buttons_;
}

u8 Pad::analog(u32 axis) const {
    std::lock_guard<std::mutex> lk(m_);
    return analog_[axis & 3];
}

// =============================================================================
//  SIO2 命令处理
// =============================================================================
void Pad::sio2_write(u8 val) {
    if (cmd_n_ < 32) cmd_[cmd_n_++] = val;
    if (val == 0x01) {
        cmd_n_ = 0;
        cmd_[cmd_n_++] = 0x01;
        resp_n_ = resp_pos_ = 0;
    }
    if (val == 0x42) process_command();
}

u8 Pad::sio2_read() {
    if (resp_pos_ < resp_n_) return resp_[resp_pos_++];
    return 0xFF;
}

void Pad::process_command() {
    resp_n_ = resp_pos_ = 0;
    resp_[resp_n_++] = 0xFF;
    resp_[resp_n_++] = analog_mode_ ? 0x73 : 0x41;
    resp_[resp_n_++] = 0x5A;
    const u16 b = buttons();
    resp_[resp_n_++] = static_cast<u8>(b & 0xFF);
    resp_[resp_n_++] = static_cast<u8>(b >> 8);
    if (analog_mode_) {
        for (int i = 0; i < 4; ++i) resp_[resp_n_++] = analog(i);
    }
    if (cmd_n_ >= 2 && cmd_[1] == 0x43) {
        config_mode_ = true;
        resp_[resp_n_++] = 0x00;
    } else if (cmd_n_ >= 2 && cmd_[1] == 0x44) {
        config_mode_ = false;
    }
}

// =============================================================================
//  MMIO
// =============================================================================
bool Pad::mmio_read32(u32 paddr, u32& out) {
    if (paddr >= 0x1F808200u && paddr < 0x1F808280u) {
        const u32 o = paddr - 0x1F808200u;
        switch (o) {
        case 0x00: out = sio2_ctrl_; return true;
        case 0x04: out = static_cast<u32>(sio2_read()); return true;
        case 0x08: out = (resp_pos_ < resp_n_) ? 0x01u : 0u; return true;
        case 0x20: out = 0x00000001u; return true;
        default: out = 0; return true;
        }
    }
    if (paddr >= 0x1F801040u && paddr < 0x1F801080u) {
        out = static_cast<u32>(sio2_read());
        return true;
    }
    return false;
}

bool Pad::mmio_write32(u32 paddr, u32 val) {
    if (paddr >= 0x1F808200u && paddr < 0x1F808280u) {
        const u32 o = paddr - 0x1F808200u;
        switch (o) {
        case 0x00: sio2_ctrl_ = val; return true;
        case 0x04: sio2_write(static_cast<u8>(val)); return true;
        case 0x10:
            if (cmd_n_ > 0 && cmd_[cmd_n_ - 1] != 0x42) process_command();
            return true;
        default: return true;
        }
    }
    if (paddr >= 0x1F801040u && paddr < 0x1F801080u) {
        sio2_write(static_cast<u8>(val));
        return true;
    }
    return false;
}

} // namespace vsr
