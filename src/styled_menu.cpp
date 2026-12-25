#include "styled_menu.h"

#include "theme.h"

#include <windowsx.h>

#include <algorithm>
#include <atomic>
#include <cmath>

namespace {

std::atomic<bool> g_menuCaptureBlocked{false};

const wchar_t* kMenuClass = L"WislandStyledMenu";
constexpr float kPad = 6.0f;
constexpr float kRadius = 14.0f;
constexpr float kItemH = 30.0f;
constexpr float kSepH = 6.0f;
constexpr float kItemRadius = 9.0f;
constexpr float kPadLeft = 14.0f;
constexpr float kPadRight = 22.0f;
constexpr float kCheckW = 16.0f;
constexpr float kShadow = 12.0f;
constexpr float kGap = 5.0f;
constexpr float kChevronW = 18.0f;

bool startsWith(const std::wstring& s, const wchar_t* p) {
    size_t n = wcslen(p);
    return s.size() >= n && s.compare(0, n, p) == 0;
}

void parseItemText(const std::vector<StyledMenuItem>& src, std::vector<std::wstring>& names,
                   std::vector<bool>& checked) {
    names.assign(src.size(), L"");
    checked.assign(src.size(), false);
    for (size_t i = 0; i < src.size(); ++i) {
        if (src[i].separator) continue;
        std::wstring t = src[i].text;
        bool ck = startsWith(t, L"✓");
        if (ck) {
            t.erase(0, 1);
            while (!t.empty() && t[0] == L' ') t.erase(0, 1);
        } else {
            while (!t.empty() && t[0] == L' ') t.erase(0, 1);
        }
        checked[i] = ck;
        names[i] = t;
    }
}

void menuColors(Color& bg, Color& fg, Color& sel, Color& dis) {
    const std::string& n = theme().name;
    if (n == "light") {
        bg = rgba(0xF8F8FA, 245.0f / 255.0f);
        fg = rgba(0x14161C, 1.0f);
        sel = rgba(0x000000, 18.0f / 255.0f);
        dis = rgba(0x808080, 1.0f);
    } else if (n == "rouge") {
        bg = rgba(0x08080A, 245.0f / 255.0f);
        fg = white(1.0f);
        sel = rgba(0xFF7CA2, 90.0f / 255.0f);
        dis = rgba(0x808080, 1.0f);
    } else if (n == "sky") {
        bg = rgba(0xF7EFE1, 248.0f / 255.0f);
        fg = rgba(0x0C2038, 1.0f);
        sel = rgba(0x32ABFD, 70.0f / 255.0f);
        dis = rgba(0x808080, 1.0f);
    } else if (n == "custom" && !theme().dark) {
        bg = rgba(0xF8F8FA, 245.0f / 255.0f);
        fg = rgba(0x14161C, 1.0f);
        sel = rgba(0x000000, 18.0f / 255.0f);
        dis = rgba(0x808080, 1.0f);
    } else {
        bg = rgba(0x242428, 240.0f / 255.0f);
        fg = white(1.0f);
        sel = white(40.0f / 255.0f);
        dis = rgba(0x808080, 1.0f);
    }
}

}  // namespace

bool styledMenuCaptureBlocked() {
    return g_menuCaptureBlocked.load(std::memory_order_relaxed);
}

StyledMenu& StyledMenu::instance() {
    static StyledMenu* s = new StyledMenu();
    return *s;
}

StyledMenu::StyledMenu() = default;

void StyledMenu::ensureGfx() {
    if (!gfxInited_) {
        gfxInited_ = gfx_.init();
    }
}

void StyledMenu::ensureWindow(HWND owner) {
    if (hwnd_) return;
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &StyledMenu::wndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kMenuClass;
    RegisterClassExW(&wc);
    hwnd_ = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE, kMenuClass, L"",
                            WS_POPUP, 0, 0, 1, 1, owner, nullptr, wc.hInstance, this);
}

bool StyledMenu::isOpen() const {
    return hwnd_ && IsWindowVisible(hwnd_);
}

float StyledMenu::mainX() const {
    return kShadow + ((activeSub_ >= 0 && subLeft_) ? (subW_ + kGap) : 0.0f);
}

float StyledMenu::subX() const {
    if (activeSub_ < 0) return 0.0f;
    return subLeft_ ? kShadow : (kShadow + bodyW_ + kGap);
}

int StyledMenu::hitMain(float xDip, float yDip) const {
    float bx = xDip - mainX();
    float by = yDip - kShadow;
    if (bx < 0 || bx > bodyW_ || by < 0 || by > bodyH_) return -1;
    float y = by - kPad + scroll_;
    if (y < 0 || y > contentH_) return -1;
    for (size_t i = 0; i < itemY_.size(); ++i) {
        if (items_[i].separator) continue;
        if (y >= itemY_[i] && y < itemY_[i] + itemH_[i]) return (int)i;
    }
    return -1;
}

int StyledMenu::hitSub(float xDip, float yDip) const {
    if (activeSub_ < 0) return -1;
    float bx = xDip - subX();
    float by = yDip - kShadow;
    if (bx < 0 || bx > subW_ || by < 0 || by > subH_) return -1;
    float y = by - kPad;
    if (y < 0 || y > subContentH_) return -1;
    for (size_t i = 0; i < subYs_.size(); ++i) {
        if (subItems_[i].separator) continue;
        if (y >= subYs_[i] && y < subYs_[i] + subHs_[i]) return (int)i;
    }
    return -1;
}

int StyledMenu::hitItem(float xDip, float yDip) const {
    int m = hitMain(xDip, yDip);
    return m >= 0 ? m : hitSub(xDip, yDip);
}

void StyledMenu::prepareMain() {
    parseItemText(items_, names_, checked_);
}

void StyledMenu::computeLayout() {
    ensureGfx();
    float maxNameW = 0;
    float contentH = 0;
    itemY_.assign(items_.size(), 0);
    itemH_.assign(items_.size(), 0);
    for (size_t i = 0; i < items_.size(); ++i) {
        itemY_[i] = contentH;
        if (items_[i].separator) {
            itemH_[i] = kSepH;
            contentH += kSepH;
            continue;
        }
        itemH_[i] = kItemH;
        float w = gfx_.textWidth(names_[i], 13.0f, 400);
        if (!items_[i].submenu.empty()) w += kChevronW;
        maxNameW = (std::max)(maxNameW, w);
        contentH += kItemH;
    }
    contentH_ = contentH;
    bodyW_ = kPad * 2 + kPadLeft + kCheckW + maxNameW + kPadRight;
    bodyW_ = (std::max)(bodyW_, 96.0f);
    float maxBodyH = 600.0f;
    RECT wa = work_;
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
    maxBodyH = ((float)(wa.bottom - wa.top)) / scale_ - kShadow * 2.0f - 16.0f;
    float fullH = contentH_ + kPad * 2;
    scrollable_ = fullH > maxBodyH;
    bodyH_ = scrollable_ ? maxBodyH : fullH;
}

void StyledMenu::openSub(int idx) {
    if (idx < 0 || idx >= (int)items_.size()) return;
    subItems_ = items_[idx].submenu;
    parseItemText(subItems_, subNames_, subChecked_);
    float maxNameW = 0, contentH = 0;
    subYs_.assign(subItems_.size(), 0);
    subHs_.assign(subItems_.size(), 0);
    for (size_t i = 0; i < subItems_.size(); ++i) {
        subYs_[i] = contentH;
        if (subItems_[i].separator) {
            subHs_[i] = kSepH;
            contentH += kSepH;
            continue;
        }
        subHs_[i] = kItemH;
        float w = gfx_.textWidth(subNames_[i], 13.0f, 400);
        maxNameW = (std::max)(maxNameW, w);
        contentH += kItemH;
    }
    subContentH_ = contentH;
    subW_ = (std::max)(96.0f, kPad * 2 + kPadLeft + kCheckW + maxNameW + kPadRight);
    subH_ = subContentH_ + kPad * 2;
    activeSub_ = idx;
    hoverSub_ = -1;
    layoutWindow();
    render();
}

void StyledMenu::closeSub() {
    activeSub_ = -1;
    hoverSub_ = -1;
    subItems_.clear();
    subNames_.clear();
    subChecked_.clear();
    subYs_.clear();
    subHs_.clear();
    subW_ = subH_ = subContentH_ = 0;
}

void StyledMenu::layoutWindow() {
    int marginPx = (int)std::lround(kShadow * scale_);
    if (activeSub_ >= 0) {
        bool rightFits = (bodyScreenX_ + (int)std::lround((bodyW_ + kGap + subW_) * scale_) <= work_.right - 4);
        subLeft_ = !rightFits;
        if (subLeft_ && bodyScreenX_ - (int)std::lround((kGap + subW_) * scale_) < work_.left + 4) subLeft_ = false;
        winW_ = (int)std::lround((kShadow * 2 + bodyW_ + kGap + subW_) * scale_);
        winH_ = (int)std::lround((kShadow * 2 + (std::max)(bodyH_, subH_)) * scale_);
        int wx = bodyScreenX_ - (int)std::lround(mainX() * scale_);
        int wy = bodyScreenY_ - marginPx;
        SetWindowPos(hwnd_, HWND_TOPMOST, wx, wy, winW_, winH_, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    } else {
        subLeft_ = false;
        winW_ = (int)std::lround(bodyW_ * scale_) + marginPx * 2;
        winH_ = (int)std::lround(bodyH_ * scale_) + marginPx * 2;
        int wx = bodyScreenX_ - marginPx;
        int wy = bodyScreenY_ - marginPx;
        SetWindowPos(hwnd_, HWND_TOPMOST, wx, wy, winW_, winH_, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    }
}

bool StyledMenu::open(HWND owner, std::vector<StyledMenuItem> items, int screenX, int screenY) {
    if (items.empty()) return false;
    close();
    ensureWindow(owner);
    ensureGfx();
    if (!hwnd_ || !gfxInited_) return false;
    owner_ = owner;
    items_ = std::move(items);
    prepareMain();
    hover_ = -1;
    pressed_ = false;
    pressedSub_ = false;
    scroll_ = 0;
    closeSub();

    HDC sdc = GetDC(nullptr);
    int dpiX = GetDeviceCaps(sdc, LOGPIXELSX);
    ReleaseDC(nullptr, sdc);
    scale_ = dpiX > 0 ? (float)dpiX / 96.0f : 1.0f;

    work_ = RECT{0, 0, 1920, 1080};
    MONITORINFO mi{sizeof(mi)};
    POINT pt{screenX, screenY};
    HMONITOR mon = MonitorFromPoint(pt, MONITOR_DEFAULTTOPRIMARY);
    if (mon && GetMonitorInfoW(mon, &mi)) work_ = mi.rcWork;

    computeLayout();

    int bodyWpx = (int)std::lround(bodyW_ * scale_);
    int bodyHpx = (int)std::lround(bodyH_ * scale_);
    int bx = screenX, by = screenY;
    if (bx + bodyWpx > work_.right - 4) bx = work_.right - 4 - bodyWpx;
    if (bx < work_.left + 4) bx = work_.left + 4;
    if (by + bodyHpx > work_.bottom - 4) by = work_.bottom - 4 - bodyHpx;
    if (by < work_.top + 4) by = work_.top + 4;
    bodyScreenX_ = bx;
    bodyScreenY_ = by;
    g_menuCaptureBlocked.store(true, std::memory_order_relaxed);
    layoutWindow();
    render();
    SetCapture(hwnd_);
    return true;
}

void StyledMenu::render() {
    if (!hwnd_ || winW_ <= 0 || winH_ <= 0) return;
    if (!gfx_.beginFrame(winW_, winH_, scale_)) return;
    Color bg, fg, sel, dis;
    menuColors(bg, fg, sel, dis);

    auto drawPanel = [&](const std::vector<StyledMenuItem>& src, const std::vector<std::wstring>& names,
                         const std::vector<bool>& checked, const std::vector<float>& ys,
                         const std::vector<float>& hs, float px, float py, float pw, float ph,
                         float contentH, float scroll, int hover, bool hasChevron) {
        for (int k = 0; k < 6; ++k) {
            float grow = 2.0f + k * 1.8f;
            float a = 0.055f * (1.0f - k / 6.5f);
            gfx_.fillRounded(px - grow, py - grow + 2.0f, pw + grow * 2.0f, ph + grow * 2.0f,
                             kRadius + grow * 0.5f, rgba(0x000000, a));
        }
        gfx_.fillRounded(px, py, pw, ph, kRadius, bg);
        gfx_.pushClip(px + kPad, py + kPad, pw - kPad * 2.0f, ph - kPad * 2.0f);
        float baseX = px + kPad;
        float baseY = py + kPad;
        for (size_t i = 0; i < src.size(); ++i) {
            if (src[i].separator) continue;
            float y = baseY + ys[i] - scroll;
            if (y + hs[i] < baseY - 1 || y > baseY + ph - kPad * 2.0f + 1) continue;
            bool hot = ((int)i == hover) && !src[i].disabled;
            if (hot) gfx_.fillRounded(baseX, y, pw - kPad * 2.0f, hs[i], kItemRadius, sel);
            float tx = baseX + kPadLeft;
            float ty = y;
            if (checked[i])
                gfx_.text(L"✓", tx, ty, kCheckW, hs[i], 13.0f, 500, src[i].disabled ? dis : fg, 0, 1);
            float tw = pw - kPad * 2.0f - kPadLeft - kCheckW - kPadRight;
            bool hasSub = hasChevron && !src[i].submenu.empty();
            if (hasSub) tw -= kChevronW;
            gfx_.text(names[i], tx + kCheckW, ty, tw, hs[i], 13.0f, 400, src[i].disabled ? dis : fg, 0, 1);
            if (hasSub) {
                gfx_.text(L"›", baseX + pw - kPad * 2.0f - kPadRight - kChevronW + 2.0f, ty, kChevronW, hs[i],
                          15.0f, 400, src[i].disabled ? dis : fg, 0, 1);
            }
        }
        gfx_.popClip();
    };

    drawPanel(items_, names_, checked_, itemY_, itemH_, mainX(), kShadow, bodyW_, bodyH_, contentH_, scroll_, hover_, true);
    if (activeSub_ >= 0) {
        drawPanel(subItems_, subNames_, subChecked_, subYs_, subHs_, subX(), kShadow, subW_, subH_, subContentH_, 0.0f,
                  hoverSub_, false);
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

void StyledMenu::close() {
    if (!hwnd_) return;
    g_menuCaptureBlocked.store(false, std::memory_order_relaxed);
    if (!IsWindowVisible(hwnd_)) {
        if (GetCapture() == hwnd_) ReleaseCapture();
        return;
    }
    closing_ = true;
    if (GetCapture() == hwnd_) ReleaseCapture();
    ShowWindow(hwnd_, SW_HIDE);
    closing_ = false;
    hover_ = -1;
    pressed_ = false;
    pressedSub_ = false;
    scroll_ = 0;
    closeSub();
}

LRESULT CALLBACK StyledMenu::wndProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    StyledMenu* self = (StyledMenu*)GetWindowLongPtrW(h, GWLP_USERDATA);
    if (msg == WM_NCCREATE) {
        CREATESTRUCTW* cs = (CREATESTRUCTW*)lp;
        self = (StyledMenu*)cs->lpCreateParams;
        SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)self);
        if (self) self->hwnd_ = h;
    }
    return self ? self->handle(msg, wp, lp) : DefWindowProcW(h, msg, wp, lp);
}

LRESULT StyledMenu::handle(UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;
        case WM_MOUSEMOVE: {
            float x = (float)GET_X_LPARAM(lp) / scale_;
            float y = (float)GET_Y_LPARAM(lp) / scale_;
            lastMouseX_ = x;
            lastMouseY_ = y;
            int sh = hitSub(x, y);
            if (sh >= 0) {
                if (hoverSub_ != sh) {
                    hoverSub_ = sh;
                    if (activeSub_ >= 0) hover_ = activeSub_;
                    render();
                }
                return 0;
            }
            int mh = hitMain(x, y);
            if (mh >= 0) {
                bool need = (mh != hover_) || (hoverSub_ != -1);
                hover_ = mh;
                hoverSub_ = -1;
                if (!items_[mh].submenu.empty()) {
                    if (activeSub_ != mh) openSub(mh);
                    else if (need) render();
                    return 0;
                }
                if (activeSub_ >= 0) {
                    closeSub();
                    layoutWindow();
                }
                if (need || activeSub_ == -1) render();
                return 0;
            }
            // 停在两块面板之间的缝隙：保留子菜单；离开主面板其他区域时清掉悬停
            bool inSubPanel = activeSub_ >= 0 && x >= subX() && x <= subX() + subW_ && y >= kShadow &&
                              y <= kShadow + subH_;
            if (!inSubPanel) {
                if (activeSub_ < 0 && hover_ != -1) {
                    hover_ = -1;
                    render();
                } else if (activeSub_ >= 0 && hoverSub_ != -1) {
                    hoverSub_ = -1;
                    render();
                }
            }
            return 0;
        }
        case WM_LBUTTONDOWN: {
            float x = (float)GET_X_LPARAM(lp) / scale_;
            float y = (float)GET_Y_LPARAM(lp) / scale_;
            int sh = hitSub(x, y);
            int mh = sh >= 0 ? -1 : hitMain(x, y);
            if (sh >= 0) {
                hoverSub_ = sh;
                pressed_ = !subItems_[sh].disabled && !subItems_[sh].separator;
                pressedSub_ = true;
                render();
                return 0;
            }
            if (mh >= 0) {
                hover_ = mh;
                hoverSub_ = -1;
                if (!items_[mh].submenu.empty()) {
                    if (activeSub_ != mh) openSub(mh);
                    pressed_ = false;
                    pressedSub_ = false;
                } else {
                    if (activeSub_ >= 0) {
                        closeSub();
                        layoutWindow();
                    }
                    pressed_ = !items_[mh].disabled && !items_[mh].separator;
                    pressedSub_ = false;
                    render();
                }
                return 0;
            }
            // 点击菜单外：等松开再关闭，期间保持鼠标捕获，避免 WM_LBUTTONUP 漏给下方窗口触发误点击
            pressed_ = false;
            pressedSub_ = false;
            hover_ = -1;
            hoverSub_ = -1;
            render();
            return 0;
        }
        case WM_LBUTTONUP: {
            float x = (float)GET_X_LPARAM(lp) / scale_;
            float y = (float)GET_Y_LPARAM(lp) / scale_;
            int sh = hitSub(x, y);
            int mh = sh >= 0 ? -1 : hitMain(x, y);
            std::function<void()> cb;
            bool fireSub = pressed_ && pressedSub_ && sh >= 0 && sh == hoverSub_ && !subItems_[sh].disabled &&
                           !subItems_[sh].separator;
            bool fireMain = pressed_ && !pressedSub_ && mh >= 0 && mh == hover_ && !items_[mh].disabled &&
                            !items_[mh].separator;
            if (fireSub) {
                cb = subItems_[sh].action;
                close();
                if (cb) cb();
                return 0;
            }
            if (fireMain) {
                if (!items_[mh].submenu.empty()) {
                    pressed_ = false;
                    openSub(mh);
                    return 0;
                }
                cb = items_[mh].action;
                close();
                if (cb) cb();
                return 0;
            }
            // 子菜单打开时点主菜单里的其他行不应直接关闭到丢失选择；若命中子菜单父项则保持展开
            if (activeSub_ >= 0 && mh >= 0 && !items_[mh].submenu.empty()) {
                pressed_ = false;
                return 0;
            }
            close();
            return 0;
        }
        case WM_RBUTTONDOWN:
        case WM_MBUTTONDOWN:
        case WM_CANCELMODE:
            close();
            return 0;
        case WM_MOUSEWHEEL:
            if (scrollable_) {
                int delta = GET_WHEEL_DELTA_WPARAM(wp);
                float maxScroll = (std::max)(0.0f, contentH_ - (bodyH_ - kPad * 2.0f));
                scroll_ = clampf(scroll_ - (float)delta / 120.0f * 38.0f, 0.0f, maxScroll);
                hover_ = hitMain(lastMouseX_, lastMouseY_);
                render();
            }
            return 0;
        case WM_CAPTURECHANGED:
            if (!closing_ && (HWND)lp != hwnd_) close();
            return 0;
        case WM_ACTIVATEAPP:
            return 0;
        case WM_DESTROY:
            g_menuCaptureBlocked.store(false, std::memory_order_relaxed);
            hwnd_ = nullptr;
            return 0;
    }
    return DefWindowProcW(hwnd_, msg, wp, lp);
}