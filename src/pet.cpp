#include "pet.h"

#include "theme.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace {

float gclock() { return (float)(GetTickCount64() / 1000.0); }

std::vector<D2D1_POINT_2F> quadPts(float x0, float y0, float cx, float cy, float x1, float y1, int n = 16) {
    std::vector<D2D1_POINT_2F> out;
    out.reserve(n + 1);
    for (int i = 0; i <= n; ++i) {
        float u = (float)i / (float)n;
        float a = (1 - u) * (1 - u), b = 2 * u * (1 - u), c = u * u;
        out.push_back(D2D1::Point2F(a * x0 + b * cx + c * x1, a * y0 + b * cy + c * y1));
    }
    return out;
}

float rnd01() { return (float)(rand() % 10000) / 10000.0f; }
float rndRange(float lo, float hi) { return lo + (hi - lo) * rnd01(); }

}  // namespace

PetFace::PetFace() {
    static const bool seeded = []() {
        srand((unsigned)(GetTickCount64() ^ ((ULONGLONG)GetCurrentProcessId() << 16)));
        return true;
    }();
    (void)seeded;
    ex_.init(0, 140, 0.8f, 0.01f);
    ey_.init(0, 140, 0.8f, 0.01f);
    lh_.init(0, 160, 0.75f, 0.003f);
    rh_.init(0, 160, 0.75f, 0.003f);
    tired_.init(0, 60, 1.0f, 0.003f);
    wide_.init(0, 220, 0.45f, 0.003f);
    morph_.init(0, 200, 0.7f, 0.003f);
    blush_.init(0, 120, 0.9f, 0.003f);
    jump_.init(0.0f, 360, 0.34f, 0.35f);
    squish_.init(0.0f, 380, 0.5f, 0.004f);
    float now = gclock();
    t_ = now;
    blinkAt_ = now + 2.5f;
    lastAttention_ = now;
}

void PetFace::reset() {
    fx_.clear();
    *this = PetFace();
}

void PetFace::react(bool surprise) {
    lastAttention_ = gclock();
    if (surprise) {
        surpriseUntil_ = gclock() + 1.4f;
        wide_.v += 9.0f;
    }
}

void PetFace::setPressed(bool on) {
    pressed_ = on;
    press_ = on ? 1.0f : 0.0f;
    squish_.to(on ? 1.0f : 0.0f, on ? 420.0f : 300.0f, on ? 0.52f : 0.38f);
}

void PetFace::press(float rel) {
    pressRel_ = clampf(rel, -1.0f, 1.0f);
    setPressed(true);
    lastAttention_ = gclock();
}

void PetFace::poke(float sx) {
    float now = gclock();
    lastAttention_ = now;
    if (now - lastPoke_ < 0.9f) combo_ = (std::min)(6, combo_ + 1);
    else combo_ = 1;
    lastPoke_ = now;
    static const Mood choices[9] = {HAPPY, WINK, LOVE, STAR, SHY, POUT, SQUINT, LAUGH, SURPRISE};
    Mood filtered[9];
    int nf = 0;
    for (int i = 0; i < 9; ++i)
        if (choices[i] != lastMood_) filtered[nf++] = choices[i];
    Mood mood;
    if (combo_ >= 3 && rnd01() < 0.55f) mood = LAUGH;
    else if (nf > 0) mood = filtered[rand() % nf];
    else mood = choices[rand() % 9];
    pokeMood_ = mood;
    hasPokeMood_ = true;
    lastMood_ = mood;
    pokeUntil_ = now + (1.1f + (float)(std::min)(3, combo_ - 1) * 0.12f);
    jump_.v = -(210.0f + 28.0f * (float)(std::min)(3, combo_ - 1));
    wide_.v += 7.0f;
    if (mood == LOVE || mood == SHY || mood == LAUGH) blush_.v += 3.0f;
    int n = 3 + (std::min)(5, combo_);
    for (int i = 0; i < n; ++i) {
        Fx f;
        float ang = rndRange(-2.65f, -0.5f);
        float spd = rndRange(46.0f, 104.0f);
        int kr = rand() % 4;
        f.kind = kr == 0 ? 0 : (kr == 1 ? 1 : 2);
        f.x = sx + rndRange(-9.0f, 9.0f);
        f.y = rndRange(-5.0f, 2.0f);
        f.vx = std::cos(ang) * spd;
        f.vy = std::sin(ang) * spd;
        f.age = 0.0f;
        f.life = rndRange(0.55f, 0.95f);
        f.size = rndRange(4.2f, 7.2f);
        f.side = (rand() & 1) ? 1 : -1;
        fx_.push_back(f);
    }
    if (fx_.size() > 36) fx_.erase(fx_.begin(), fx_.end() - 36);
}

void PetFace::pick() {
    static const Mood pool[7] = {HAPPY, WINK, LOVE, STAR, SHY, POUT, SQUINT};
    Mood filtered[7];
    int nf = 0;
    for (int i = 0; i < 7; ++i)
        if (pool[i] != lastMood_) filtered[nf++] = pool[i];
    Mood c = nf > 0 ? filtered[rand() % nf] : pool[rand() % 7];
    mood_ = c;
    lastMood_ = c;
}

bool PetFace::busy() const {
    float now = gclock();
    if (!fx_.empty()) return true;
    if (now < surpriseUntil_ || now < pokeUntil_) return true;
    if (now >= blinkAt_) return true;
    const Spring* sp[] = {&ex_, &ey_, &lh_, &rh_, &tired_, &wide_, &morph_, &blush_, &jump_, &squish_};
    for (const Spring* s : sp)
        if (!s->rest()) return true;
    return false;
}

void PetFace::stepFx(float dt) {
    if (fx_.empty()) return;
    size_t w = 0;
    for (size_t i = 0; i < fx_.size(); ++i) {
        Fx f = fx_[i];
        f.age += dt;
        if (f.age >= f.life) continue;
        f.vy += 62.0f * dt;
        f.vx *= (1.0f - (std::min)(1.0f, 1.4f * dt));
        f.x += f.vx * dt;
        f.y += f.vy * dt;
        fx_[w++] = f;
    }
    fx_.resize(w);
}

float PetFace::stepAnim(bool isNear, float s) {
    float now = gclock();
    float dt = clampf(now - t_, 0.001f, 0.05f);
    t_ = now;
    if (isNear && !wasNear_) pick();
    else if (!isNear && wasNear_) mood_ = DEFAULT;
    wasNear_ = isNear;
    near_ = isNear;
    if (isNear) lastAttention_ = now;

    Mood m = isNear ? mood_ : DEFAULT;
    if (now < surpriseUntil_) m = SURPRISE;
    if (now < pokeUntil_ && hasPokeMood_) m = pokeMood_;
    cur_ = m;

    // 视线始终跟随光标：按"方向 + 距离"算位移，近处轻微、越远越明显
    float dx = lookX_, dy = lookY_;
    float dist = std::sqrt(dx * dx + dy * dy);
    float tx = 0, ty = 0;
    if (dist > 1e-6f) {
        float amp = 0.12f + 0.88f * clampf(dist / (120.0f * s), 0.0f, 1.0f);
        tx = clampf(dx / dist, -1.0f, 1.0f) * amp;
        ty = clampf(dy / dist, -1.0f, 1.0f) * amp;
    }
    if (m == SHY) {
        tx = tx * 0.3f + 0.5f;
        ty = 0.75f;
    }
    ex_.to(tx);
    ey_.to(ty);

    float lhT = 0, rhT = 0;
    if (m == HAPPY || m == LAUGH) { lhT = 1.0f; rhT = 1.0f; }
    else if (m == SHY) { lhT = 0.55f; rhT = 0.55f; }
    else if (m == WINK) { lhT = 0.0f; rhT = 1.0f; }
    lh_.to(lhT);
    rh_.to(rhT);

    tired_.to((now - lastAttention_ > 60.0f && m == DEFAULT) ? 0.55f : 0.0f);
    wide_.to(m == STAR ? 0.3f : (m == SURPRISE ? 0.35f : 0.0f));
    morph_.to((m == LOVE || m == SQUINT || m == POUT) ? 1.0f : 0.0f);
    float bl = 0;
    if (m == SHY) bl = 1.0f;
    else if (m == LOVE) bl = 0.8f;
    else if (m == HAPPY) bl = 0.5f;
    else if (m == LAUGH) bl = 0.6f;
    else if (m == WINK) bl = 0.5f;
    blush_.to(bl);

    Spring* all[] = {&ex_, &ey_, &lh_, &rh_, &tired_, &wide_, &morph_, &blush_, &jump_, &squish_};
    for (Spring* sp : all) sp->step(dt);
    stepFx(dt);

    // 眨眼（特殊表情时不眨）
    float dur = 0.16f + 0.18f * tired_.x;
    if (now >= blinkAt_ + dur) {
        float gap = 2.4f + (std::sin(now * 12.9898f) * 0.5f + 0.5f) * 3.2f;
        blinkAt_ = now + gap * (tired_.x > 0.3f ? 1.6f : 1.0f);
    }
    float b = 0;
    if (blinkAt_ <= now && now < blinkAt_ + dur &&
        (m == DEFAULT || m == POUT || m == SHY || m == STAR)) {
        b = std::sin((now - blinkAt_) / dur * 3.14159265358979f);
    }
    return b;
}

void PetFace::drawFx(Gfx& g, float cx, float cy, float s, float a) {
    for (const Fx& f : fx_) {
        float k = clampf(f.age / f.life, 0.0f, 1.0f);
        float al = a * (1.0f - k * k) * (std::min)(1.0f, f.age / 0.07f);
        if (al <= 0.01f) continue;
        float px = cx + f.x * s;
        float py = cy + f.y * s;
        float sz = f.size * s * (0.72f + 0.35f * std::sin((std::min)(1.0f, k * 3.0f) * 3.14159265f * 0.5f));
        Color col;
        if (f.kind == 0) col = rgba(0xFF6996, al);
        else if (f.kind == 1) col = rgba(0xFFCE60, al);
        else col = theme().dark ? theme().on_color(al) : rgba(0xFF80A8, al);
        if (f.kind == 0) g.fillHeart(px, py, sz, col);
        else if (f.kind == 1) g.fillSparkle(px, py, sz, col);
        else {
            float r = (std::max)(1.0f, sz * 0.24f);
            g.fillEllipse(px, py, r, r, col);
        }
    }
}

void PetFace::draw(Gfx& g, float cx, float cy, float s, float a, float lookX, float lookY, bool isNear) {
    if (a <= 0.02f) return;
    lookX_ = lookX;
    lookY_ = lookY;
    const char* dbgMood = getenv("WISLAND_PET");
    if (dbgMood && *dbgMood) {
        isNear = true;
        if (!strcmp(dbgMood, "default")) mood_ = DEFAULT;
        else if (!strcmp(dbgMood, "happy")) mood_ = HAPPY;
        else if (!strcmp(dbgMood, "wink")) mood_ = WINK;
        else if (!strcmp(dbgMood, "love")) mood_ = LOVE;
        else if (!strcmp(dbgMood, "star")) mood_ = STAR;
        else if (!strcmp(dbgMood, "shy")) mood_ = SHY;
        else if (!strcmp(dbgMood, "pout")) mood_ = POUT;
        else if (!strcmp(dbgMood, "squint")) mood_ = SQUINT;
        else if (!strcmp(dbgMood, "laugh")) mood_ = LAUGH;
    }
    float b = stepAnim(isNear, s);
    float now = gclock();
    Mood m = cur_;
    float tired = clampf(tired_.x, 0.0f, 1.0f);
    float wide = clampf(wide_.x, -0.3f, 1.0f);
    float morph = clampf(morph_.x, 0.0f, 1.0f);
    float lx = ex_.x, ly = ey_.x;
    float bounce = (m == LAUGH) ? std::sin(now * 16.0f) * 1.6f * s : 0.0f;
    float base_w = 11.0f * s, base_h = 15.0f * s, gap = 15.0f * s;
    Color eye_col = theme().text(0.95f * a);
    Color glow_col = theme().on_color(a);
    Color pink = rgba(0xFF5C8A, a);

    // 被戳 / 被按住：整张脸弹跳并压扁，眼睛跟着外扩
    float jump_y = jump_.x * s;
    float sq = clampf(squish_.x, -0.4f, 1.3f);
    bool did_xf = std::fabs(jump_y) > 0.03f || std::fabs(sq) > 0.003f;
    D2D1_MATRIX_3X2_F outerM = D2D1::Matrix3x2F::Identity();
    if (did_xf) {
        float sx = 1.0f + 0.11f * sq, sy = 1.0f - 0.12f * sq;
        // p' = ((p - (cx,cy)) * (sx,sy)) + (cx, cy + jump_y)
        outerM = D2D1::Matrix3x2F::Translation(-cx, -cy) * D2D1::Matrix3x2F::Scale(sx, sy) *
                 D2D1::Matrix3x2F::Translation(cx, cy + jump_y);
        g.xform(outerM);
    }
    // 灵动岛被按压：两眼向外分开（spread）并各自向外倾斜（tilt）
    const float spreadS = spread_ * s * 0.5f;
    const float tilt = tilt_;
    auto restoreOuter = [&]() {
        if (did_xf) g.xform(outerM);
        else g.xformReset();
    };
    float cxs[2] = {0, 0}, cys[2] = {0, 0};
    for (int si = 0; si < 2; ++si) {
        float side = si == 0 ? -1.0f : 1.0f;
        float hap = clampf(side < 0 ? lh_.x : rh_.x, 0.0f, 1.0f);
        float curious = 1.0f + 0.22f * (std::max)(0.0f, lx * side);
        float w = base_w * (1 + 0.12f * wide) * (1 + 0.25f * b);
        float h = base_h * curious * (1 + 0.18f * wide) * (1 - 0.88f * b);
        float ex = cx + side * (gap / 2 + base_w / 2 + spreadS) + lx * 5.0f * s;
        float ey = cy + ly * 5.0f * s + bounce;
        cxs[si] = ex;
        cys[si] = ey;
        if (std::fabs(tilt) > 0.05f) {
            D2D1_MATRIX_3X2_F em = (did_xf ? outerM : D2D1::Matrix3x2F::Identity()) *
                                   D2D1::Matrix3x2F::Translation(-ex, -ey) *
                                   D2D1::Matrix3x2F::Rotation(side * tilt) *
                                   D2D1::Matrix3x2F::Translation(ex, ey);
            g.xform(em);
        }
        float eh = (std::max)(1.6f * s, h);
        float x0 = ex - w / 2, y0 = ey - eh / 2;

        // 光晕：径向渐变（中心 85*a 透明度 → 边缘完全透明），只画在深色主题上
        if (theme().dark && a > 0.05f) {
            Color c1 = (m == LOVE) ? rgba(0xFF5C8A, 85.0f / 255.0f * a)
                                   : Color{glow_col.r, glow_col.g, glow_col.b, 85.0f / 255.0f * a};
            Color c2 = c1;
            c2.a = 0.0f;
            g.fillGlow(ex, ey, w * 0.95f, eh * 0.75f + 3.0f * s, (std::max)(w, eh) * 0.85f, c1, c2);
        }

        // 特殊形状：爱心 / 眯眼 ><
        if (m == LOVE && morph > 0.05f) {
            float pulse = 1.0f + 0.08f * std::sin(now * 7.0f);
            float size = 15.0f * s * pulse * (0.6f + 0.4f * morph);
            g.fillHeart(ex, ey, size, rgba(0xFF5C8A, a * morph));
            restoreOuter();
            continue;
        }
        if (m == SQUINT && morph > 0.05f) {
            float d = -side;
            float k = 5.5f * s * morph;
            std::vector<D2D1_POINT_2F> chev;
            chev.push_back(D2D1::Point2F(ex - d * k, ey - k));
            chev.push_back(D2D1::Point2F(ex + d * k, ey));
            chev.push_back(D2D1::Point2F(ex - d * k, ey + k));
            g.strokePath(chev, 2.6f * s, eye_col);
            restoreOuter();
            continue;
        }

        float rad = (std::min)(w, eh) * 0.42f;
        std::vector<GeoCut> cuts;
        if (tired > 0.01f) {
            GeoCut c;
            c.kind = 1;
            float ch = 2.0f + eh * 0.5f * tired;
            c.cx = ex;
            c.cy = y0 - 2.0f + ch / 2;
            c.rx = w / 2 + 2;
            c.ry = ch / 2;
            cuts.push_back(c);
        }
        if (m == POUT && morph > 0.05f) {
            // 嘟嘴：内侧上眼角斜切出"小眉头"
            GeoCut c;
            c.kind = 1;
            float tx = ex - side * w * 0.1f;
            float ty = y0 + eh * 0.32f * morph;
            c.cx = tx + 0.1f * w;
            c.cy = ty - 0.5f * eh;
            c.rx = 1.1f * w;
            c.ry = 0.5f * eh;
            c.angle = side * -24.0f * morph;
            c.pivot = true;
            c.px = tx;
            c.py = ty;
            cuts.push_back(c);
        }
        if (hap > 0.01f) {
            GeoCut c;
            c.kind = 0;
            float cut_r = w * 0.9f;
            c.cx = ex;
            c.cy = (y0 + eh) + cut_r - eh * 0.62f * hap;
            c.rx = cut_r;
            c.ry = cut_r;
            cuts.push_back(c);
        }
        g.fillRoundedMinus(x0, y0, w, eh, rad, cuts, eye_col);

        if (m == STAR && eh > 6.0f * s) {
            Color sc;
            if (theme().dark) { sc.r = 30 / 255.0f; sc.g = 30 / 255.0f; sc.b = 40 / 255.0f; sc.a = 200.0f / 255.0f * a; }
            else { sc.r = 20 / 255.0f; sc.g = 20 / 255.0f; sc.b = 26 / 255.0f; sc.a = 220.0f / 255.0f * a; }
            g.fillSparkle(ex + 1.4f * s, ey - 2.2f * s, 3.4f * s, sc);
            g.fillSparkle(ex - 2.2f * s, ey + 3.0f * s, 1.6f * s, sc);
        }
        restoreOuter();
    }

    // 腮红
    float bl = clampf(blush_.x, 0.0f, 1.0f);
    if (bl > 0.02f) {
        for (int si = 0; si < 2; ++si) {
            float side = si == 0 ? -1.0f : 1.0f;
            g.fillEllipse(cxs[si] + side * 7.5f * s, cys[si] + base_h * 0.55f, 4.4f * s, 2.4f * s,
                          rgba(0xFF7CA2, 150.0f / 255.0f * bl * a));
        }
    }

    // 嘴
    float mx = cx + lx * 5.0f * s;
    float my = cy + base_h * 0.66f + ly * 3.0f * s + bounce;
    Color mc = theme().text(0.9f * a);
    float msw = 1.8f * s;
    if (m == HAPPY || m == WINK || m == LOVE || m == SHY) {
        float mw = 7.0f * s;
        g.strokePath(quadPts(mx - mw / 2, my, mx, my + 4.2f * s, mx + mw / 2, my), msw, mc);
    } else if (m == LAUGH) {
        float mw = 9.0f * s;
        g.fillQuadClosed(D2D1::Point2F(mx - mw / 2, my - 0.5f * s), D2D1::Point2F(mx, my + 8.5f * s),
                         D2D1::Point2F(mx + mw / 2, my - 0.5f * s), mc);
    } else if (m == STAR || m == SURPRISE) {
        g.fillEllipse(mx, my + 1.5f * s, 2.4f * s, 2.8f * s, mc);
    } else if (m == POUT) {
        std::vector<D2D1_POINT_2F> ln;
        ln.push_back(D2D1::Point2F(mx - 3.0f * s, my + 1.5f * s));
        ln.push_back(D2D1::Point2F(mx + 3.0f * s, my + 1.5f * s));
        g.strokePath(ln, msw, mc);
    } else if (m == SQUINT) {
        float mw = 6.0f * s;
        g.strokePath(quadPts(mx - mw / 2, my, mx, my + 3.5f * s, mx + mw / 2, my), msw, mc);
    }
    if (did_xf) g.xformReset();
    drawFx(g, cx, cy, s, a);
}