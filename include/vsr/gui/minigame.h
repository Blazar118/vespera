// =============================================================================
//  VESPERA 内置小游戏 —— "VESPERA INVADERS" 太空射击
//  文件: include/vsr/gui/minigame.h
//
//  目的：在不依赖任何商业游戏/BIOS 兼容的前提下，提供一个"能玩、出画面、
//        流畅"的实机演示。直接生成 640x480 RGBA 帧，走 GUI 已验证通的
//        framebuffer -> 窗口显示链路；独立线程 60fps 驱动。
//
//  操作：← → / A D 移动，空格 / J / X 射击，Enter 开始/重开，P 暂停
// =============================================================================
#pragma once

#include "vsr/common.h"
#include <vector>
#include <atomic>

namespace vsr {

class MiniGame {
public:
    MiniGame();

    void reset();                 // 从标题画面重新开始
    void new_game();              // 开始新的一局（分数清零）

    // 推进一帧并把画面写进 out（w/h 回填）。由游戏线程调用，非线程安全——
    // 只在 game 线程内使用，帧缓冲通过 MainWindow::set_frame 跨线程传递。
    void tick(std::vector<u8>& out, u32& w, u32& h);

    // 按键状态（GUI 线程写，游戏线程读，原子量）
    void set_key_left(bool v)  { key_left_.store(v); }
    void set_key_right(bool v) { key_right_.store(v); }
    void set_key_fire(bool v)  { key_fire_.store(v); }
    void set_key_start(bool v) { key_start_.store(v); }
    void toggle_pause()        { paused_ = !paused_; }

    static constexpr u32 WIDTH  = 640;
    static constexpr u32 HEIGHT = 480;

private:
    // ---- 绘制原语 ----
    void clear(std::vector<u8>& img, u8 r, u8 g, u8 b);
    void px(std::vector<u8>& img, int x, int y, u8 r, u8 g, u8 b);
    void fill_rect(std::vector<u8>& img, int x, int y, int w, int h, u8 r, u8 g, u8 b);
    void line(std::vector<u8>& img, int x0, int y0, int x1, int y1, u8 r, u8 g, u8 b);
    void draw_glyph(std::vector<u8>& img, char c, int x, int y, int scale, u8 r, u8 g, u8 b);
    void draw_text(std::vector<u8>& img, const char* s, int x, int y, int scale, u8 r, u8 g, u8 b);
    int  text_width(const char* s, int scale) const;

    // ---- 游戏逻辑 ----
    void update_stars();
    void spawn_wave();
    void fire();
    void explode(float x, float y, u8 r, u8 g, u8 b);
    void update_bullets();
    void update_enemies();
    void update_particles();

    // ---- 状态 ----
    enum Phase { TITLE, PLAYING, GAMEOVER };
    Phase phase_ = TITLE;

    float player_x_ = WIDTH / 2.0f;
    float player_y_ = HEIGHT - 46.0f;
    float player_vx_ = 0.0f;

    static constexpr int MAX_BULLETS  = 24;
    static constexpr int MAX_ENEMIES  = 30;
    static constexpr int MAX_PARTICLES = 160;
    static constexpr int MAX_STARS    = 90;

    float bullets_[MAX_BULLETS][4] = {};   // x, y, vx, vy (vy<0 向上)
    float enemies_[MAX_ENEMIES][5] = {};   // x, y, vx, type(0/1/2), hp
    float parts_[MAX_PARTICLES][6] = {};   // x, y, vx, vy, life, color索引
    float stars_[MAX_STARS][3] = {};       // x, y, speed

    int score_ = 0, lives_ = 3, wave_ = 1;
    u32 frame_ = 0;
    u32 fire_cd_ = 0;
    float enemy_dir_ = 1.0f;
    float enemy_drop_ = 0.0f;
    int   enemies_alive_ = 0;
    bool  paused_ = false;
    bool  prev_fire_ = false;

    std::atomic<bool> key_left_{false}, key_right_{false};
    std::atomic<bool> key_fire_{false}, key_start_{false};
};

} // namespace vsr
