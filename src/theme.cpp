#include "theme.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>

#include "config.h"

Theme g_theme;

namespace {
// 0xAARRGGBB
Color ac(unsigned argb) {
    Color c;
    c.a = ((argb >> 24) & 0xFF) / 255.0f;
    c.r = ((argb >> 16) & 0xFF) / 255.0f;
    c.g = ((argb >> 8) & 0xFF) / 255.0f;
    c.b = (argb & 0xFF) / 255.0f;
    return c;
}
}  // namespace

void Theme::set(const std::string& m) {
    if (m == "custom") {
        // 保留 setCustom 生成的色板，仅切到自定义名称
        name = "custom";
        mode = "custom";
        return;
    }
    mode = m;
    if (m == "auto") {
        flipSince = 0.0;
        applyPalette("dark");
        return;
    }
    applyPalette((m == "light" || m == "rouge" || m == "sky" || m == "dark") ? m : "dark");
}

bool Theme::feedLuminance(float l) {
    l = clampf(l, 0.0f, 1.0f);
    lum = lum * 0.8f + l * 0.2f;
    if (mode != "auto") return false;
    bool want;
    if (dark && lum > 0.64f) want = false;
    else if (!dark && lum < 0.42f) want = true;
    else want = dark;
    if (want == dark) {
        flipSince = 0.0;
        return false;
    }
    double now = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
    if (flipSince == 0.0) {
        flipSince = now;
        return false;
    }
    if (now - flipSince < 3.0) return false;
    flipSince = 0.0;
    applyPalette(want ? "dark" : "light");
    return true;
}

void Theme::applyPalette(const std::string& nm) {
    name = nm;
    Palette q{};
    if (name == "light") {
        q.dark = false;
        q.text = 0x101218;
        q.t2 = 0.74f; q.t3 = 0.56f;
        q.tint = ac(0x8CEEF0F5u);
        q.has_tint2 = false;
        q.card = ac(0x96FFFFFFu); q.hover = ac(0x0E000000u);
        q.pill = ac(0xFAFFFFFFu); q.track = ac(0x1E000000u); q.fill = ac(0xFFFFFFFFu);
        q.has_pill_fg = false; q.pill_fg = 0;
        q.on = 0x2F6FE0; q.on_fg = 0xFFFFFF; q.up = 0xD42C25; q.down = 0x08875A;
        q.rim1 = ac(0xC8FFFFFFu); q.rim2 = ac(0x3CFFFFFFu); q.outline = ac(0x28000000u);
    } else if (name == "rouge") {
        q.dark = true;
        q.text = 0xFFFFFF;
        q.t2 = 0.70f; q.t3 = 0.50f;
        q.tint = ac(0x94000000u);   // 原版 rouge tint=(0,0,0,148)，约 58% 透明度
        q.has_tint2 = false;
        q.card = ac(0x18FFFFFFu); q.hover = ac(0x22FFFFFFu);
        q.pill = ac(0xEBFF7CA2u); q.has_pill_fg = true; q.pill_fg = 0x000000;
        q.track = ac(0x24FFFFFFu); q.fill = ac(0xFFFF7CA2u);
        q.on = 0xFF7CA2; q.on_fg = 0x000000; q.up = 0xFF7CA2; q.down = 0x5FE0B0;
        q.rim1 = ac(0xAAFF7CA2u); q.rim2 = ac(0x28FF7CA2u); q.outline = ac(0x8C000000u);
    } else if (name == "sky") {
        q.dark = false;
        q.text = 0x0C2038;
        q.t2 = 0.78f; q.t3 = 0.60f;
        q.tint = ac(0x9632ABFDu);
        q.has_tint2 = true; q.tint2 = ac(0xACF7EFE1u);
        q.card = ac(0x69FFFFFFu); q.hover = ac(0x78FFFFFFu);
        q.pill = ac(0xBEFFFFFFu); q.has_pill_fg = false; q.pill_fg = 0;
        q.track = ac(0x220C2038u); q.fill = ac(0xFAFFFFFFu);
        q.on = 0x1667C9; q.on_fg = 0xFFFFFF; q.up = 0xD42C25; q.down = 0x06805A;
        q.rim1 = ac(0xD2FFFFFFu); q.rim2 = ac(0x46FFFFFFu); q.outline = ac(0x3C0C2038u);
    } else {  // dark
        q.dark = true;
        q.text = 0xFFFFFF;
        q.t2 = 0.66f; q.t3 = 0.45f;
        q.tint = ac(0x5C1C1C22u);  // 对齐原版 0.5.3 dark tint=(28,28,34,92)
        q.has_tint2 = false;
        q.card = ac(0x1AFFFFFFu); q.hover = ac(0x1EFFFFFFu);
        q.pill = ac(0x34FFFFFFu); q.has_pill_fg = false; q.pill_fg = 0;
        q.track = ac(0x22FFFFFFu); q.fill = ac(0xEBFFFFFFu);
        q.on = 0x3B82F6; q.on_fg = 0xFFFFFF; q.up = 0xFF5A52; q.down = 0x35C98E;
        q.rim1 = ac(0x3CFFFFFFu); q.rim2 = ac(0x0EFFFFFFu); q.outline = ac(0x46000000u);
    }
    p = q;
    dark = q.dark;
    semName = name;
}

namespace {
Color rgbColor(unsigned rgb, float alpha) {
    Color c;
    c.r = ((rgb >> 16) & 0xFF) / 255.0f;
    c.g = ((rgb >> 8) & 0xFF) / 255.0f;
    c.b = (rgb & 0xFF) / 255.0f;
    c.a = alpha;
    return c;
}
}  // namespace

bool themeParseHex(const std::string& s0, unsigned& rgb) {
    std::string s = s0;
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.erase(s.begin());
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n')) s.pop_back();
    if (!s.empty() && s[0] == '#') s.erase(s.begin());
    if (s.size() == 3) {
        std::string t;
        for (char c : s) { t.push_back(c); t.push_back(c); }
        s = t;
    }
    if (s.size() != 6) return false;
    unsigned v = 0;
    for (char c : s) {
        v <<= 4;
        if (c >= '0' && c <= '9') v |= (unsigned)(c - '0');
        else if (c >= 'a' && c <= 'f') v |= (unsigned)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') v |= (unsigned)(c - 'A' + 10);
        else return false;
    }
    rgb = v;
    return true;
}

std::string themeHex(unsigned rgb) {
    char b[16];
    snprintf(b, sizeof(b), "#%06x", rgb & 0xFFFFFFu);
    return b;
}

// 对齐原版 auto_second：主色派生协调的第二色（色相偏转 +0.09、提亮；接近黑白时给靛蓝）
unsigned themeAutoSecond(unsigned accent) {
    float r = ((accent >> 16) & 0xFF) / 255.0f;
    float g = ((accent >> 8) & 0xFF) / 255.0f;
    float b = (accent & 0xFF) / 255.0f;
    float mx = (std::max)(r, (std::max)(g, b));
    float mn = (std::min)(r, (std::min)(g, b));
    float d = mx - mn;
    float h = 0.0f, s = mx > 0.0f ? d / mx : 0.0f, v = mx;
    if (d > 0.0f) {
        if (mx == r) h = std::fmod((g - b) / d, 6.0f);
        else if (mx == g) h = (b - r) / d + 2.0f;
        else h = (r - g) / d + 4.0f;
        h /= 6.0f;
        if (h < 0.0f) h += 1.0f;
    }
    if (s < 0.12f) { h = 0.58f; s = 0.52f; }
    v = (std::min)(1.0f, (std::max)(0.45f, v * 1.1f));
    h = std::fmod(h + 0.09f, 1.0f);
    float i = std::floor(h * 6.0f);
    float f = h * 6.0f - i;
    float p = v * (1.0f - s);
    float q = v * (1.0f - s * f);
    float t = v * (1.0f - s * (1.0f - f));
    float rr = 0, gg = 0, bb = 0;
    switch (((int)i) % 6) {
        case 0: rr = v; gg = t; bb = p; break;
        case 1: rr = q; gg = v; bb = p; break;
        case 2: rr = p; gg = v; bb = t; break;
        case 3: rr = p; gg = q; bb = v; break;
        case 4: rr = t; gg = p; bb = v; break;
        default: rr = v; gg = p; bb = q; break;
    }
    auto B = [](float x) { return (unsigned)std::lround((std::min)(1.0f, (std::max)(0.0f, x)) * 255.0f); };
    return (B(rr) << 16) | (B(gg) << 8) | B(bb);
}

void Theme::setCustom(bool darkBase, unsigned accent, bool hasAccent2, unsigned accent2, bool gradient,
                      int tintAlpha) {
    set(darkBase ? "dark" : "light");
    Palette q = p;
    tintAlpha = (std::max)(0, (std::min)(255, tintAlpha));
    q.tint.a = tintAlpha / 255.0f;
    unsigned rgb = accent & 0xFFFFFFu;
    float pillA = darkBase ? 238.0f / 255.0f : 250.0f / 255.0f;
    float rimA = darkBase ? 165.0f / 255.0f : 210.0f / 255.0f;
    q.on = rgb;
    q.pill = rgbColor(rgb, pillA);
    q.fill = rgbColor(rgb, 1.0f);
    q.rim1 = rgbColor(rgb, rimA);
    q.rim2 = rgbColor(rgb, 36.0f / 255.0f);
    float lum = (0.299f * ((rgb >> 16) & 0xFF) + 0.587f * ((rgb >> 8) & 0xFF) + 0.114f * (rgb & 0xFF)) / 255.0f;
    unsigned fg = lum > 0.62f ? 0x000000u : 0xFFFFFFu;
    q.pill_fg = fg;
    q.has_pill_fg = true;
    q.on_fg = fg;
    q.has_pill2 = false;
    q.has_tint2 = false;
    q.pill2 = Color{};
    q.on2 = 0;
    if (gradient) {
        unsigned rgb2 = hasAccent2 ? (accent2 & 0xFFFFFFu) : themeAutoSecond(rgb);
        q.pill2 = rgbColor(rgb2, pillA);
        q.on2 = rgb2;
        q.has_pill2 = true;
        q.tint2 = rgbColor(rgb2, (float)std::llround(tintAlpha * 0.42f) / 255.0f);
        q.has_tint2 = true;
    }
    p = q;
    dark = darkBase;
    name = "custom";
    mode = "custom";
    semName = darkBase ? "dark" : "light";
}

void applyThemeFromConfig(const Config& cfg) {
    // 全局玻璃透明度：skin.glass_alpha 0..255（原版 0.5.2 新增，与皮肤模式无关，所有皮肤共用）
    double gaRaw = cfg.root.numOr("skin.glass_alpha", 255.0);
    g_theme.glassA = (float)(std::min)(1.0, (std::max)(0.0, gaRaw / 255.0));
    std::string mode = cfg.root.strOr("island.theme", "auto");
    if (mode == "custom") {
        std::string base = cfg.root.strOr("skin.custom.base", "dark");
        unsigned accent = 0x3B82F6u;
        unsigned tmp = 0;
        if (!themeParseHex(cfg.root.strOr("skin.custom.accent", "#3b82f6"), tmp)) tmp = 0x3B82F6u;
        accent = tmp;
        std::string a2 = cfg.root.strOr("skin.custom.accent2", "");
        bool hasA2 = themeParseHex(a2, tmp);
        unsigned accent2 = hasA2 ? tmp : 0;
        bool grad = cfg.root.boolOr("skin.custom.gradient", false);
        int alpha = (int)std::llround(cfg.root.numOr("skin.custom.tint_alpha", 120.0));
        g_theme.setCustom(base != "light", accent, hasA2, accent2, grad, alpha);
        return;
    }
    g_theme.set(mode);
}

Color Theme::sem(const char* nm, float a) const {
    unsigned rgb = 0x8E8E93;
    std::string n = semName.empty() ? name : semName;
    if (n == "light") {
        if (!strcmp(nm, "ok")) rgb = 0x0A8F63;
        else if (!strcmp(nm, "warn")) rgb = 0xC2620A;
        else if (!strcmp(nm, "danger")) rgb = 0xD42C25;
        else if (!strcmp(nm, "info")) rgb = 0x2F6FE0;
        else if (!strcmp(nm, "purple")) rgb = 0x7C4DDB;
    } else if (n == "rouge") {
        if (!strcmp(nm, "ok")) rgb = 0x5FE0B0;
        else if (!strcmp(nm, "warn")) rgb = 0xFFB454;
        else if (!strcmp(nm, "danger")) rgb = 0xFF6B81;
        else if (!strcmp(nm, "info")) rgb = 0x7CC4FF;
        else if (!strcmp(nm, "purple")) rgb = 0xC79BFF;
    } else if (n == "sky") {
        if (!strcmp(nm, "ok")) rgb = 0x06805A;
        else if (!strcmp(nm, "warn")) rgb = 0xC2620A;
        else if (!strcmp(nm, "danger")) rgb = 0xD42C25;
        else if (!strcmp(nm, "info")) rgb = 0x1667C9;
        else if (!strcmp(nm, "purple")) rgb = 0x6D4BD8;
    } else {
        if (!strcmp(nm, "ok")) rgb = 0x35C98E;
        else if (!strcmp(nm, "warn")) rgb = 0xF59E0B;
        else if (!strcmp(nm, "danger")) rgb = 0xFF5A52;
        else if (!strcmp(nm, "info")) rgb = 0x4F9CFF;
        else if (!strcmp(nm, "purple")) rgb = 0xA78BFA;
    }
    Color c = rgba(rgb, 1.0f);
    c.a = a;
    return c;
}
