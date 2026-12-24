#pragma once
#include <cmath>
#include <vector>

#include "gfx.h"

// 阻尼弹簧（与 Python 版 anim.Spring 同参数）
struct Spring {
    float x = 0, v = 0, target = 0;
    float k = 300, c = 0, eps = 0.05f;

    Spring() = default;
    Spring(float x0, float stiff, float ratio, float e) { init(x0, stiff, ratio, e); }
    void tune(float stiff, float ratio) {
        k = stiff;
        c = 2.0f * ratio * std::sqrt(stiff);
    }
    void init(float value, float stiff, float ratio, float e) {
        x = target = value;
        v = 0;
        k = stiff;
        c = 2.0f * ratio * std::sqrt(stiff);
        eps = e;
    }
    void to(float tgt, float stiff = -1.0f, float ratio = -1.0f) {
        target = tgt;
        if (stiff > 0.0f) tune(stiff, ratio >= 0.0f ? ratio : c / (2.0f * std::sqrt(k)));
    }
    void snap(float val) { x = target = val; v = 0.0f; }
    bool rest() const { return std::fabs(x - target) < eps && std::fabs(v) < eps * 8; }
    void step(float dt) {
        if (rest()) { x = target; v = 0; return; }
        int n = (int)std::ceil(dt / (1.0f / 240.0f));
        if (n < 1) n = 1;
        float h = dt / n;
        for (int i = 0; i < n; ++i) {
            float a = -k * (x - target) - c * v;
            v += a * h;
            x += v * h;
        }
    }
};

// 原创小形象「发光双眼」：完整移植原版 ui/compact.py 的 PetFace
// 常态（东张西望 / 好奇 / 困倦 / 眨眼）、惊讶，鼠标靠近随机表情（开心·眨眼·爱心·星星眼·害羞·嘟嘴·眯眼），
// 被戳时弹跳 + 随机表情 + 冒出小爱心/星星并支持连击。
class PetFace {
public:
    PetFace();

    void react(bool surprise = true);
    void setPressed(bool on);              // 按住：压扁弹簧
    void press(float rel);                 // 兼容旧接口：按下并记录横向位置 [-1,1]
    void poke(float sx = 0.0f);            // 被戳一下：弹跳 + 随机表情 + 粒子
    // 灵动岛被按住时的表情联动（对齐原版 compact.py _paint_pet）：
    // spread = 两眼额外分开的像素（s=1 时），tilt = 每只眼向外倾斜的角度（度）
    void setSpreadTilt(float spread, float tilt) {
        spread_ = spread;
        tilt_ = tilt;
    }
    bool busy() const;                     // 是否还需要逐帧重绘
    void reset();

    // cx/cy 为脸中心（逻辑像素）；lookX/lookY 为光标相对中心的位置（逻辑像素）
    void draw(Gfx& g, float cx, float cy, float s, float a, float lookX, float lookY, bool isNear);

private:
    enum Mood { DEFAULT, HAPPY, WINK, LOVE, STAR, SHY, POUT, SQUINT, LAUGH, SURPRISE };
    struct Fx {
        int kind = 0;  // 0 heart / 1 star / 2 sparkle
        float x = 0, y = 0, vx = 0, vy = 0, age = 0, life = 1, size = 5;
        int side = 1;
    };

    void pick();
    float stepAnim(bool isNear, float s);
    void stepFx(float dt);
    void drawFx(Gfx& g, float cx, float cy, float s, float a);

    Spring ex_, ey_, lh_, rh_, tired_, wide_, morph_, blush_, jump_, squish_;
    Mood mood_ = DEFAULT;
    Mood lastMood_ = DEFAULT;
    Mood cur_ = DEFAULT;
    Mood pokeMood_ = DEFAULT;
    bool hasPokeMood_ = false;
    bool near_ = false;
    bool wasNear_ = false;
    bool pressed_ = false;
    float t_ = 0, blinkAt_ = 0, lastAttention_ = 0, surpriseUntil_ = 0;
    float pokeUntil_ = 0, lastPoke_ = 0;
    int combo_ = 0;
    float lookX_ = 0, lookY_ = 0;
    float press_ = 0, pressRel_ = 0;   // 兼容旧接口
    float spread_ = 0, tilt_ = 0;      // 被按压时两眼间距外扩 / 向外倾斜（由灵动岛传入）
    std::vector<Fx> fx_;
};