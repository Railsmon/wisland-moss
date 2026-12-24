#include "hint_window.h"

#include <algorithm>
#include <cmath>

namespace {
const wchar_t* kHintClass = L"WislandHint";
constexpr float kPadX = 13.0f;
constexpr float kPadY = 8.0f;
constexpr float kFontPx = 12.0f;
constexpr float kTextH = 18.0f;
}

void HintWindow::ensureGfx() {
    if (!gfxInited_) gfxInited_ = gfx_.init();
}

void HintWindow::ensureWindow() {
    if (hwnd_) return;
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &HintWindow::wndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kHintClass;
    RegisterClassExW(&wc);
    hwnd_ = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_TOPMOST,
                            kHintClass, L"", WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, wc.hInstance, this);
}

void HintWindow::layout(int anchorX, int anchorY) {
    HDC sdc = GetDC(nullptr);
    int dpiX = GetDeviceCaps(sdc, LOGPIXELSX);
    ReleaseDC(nullptr, sdc);
    scale_ = dpiX > 0 ? (float)dpiX / 96.0f : 1.0f;

    winW_ = (int)std::lround(bodyW_ * scale_);
    winH_ = (int)std::lround(bodyH_ * scale_);

    RECT wa{0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
    MONITORINFO mi{sizeof(mi)};
    POINT pt{anchorX, anchorY};
    HMONITOR mon = MonitorFromPoint(pt, MONITOR_DEFAULTTOPRIMARY);
    if (mon && GetMonitorInfoW(mon, &mi)) wa = mi.rcWork;
    int x, y;
    const int m = (int)std::lround(8 * scale_);
    if (style_ == QtToolTip) {
        // 对齐 QToolTip::showText(QCursor.pos(), ...)：默认出现在光标右下，越界时翻转/夹回屏幕
        x = anchorX + (int)std::lround(2 * scale_);
        y = anchorY + (int)std::lround(20 * scale_);
        if (x + winW_ > wa.right - m) x = anchorX - winW_ - (int)std::lround(2 * scale_);
        if (y + winH_ > wa.bottom - m) y = anchorY - winH_ - (int)std::lround(2 * scale_);
        x = (std::max)((int)wa.left + m, (std::min)(x, (int)wa.right - winW_ - m));
        y = (std::max)((int)wa.top + m, (std::min)(y, (int)wa.bottom - winH_ - m));
    } else {
        x = anchorX - winW_ / 2;
        y = anchorY + (int)std::lround(20 * scale_);
        if (y + winH_ > wa.bottom) y = anchorY - winH_ - (int)std::lround(18 * scale_);
        x = (std::max)((int)wa.left + m, (std::min)(x, (int)wa.right - winW_ - m));
        if (y < wa.top + m) y = wa.top + m;
    }
    SetWindowPos(hwnd_, HWND_TOPMOST, x, y, winW_, winH_, SWP_NOACTIVATE | SWP_SHOWWINDOW);
}

void HintWindow::showText(const std::wstring& text, int anchorX, int anchorY, int ms) {
    std::wstring t = text;
    while (!t.empty() && (t.front() == L' ' || t.front() == L'\t' || t.front() == L'\r' || t.front() == L'\n'))
        t.erase(t.begin());
    while (!t.empty() && (t.back() == L' ' || t.back() == L'\t' || t.back() == L'\r' || t.back() == L'\n'))
        t.pop_back();
    if (t.empty()) {
        hideText();
        return;
    }
    ensureWindow();
    ensureGfx();
    if (!hwnd_ || !gfxInited_) return;

    text_ = t;
    if (style_ == QtToolTip) {
        // Qt QToolTip 默认：9pt 常规字重、浅色底、细灰边框、4px 圆角、6/4 内边距
        float tw = gfx_.textWidth(text_, kFontPx, 400);
        bodyW_ = std::ceil(tw + 6.0f * 2.0f);
        bodyH_ = 17.0f + 4.0f * 2.0f;
    } else {
        float tw = gfx_.textWidth(text_, kFontPx, 600);
        bodyW_ = std::ceil(tw + kPadX * 2.0f + 6.0f);
        bodyH_ = kTextH + kPadY * 2.0f;  // 34
    }
    layout(anchorX, anchorY);

    fadeStartOp_ = opacity_;
    animStart_ = GetTickCount64();
    animDur_ = 170;
    mode_ = 1;
    hideAt_ = animStart_ + (ULONGLONG)(std::max)(600, ms);
    SetTimer(hwnd_, 1, 15, nullptr);
    render();
}

void HintWindow::hideText(bool fast) {
    if (!hwnd_ || !IsWindowVisible(hwnd_)) return;
    if (mode_ == 2) return;
    fadeStartOp_ = opacity_;
    animStart_ = GetTickCount64();
    animDur_ = fast ? 120 : 220;
    mode_ = 2;
    SetTimer(hwnd_, 1, 15, nullptr);
}

void HintWindow::tickFade() {
    if (!hwnd_) return;
    ULONGLONG now = GetTickCount64();
    if (mode_ == 1) {
        float p = animDur_ > 0 ? (float)(now - animStart_) / (float)animDur_ : 1.0f;
        if (p >= 1.0f) {
            opacity_ = 1.0f;
            mode_ = 0;
        } else {
            opacity_ = fadeStartOp_ + (1.0f - fadeStartOp_) * p;
        }
        if (mode_ == 0 && now >= hideAt_) {
            fadeStartOp_ = opacity_;
            animStart_ = now;
            animDur_ = 220;
            mode_ = 2;
        }
    } else if (mode_ == 2) {
        float p = animDur_ > 0 ? (float)(now - animStart_) / (float)animDur_ : 1.0f;
        if (p >= 1.0f) {
            opacity_ = 0.0f;
            mode_ = 0;
            KillTimer(hwnd_, 1);
            ShowWindow(hwnd_, SW_HIDE);
            return;
        }
        opacity_ = fadeStartOp_ * (1.0f - p);
    } else {
        if (now >= hideAt_) {
            fadeStartOp_ = opacity_;
            animStart_ = now;
            animDur_ = 220;
            mode_ = 2;
        } else if (!IsWindowVisible(hwnd_)) {
            KillTimer(hwnd_, 1);
            return;
        }
    }
    render();
}

void HintWindow::render() {
    if (!hwnd_ || winW_ <= 0 || winH_ <= 0) return;
    if (!gfx_.beginFrame(winW_, winH_, scale_)) return;
    float op = (std::max)(0.0f, (std::min)(1.0f, opacity_));
    if (style_ == QtToolTip) {
        gfx_.fillRounded(0.5f, 0.5f, bodyW_ - 1.0f, bodyH_ - 1.0f, 4.0f, rgba(0xFAFAFA, op));
        gfx_.strokeRounded(0.5f, 0.5f, bodyW_ - 1.0f, bodyH_ - 1.0f, 4.0f, 1.0f, rgba(0xB0B0B0, op));
        gfx_.text(text_, 6.0f, 0.0f, bodyW_ - 12.0f, bodyH_, kFontPx, 400, rgba(0x1A1A1A, op), 1, 1);
    } else {
        float rad = bodyH_ / 2.0f;
        gfx_.fillRounded(0.5f, 0.5f, bodyW_ - 1.0f, bodyH_ - 1.0f, rad, rgba(0x101216, 236.0f / 255.0f * op));
        gfx_.strokeRounded(0.5f, 0.5f, bodyW_ - 1.0f, bodyH_ - 1.0f, rad, 1.0f, rgba(0xFFFFFF, 40.0f / 255.0f * op));
        gfx_.text(text_, kPadX, 0.0f, bodyW_ - kPadX * 2.0f, bodyH_, kFontPx, 600, rgba(0xEBEEF5, op), 1, 1);
    }
    gfx_.endFrame();

    if (!memDC_) memDC_ = CreateCompatibleDC(nullptr);
    if (dibW_ != winW_ || dibH_ != winH_) {
        if (dib_) DeleteObject(dib_);
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bi.bmiHeader.biWidth = winW_;
        bi.bmiHeader.biHeight = -winH_;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        dib_ = CreateDIBSection(memDC_, &bi, DIB_RGB_COLORS, &dibBits_, nullptr, 0);
        SelectObject(memDC_, dib_);
        dibW_ = winW_;
        dibH_ = winH_;
    }
    if (!dibBits_ || !gfx_.copyTo(dibBits_, winW_ * 4)) return;
    RECT wr{};
    GetWindowRect(hwnd_, &wr);
    POINT dst{wr.left, wr.top};
    SIZE sz{winW_, winH_};
    POINT src{0, 0};
    HDC sdc = GetDC(nullptr);
    BLENDFUNCTION bf{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
    UpdateLayeredWindow(hwnd_, sdc, &dst, &sz, memDC_, &src, 0, &bf, ULW_ALPHA);
    ReleaseDC(nullptr, sdc);
}

void HintWindow::destroy() {
    if (hwnd_) {
        KillTimer(hwnd_, 1);
        DestroyWindow(hwnd_);
        hwnd_ = nullptr;
    }
    if (dib_) {
        DeleteObject(dib_);
        dib_ = nullptr;
        dibBits_ = nullptr;
    }
    if (memDC_) {
        DeleteDC(memDC_);
        memDC_ = nullptr;
    }
    if (gfxInited_) {
        gfx_.shutdown();
        gfxInited_ = false;
    }
}

LRESULT CALLBACK HintWindow::wndProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    HintWindow* self = (HintWindow*)GetWindowLongPtrW(h, GWLP_USERDATA);
    if (msg == WM_NCCREATE) {
        CREATESTRUCTW* cs = (CREATESTRUCTW*)lp;
        self = (HintWindow*)cs->lpCreateParams;
        SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)self);
        if (self) self->hwnd_ = h;
    }
    return self ? self->handle(msg, wp, lp) : DefWindowProcW(h, msg, wp, lp);
}

LRESULT HintWindow::handle(UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_TIMER && wp == 1) {
        tickFade();
        return 0;
    }
    if (msg == WM_DESTROY) {
        hwnd_ = nullptr;
        return 0;
    }
    return DefWindowProcW(hwnd_, msg, wp, lp);
}