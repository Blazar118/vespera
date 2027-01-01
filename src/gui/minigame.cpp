// =============================================================================
//  VESPERA INVADERS —— 内置可玩小游戏实现
// =============================================================================
#include "vsr/gui/minigame.h"
#include <cmath>
#include <cstring>
#include <cstdlib>

namespace vsr {

// 简化的 3x5 数字/字母字形（位图行）
static const unsigned char GLYPH[][5] = {
    {0x0E,0x11,0x11,0x11,0x0E}, // 0
    {0x04,0x0C,0x04,0x04,0x0E}, // 1
    {0x0E,0x01,0x0E,0x10,0x1F}, // 2
    {0x0E,0x01,0x06,0x01,0x0E}, // 3
    {0x11,0x11,0x1F,0x01,0x01}, // 4
    {0x1F,0x10,0x1E,0x01,0x1E}, // 5
    {0x06,0x10,0x1E,0x11,0x0E}, // 6
    {0x1F,0x01,0x02,0x04,0x04}, // 7
    {0x0E,0x11,0x0E,0x11,0x0E}, // 8
    {0x0E,0x11,0x0F,0x01,0x0E}, // 9
    {0x0E,0x11,0x1F,0x11,0x11}, // A
    {0x1E,0x11,0x1E,0x11,0x1E}, // B
    {0x0E,0x10,0x10,0x10,0x0E}, // C
    {0x1E,0x11,0x11,0x11,0x1E}, // D
    {0x1F,0x10,0x1E,0x10,0x1F}, // E
    {0x1F,0x10,0x1E,0x10,0x10}, // F
    {0x0E,0x10,0x17,0x11,0x0F}, // G
    {0x11,0x11,0x1F,0x11,0x11}, // H
    {0x0E,0x04,0x04,0x04,0x0E}, // I
    {0x07,0x02,0x02,0x12,0x0C}, // J
    {0x11,0x12,0x1C,0x12,0x11}, // K
    {0x10,0x10,0x10,0x10,0x1F}, // L
    {0x11,0x1B,0x15,0x11,0x11}, // M
    {0x11,0x19,0x15,0x13,0x11}, // N
    {0x0E,0x11,0x11,0x11,0x0E}, // O
    {0x1E,0x11,0x1E,0x10,0x10}, // P
    {0x0E,0x11,0x15,0x12,0x0D}, // Q
    {0x1E,0x11,0x1E,0x12,0x11}, // R
    {0x0F,0x10,0x0E,0x01,0x1E}, // S
    {0x1F,0x04,0x04,0x04,0x04}, // T
    {0x11,0x11,0x11,0x11,0x0E}, // U
    {0x11,0x11,0x11,0x0A,0x04}, // V
    {0x11,0x11,0x15,0x15,0x0A}, // W
    {0x11,0x0A,0x04,0x0A,0x11}, // X
    {0x11,0x0A,0x04,0x04,0x04}, // Y
    {0x1F,0x01,0x02,0x04,0x1F}, // Z
    {0x00,0x00,0x00,0x00,0x00}, // space
    {0x04,0x04,0x04,0x00,0x04}, // !
    {0x0A,0x00,0x00,0x00,0x00}, // :
    {0x0E,0x11,0x11,0x11,0x0E}, // O duplicate
    {0x1C,0x02,0x02,0x02,0x1C}, // [
    {0x0E,0x08,0x08,0x08,0x0E}, // ]
};

static int glyph_index(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'Z') return 10 + (c - 'A');
    if (c >= 'a' && c <= 'z') return 10 + (c - 'a');
    if (c == ' ') return 36;
    if (c == '!') return 37;
    if (c == ':') return 38;
    if (c == '[') return 40;
    if (c == ']') return 41;
    return 36;
}

MiniGame::MiniGame() { reset(); }

void MiniGame::reset() {
    phase_ = TITLE;
    player_x_ = WIDTH / 2.0f;
    player_vx_ = 0;
    score_ = 0; lives_ = 3; wave_ = 1;
    frame_ = 0; fire_cd_ = 0; enemies_alive_ = 0;
    paused_ = false; prev_fire_ = false;
    for (int i = 0; i < MAX_BULLETS; ++i) bullets_[i][1] = -1;  // -1=空闲
    std::memset(enemies_, 0, sizeof(enemies_));
    std::memset(parts_, 0, sizeof(parts_));
    // 星星
    for (int i = 0; i < MAX_STARS; ++i) {
        stars_[i][0] = static_cast<float>((std::rand() * 1.0 / RAND_MAX) * WIDTH);
        stars_[i][1] = static_cast<float>((std::rand() * 1.0 / RAND_MAX) * HEIGHT);
        stars_[i][2] = 0.3f + static_cast<float>((std::rand() * 1.0 / RAND_MAX)) * 1.6f;
    }
}

void MiniGame::new_game() {
    score_ = 0; lives_ = 3; wave_ = 1;
    player_x_ = WIDTH / 2.0f;
    phase_ = PLAYING;
    enemies_alive_ = 0;
    for (int i = 0; i < MAX_BULLETS; ++i) bullets_[i][1] = -1;
    std::memset(enemies_, 0, sizeof(enemies_));
    std::memset(parts_, 0, sizeof(parts_));
    spawn_wave();
}

// ---------- 绘制原语 ----------
void MiniGame::clear(std::vector<u8>& img, u8 r, u8 g, u8 b) {
    for (size_t i = 0; i < img.size(); i += 4) {
        img[i] = r; img[i+1] = g; img[i+2] = b; img[i+3] = 255;
    }
}
void MiniGame::px(std::vector<u8>& img, int x, int y, u8 r, u8 g, u8 b) {
    if (x < 0 || x >= static_cast<int>(WIDTH) || y < 0 || y >= static_cast<int>(HEIGHT)) return;
    const size_t o = (static_cast<size_t>(y) * WIDTH + x) * 4;
    img[o] = r; img[o+1] = g; img[o+2] = b; img[o+3] = 255;
}
void MiniGame::fill_rect(std::vector<u8>& img, int x, int y, int w, int h, u8 r, u8 g, u8 b) {
    for (int yy = y; yy < y + h; ++yy)
        for (int xx = x; xx < x + w; ++xx)
            px(img, xx, yy, r, g, b);
}
void MiniGame::line(std::vector<u8>& img, int x0, int y0, int x1, int y1, u8 r, u8 g, u8 b) {
    int dx = std::abs(x1-x0), dy = std::abs(y1-y0), sx = x0<x1?1:-1, sy = y0<y1?1:-1;
    int err = dx-dy;
    while (true) {
        px(img, x0, y0, r, g, b);
        if (x0==x1 && y0==y1) break;
        int e2 = 2*err;
        if (e2 > -dy) { err -= dy; x0 += sx; }
        if (e2 <  dx) { err += dx; y0 += sy; }
    }
}
void MiniGame::draw_glyph(std::vector<u8>& img, char c, int x, int y, int scale, u8 r, u8 g, u8 b) {
    const unsigned char* bits = GLYPH[glyph_index(c)];
    for (int row = 0; row < 5; ++row)
        for (int col = 0; col < 5; ++col)
            if (bits[row] & (1 << (4-col)))
                fill_rect(img, x + col*scale, y + row*scale, scale, scale, r, g, b);
}
void MiniGame::draw_text(std::vector<u8>& img, const char* s, int x, int y, int scale, u8 r, u8 g, u8 b) {
    for (const char* p = s; *p; ++p) {
        draw_glyph(img, *p, x, y, scale, r, g, b);
        x += 6 * scale;
    }
}
int MiniGame::text_width(const char* s, int scale) const {
    int n = 0; for (const char* p = s; *p; ++p) ++n;
    return n * 6 * scale;
}

// ---------- 逻辑 ----------
void MiniGame::update_stars() {
    for (int i = 0; i < MAX_STARS; ++i) {
        stars_[i][1] += stars_[i][2];
        if (stars_[i][1] >= HEIGHT) { stars_[i][1] = 0; stars_[i][0] = static_cast<float>((std::rand()*1.0/RAND_MAX)*WIDTH); }
    }
}
void MiniGame::spawn_wave() {
    enemies_alive_ = 0;
    for (int row = 0; row < 3; ++row) {
        for (int col = 0; col < 8; ++col) {
            int i = row*8 + col;
            if (i >= MAX_ENEMIES) break;
            enemies_[i][0] = 70.0f + col*62.0f;
            enemies_[i][1] = 70.0f + row*52.0f;
            enemies_[i][2] = (18.0f + wave_*4.0f) * (row%2 ? 1.0f : 0.8f);
            enemies_[i][3] = static_cast<float>(row);      // 类型决定颜色/分值
            enemies_[i][4] = 1.0f;                         // hp
            ++enemies_alive_;
        }
    }
    enemy_dir_ = (wave_ % 2) ? 1.0f : -1.0f;
    enemy_drop_ = 0;
}
void MiniGame::fire() {
    if (fire_cd_) return;
    for (int i = 0; i < MAX_BULLETS; ++i) {
        if (bullets_[i][1] < 0) {
            bullets_[i][0] = player_x_;
            bullets_[i][1] = player_y_ - 12;
            bullets_[i][2] = 0;
            bullets_[i][3] = -420.0f;
            fire_cd_ = 10;
            break;
        }
    }
}
void MiniGame::explode(float x, float y, u8 r, u8 g, u8 b) {
    (void)r; (void)g; (void)b;
    int color = 0;
    for (int i = 0; i < 14; ++i) {
        for (int k = 0; k < MAX_PARTICLES; ++k) {
            if (parts_[k][4] <= 0) {
                float ang = static_cast<float>((std::rand()*1.0/RAND_MAX) * 6.283185f);
                float spd = 40.0f + static_cast<float>((std::rand()*1.0/RAND_MAX))*140.0f;
                parts_[k][0]=x; parts_[k][1]=y;
                parts_[k][2]=std::cos(ang)*spd; parts_[k][3]=std::sin(ang)*spd;
                parts_[k][4]=0.4f + static_cast<float>((std::rand()*1.0/RAND_MAX))*0.5f;
                parts_[k][5]=static_cast<float>(color);
                break;
            }
        }
    }
}
void MiniGame::update_bullets() {
    for (int i = 0; i < MAX_BULLETS; ++i) {
        if (bullets_[i][1] >= 0) {
            bullets_[i][1] += bullets_[i][3] * (1.0f/60.0f);
            if (bullets_[i][1] < -10) bullets_[i][1] = -1;
        }
    }
}
void MiniGame::update_enemies() {
    bool any = false;
    float left = 1e9f, right = -1e9f;
    for (int i = 0; i < MAX_ENEMIES; ++i) {
        if (enemies_[i][4] > 0) {
            any = true;
            enemies_[i][0] += enemies_[i][2] * enemy_dir_ * (1.0f/60.0f);
            if (enemies_[i][0] < left) left = enemies_[i][0];
            if (enemies_[i][0] > right) right = enemies_[i][0];
        }
    }
    if (!any) { spawn_wave(); wave_++; return; }
    if (right > WIDTH-30 && enemy_dir_>0) { enemy_dir_=-1; enemy_drop_=16; }
    if (left < 30 && enemy_dir_<0) { enemy_dir_=1; enemy_drop_=16; }
    if (enemy_drop_ > 0) {
        for (int i = 0; i < MAX_ENEMIES; ++i)
            if (enemies_[i][4] > 0) enemies_[i][1] += enemy_drop_ * (1.0f/60.0f)*60.0f;
        enemy_drop_ = 0;
    }
    // 碰撞检测
    for (int b = 0; b < MAX_BULLETS; ++b) {
        if (bullets_[b][1] < 0) continue;
        for (int e = 0; e < MAX_ENEMIES; ++e) {
            if (enemies_[e][4] <= 0) continue;
            if (std::fabs(bullets_[b][0]-enemies_[e][0]) < 18 &&
                std::fabs(bullets_[b][1]-enemies_[e][1]) < 16) {
                enemies_[e][4] = 0;
                bullets_[b][1] = -1;
                score_ += static_cast<int>((3-enemies_[e][3])) * 10;
                explode(enemies_[e][0], enemies_[e][1], 255, 200, 60);
                --enemies_alive_;
                break;
            }
        }
    }
    // 敌人撞到底部 -> 掉命
    for (int e = 0; e < MAX_ENEMIES; ++e) {
        if (enemies_[e][4] > 0 && enemies_[e][1] > player_y_ + 10) {
            enemies_[e][4] = 0;
            --lives_;
            explode(enemies_[e][0], enemies_[e][1], 255, 80, 80);
            if (lives_ <= 0) phase_ = GAMEOVER;
        }
    }
}
void MiniGame::update_particles() {
    for (int i = 0; i < MAX_PARTICLES; ++i) {
        if (parts_[i][4] > 0) {
            parts_[i][4] -= 1.0f/60.0f;
            parts_[i][0] += parts_[i][2]*(1.0f/60.0f);
            parts_[i][1] += parts_[i][3]*(1.0f/60.0f);
        }
    }
}

// ---------- 主 tick ----------
void MiniGame::tick(std::vector<u8>& out, u32& w, u32& h) {
    w = WIDTH; h = HEIGHT;
    out.assign(static_cast<size_t>(WIDTH)*HEIGHT*4, 0);

    ++frame_;
    if (fire_cd_) --fire_cd_;

    // 输入（start 边沿）
    bool start = key_start_.load();
    static bool prev_start = false;
    bool start_edge = start && !prev_start;
    prev_start = start;

    if (phase_ == TITLE) {
        if (start_edge) new_game();
    } else if (phase_ == GAMEOVER) {
        if (start_edge) new_game();
    }

    if (!paused_ && phase_ == PLAYING) {
        // 移动
        float accel = 1400.0f;
        if (key_left_.load())  player_vx_ -= accel/60.0f;
        if (key_right_.load()) player_vx_ += accel/60.0f;
        player_vx_ *= 0.82f;
        player_x_ += player_vx_/60.0f;
        if (player_x_ < 24) { player_x_ = 24; player_vx_ = 0; }
        if (player_x_ > WIDTH-24) { player_x_ = WIDTH-24; player_vx_ = 0; }
        bool want_fire = key_fire_.load();
        if (want_fire && !prev_fire_) fire();
        prev_fire_ = want_fire;
        update_stars();
        update_bullets();
        update_enemies();
        update_particles();
    } else {
        update_stars();
        update_particles();
        prev_fire_ = key_fire_.load();
    }

    // ---------- 绘制 ----------
    // 深蓝渐变背景
    for (int y = 0; y < static_cast<int>(HEIGHT); ++y) {
        u8 r = static_cast<u8>(4 + y/40);
        u8 g = static_cast<u8>(6 + y/30);
        u8 b = static_cast<u8>(24 + y/8);
        for (int x = 0; x < static_cast<int>(WIDTH); ++x) {
            const size_t o = (static_cast<size_t>(y)*WIDTH + x)*4;
            out[o]=r; out[o+1]=g; out[o+2]=b; out[o+3]=255;
        }
    }
    // 星星
    for (int i = 0; i < MAX_STARS; ++i) {
        int sy = static_cast<int>(stars_[i][1]);
        u8 br = static_cast<u8>(90 + stars_[i][2]*50);
        px(out, static_cast<int>(stars_[i][0]), sy, br, br, 255);
    }
    // 粒子
    for (int i = 0; i < MAX_PARTICLES; ++i) {
        if (parts_[i][4] > 0) {
            int c = static_cast<int>(parts_[i][5]) % 3;
            u8 r = c==0?255:(c==1?255:120), g = c==0?200:(c==1?120:220), b = c==0?60:(c==1?60:255);
            px(out, static_cast<int>(parts_[i][0]), static_cast<int>(parts_[i][1]), r, g, b);
        }
    }

    // 敌人（像素精灵）
    for (int i = 0; i < MAX_ENEMIES; ++i) {
        if (enemies_[i][4] <= 0) continue;
        int ex = static_cast<int>(enemies_[i][0]), ey = static_cast<int>(enemies_[i][1]);
        int t = static_cast<int>(enemies_[i][3]);
        u8 r = t==0?80:(t==1?200:255), g = t==0?220:(t==1?120:80), b = t==0?255:(t==1?80:80);
        // 触手形身体
        fill_rect(out, ex-12, ey-6, 24, 10, r, g, b);
        fill_rect(out, ex-8, ey-10, 16, 4, r, g, b);
        px(out, ex-6, ey, 255, 255, 255);
        px(out, ex+6, ey, 255, 255, 255);
        fill_rect(out, ex-12, ey+4, 4, 4, r, g, b);
        fill_rect(out, ex+8, ey+4, 4, 4, r, g, b);
    }
    // 子弹
    for (int i = 0; i < MAX_BULLETS; ++i) {
        if (bullets_[i][1] < 0) continue;
        int bx = static_cast<int>(bullets_[i][0]), by = static_cast<int>(bullets_[i][1]);
        fill_rect(out, bx-1, by-5, 2, 8, 120, 255, 180);
        px(out, bx, by-6, 255, 255, 255);
    }
    // 玩家
    if (phase_ != GAMEOVER) {
        int px0 = static_cast<int>(player_x_), py = static_cast<int>(player_y_);
        // 船体
        fill_rect(out, px0-14, py+2, 28, 6, 60, 220, 255);
        fill_rect(out, px0-8, py-2, 16, 6, 90, 240, 255);
        fill_rect(out, px0-3, py-8, 6, 8, 200, 255, 255);
        px(out, px0, py-10, 255, 255, 255);
        // 引擎火焰（闪烁）
        int flame = 4 + (frame_ % 6);
        fill_rect(out, px0-4, py+8, 8, flame, 255, 140, 40);
        fill_rect(out, px0-2, py+8, 4, flame+2, 255, 230, 120);
    }

    // HUD
    {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "SCORE %06d", score_);
        draw_text(out, buf, 16, 14, 2, 220, 230, 255);
        std::snprintf(buf, sizeof(buf), "WAVE %02d", wave_);
        draw_text(out, buf, 480, 14, 2, 220, 230, 255);
        // 生命（小飞船图标）
        for (int l = 0; l < lives_; ++l) {
            int lx = 20 + l*24, ly = 44;
            fill_rect(out, lx-7, ly+1, 14, 3, 60, 220, 255);
            fill_rect(out, lx-2, ly-2, 4, 4, 200, 255, 255);
        }
    }

    // 遮罩层：标题 / 暂停 / 结束
    if (phase_ == TITLE) {
        fill_rect(out, 0, 170, WIDTH, 160, 0, 0, 0);
        draw_text(out, "VESPERA INVADERS", 132, 190, 4, 120, 240, 255);
        draw_text(out, "PRESS ENTER TO START", 176, 260, 2, 255, 220, 80);
        draw_text(out, "ARROWS/A D MOVE  SPACE/J FIRE", 118, 300, 1, 180, 190, 210);
    } else if (phase_ == GAMEOVER) {
        fill_rect(out, 0, 180, WIDTH, 130, 0, 0, 0);
        draw_text(out, "GAME OVER", 208, 200, 4, 255, 80, 80);
        char buf[32]; std::snprintf(buf, sizeof(buf), "SCORE %06d", score_);
        draw_text(out, buf, 240, 260, 2, 255, 220, 80);
        draw_text(out, "PRESS ENTER TO RETRY", 196, 288, 1, 180, 190, 210);
    } else if (paused_) {
        fill_rect(out, 250, 210, 140, 44, 0, 0, 0);
        draw_text(out, "PAUSED", 274, 222, 2, 255, 220, 80);
    }
}

} // namespace vsr
