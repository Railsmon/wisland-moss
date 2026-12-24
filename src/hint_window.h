#pragma once
#include <windows.h>

#include <string>

#include "gfx.h"

// 轻度提示气泡（对齐原版 ui/hint.py）：
// 独立顶层分层小窗口（不抢焦点、不吃鼠标），淡入 170ms -> 停留 -> 淡出 220ms，
// 深色半透明圆角药丸 + 白字，用于导航图标悬停提示与首次运行手势提示。
class HintWindow {
public:
    enum Style { Pill, QtToolTip };
    void setStyle(Style s) { style_ = s; }
    void showText(const std::wstring& text, int anchorX, int anchorY, int ms = 2000);
    void hideText(bool fast = true);
    void destroy();
    bool visible() const { return hwnd_ && IsWindowVisible(hwnd_); }

private:
    static LRESULT CALLBACK wndProc(HWND h, UINT msg, WPARAM wp, LPARAM lp);
    LRESULT handle(UINT msg, WPARAM wp, LPARAM lp);
    void ensureWindow();
    void layout(int anchorX, int anchorY);
    void render();
    void tickFade();
    void ensureGfx();

    HWND hwnd_ = nullptr;
    Gfx gfx_;
    bool gfxInited_ = false;
    HDC memDC_ = nullptr;
    HBITMAP dib_ = nullptr;
    void* dibBits_ = nullptr;
    int dibW_ = 0, dibH_ = 0;
    int winW_ = 0, winH_ = 0;
    float scale_ = 1.0f;
    float bodyW_ = 0, bodyH_ = 0;

    std::wstring text_;
    Style style_ = Pill;
    float opacity_ = 0.0f;
    float fadeStartOp_ = 0.0f;
    int mode_ = 0;          // 0 静止 / 1 淡入 / 2 淡出
    ULONGLONG animStart_ = 0;
    int animDur_ = 170;
    ULONGLONG hideAt_ = 0;
};