#pragma once
#include <windows.h>

#include <functional>
#include <string>
#include <vector>

#include "gfx.h"

class Config;

// 首次启动引导（对齐原版 wisland/ui/onboarding.py 的 4 步轻量向导）
class Onboarding {
public:
    bool create(HINSTANCE inst, Config* cfg, std::function<void()> onApplied,
                std::function<void(const std::string&)> onThemePreview);
    void show();
    void destroy();
    bool visible() const { return hwnd_ && IsWindowVisible(hwnd_); }
    HWND hwnd() const { return hwnd_; }

private:
    struct Hit {
        float x = 0, y = 0, w = 0, h = 0;
        int id = 0;
    };
    struct Pal {
        Color content, card, border, text1, text2, text3, accent, accentHover, onAccent, toggle, off;
    };

    static LRESULT CALLBACK proc(HWND, UINT, WPARAM, LPARAM);
    LRESULT handle(UINT msg, WPARAM wp, LPARAM lp);

    void applyPalette();
    void paint();
    void present();
    void hit(float x, float y, float w, float h, int id);
    int pick(float x, float y) const;
    void onActivate(int id);
    void setStep(int step);
    void next();
    void prev();
    void persist();
    void skip();

    // 页面绘制
    void drawHeader();
    void drawFooter();
    void drawWelcome(float top);
    void drawAppearance(float top);
    void drawDock(float top);
    void drawGuide(float top);
    void drawChoiceCard(float x, float y, float w, float h, const std::wstring& title,
                        const std::wstring& desc, bool selected, bool hasSwatch, int swatchIdx);
    void drawToggleRow(float x, float y, float w, float h, const std::wstring& glyph,
                       const std::wstring& title, const std::wstring& desc, bool on, int hitId);
    void drawTipCard(float x, float y, float w, float h, const std::wstring& title,
                     const std::wstring& text);
    void drawHeroPreview(float x, float y, float w, float h);
    void drawGuideCard(float x, float y, float w, float h, const std::wstring& glyph,
                       const std::wstring& title, const std::wstring& desc);

    HINSTANCE inst_ = nullptr;
    Config* cfg_ = nullptr;
    HWND hwnd_ = nullptr;
    Gfx gfx_;
    float dpi_ = 1.0f;
    int w_ = 700, h_ = 540;
    bool painting_ = false;
    Pal pal_;

    int step_ = 0;
    std::string edge_ = "top";
    std::string theme_ = "auto";
    bool dockOn_ = false;
    bool autoOn_ = false;
    bool auto0_ = false;
    bool trackingMouse_ = false;

    std::vector<Hit> hits_;
    int hoverId_ = 0;
    int pressId_ = 0;

    std::function<void()> onApplied_;
    std::function<void(const std::string&)> onThemePreview_;
};