#pragma once
#include <string>

#include "gfx.h"

// 主题色板（对齐 Python 原版 wisland/ui/theme.py 的 PALETTES / SEMANTIC）
struct Palette {
    bool dark;
    unsigned text;          // 正文色
    float t2, t3;           // 次级 / 弱化透明度
    Color tint;             // 玻璃色调
    bool has_tint2;
    Color tint2;            // 渐变主题的第二段
    Color card, hover, pill, track, fill;
    unsigned pill_fg;
    bool has_pill_fg;
    unsigned on, on_fg, up, down;
    Color rim1, rim2, outline;
    // 自定义皮肤的渐变（主色 → 第二色）；未开渐变时 has_pill2=false
    bool has_pill2 = false;
    Color pill2{};
    unsigned on2 = 0;
};

struct Theme {
    std::string name = "dark";
    std::string semName = "dark";
    std::string mode = "auto";   // 配置里的皮肤模式（auto 时按背景亮度自动切深/浅）
    float lum = 0.5f;            // 平滑后的背景亮度
    double flipSince = 0.0;      // 越过阈值开始计时（秒，0=未计时）
    bool dark = true;
    Palette p;
    // 全局玻璃透明度 0..1（skin.glass_alpha：所有皮肤共用，0 = 完全透明只剩内容）
    float glassA = 1.0f;
    float glassAlpha() const { return glassA; }

    void applyPalette(const std::string& nm);
    void set(const std::string& mode);
    // 自动模式带滞回的亮度采样：dark 亮度>0.64 想转 light，light 亮度<0.42 想转 dark，持续 3 秒才切换
    bool feedLuminance(float l);
    // 自定义皮肤：基调 / 主色 / 可选第二色 / 是否渐变 / 玻璃浓度 0..255
    void setCustom(bool darkBase, unsigned accent, bool hasAccent2, unsigned accent2, bool gradient, int tintAlpha);
    // "auto" 时按身后亮度二选一（此处跟随系统：深色应用默认 dark）
    std::string resolved() const { return name; }

    Color text(float a = 1.0f) const { return ctext(p.text, a); }
    Color text2(float a = 1.0f) const { return ctext(p.text, p.t2 * a); }
    Color text3(float a = 1.0f) const { return ctext(p.text, p.t3 * a); }
    Color on_color(float a = 1.0f) const { return ctext(p.on, a); }
    Color on_fg(float a = 1.0f) const { return ctext(p.on_fg, a); }
    Color card(float a = 1.0f) const { return mul(p.card, a); }
    Color hover_c(float a = 1.0f) const { return mul(p.hover, a); }
    Color active_pill(float a = 1.0f) const { return mul(p.pill, a); }
    Color track_c(float a = 1.0f) const { return mul(p.track, a); }
    Color fill_c(float a = 1.0f) const { return mul(p.fill, a); }
    Color tint_c(float a = 1.0f) const { return mul(p.tint, a); }
    Color rim_top(float a = 1.0f) const { return mul(p.rim1, a); }
    Color rim_bottom(float a = 1.0f) const { return mul(p.rim2, a); }
    Color outline_c(float a = 1.0f) const { return mul(p.outline, a); }
    Color pill_text(float a = 1.0f) const { return p.has_pill_fg ? ctext(p.pill_fg, a) : text(a); }
    Color pill2_c(float a = 1.0f) const { return mul(p.pill2, a); }
    Color on2_c(float a = 1.0f) const { return ctext(p.on2, a); }
    bool grad_fill() const { return p.has_pill2; }
    bool has_tint2() const { return p.has_tint2; }
    Color tint2_c(float a = 1.0f) const { return mul(p.tint2, a); }
    unsigned rgb_on() const { return p.on; }
    unsigned rgb_pill_fg() const { return p.pill_fg; }
    Color up_c(float a = 1.0f) const { return ctext(p.up, a); }
    Color down_c(float a = 1.0f) const { return ctext(p.down, a); }
    Color sem(const char* name, float a = 1.0f) const;

private:
    static Color ctext(unsigned rgb, float a) {
        Color c = rgba(rgb, 1.0f);
        c.a = a;
        return c;
    }
    static Color mul(const Color& c, float k) {
        Color o = c;
        o.a = c.a * k;
        return o;
    }
};

// 全局主题（启动时按 config 的 island.theme 设定）
extern Theme g_theme;

inline Theme& theme() { return g_theme; }

struct Config;
// 按配置应用皮肤（含 skin.custom 自定义皮肤）
void applyThemeFromConfig(const Config& cfg);
bool themeParseHex(const std::string& s, unsigned& rgb);
unsigned themeAutoSecond(unsigned accent);
std::string themeHex(unsigned rgb);
