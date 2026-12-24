#include "overlay.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <cwchar>

#include "config.h"
#include "json.h"
#include "live_text.h"
#include "styled_menu.h"

namespace {

using GetDpiForWindowFn = UINT(WINAPI*)(HWND);

UINT overlayDpi(HWND h) {
    static GetDpiForWindowFn fn = nullptr;
    static bool tried = false;
    if (!tried) {
        tried = true;
        HMODULE u = GetModuleHandleW(L"user32.dll");
        if (u) fn = (GetDpiForWindowFn)GetProcAddress(u, "GetDpiForWindow");
    }
    if (fn && h) {
        UINT d = fn(h);
        if (d > 0) return d;
    }
    return 96;
}

bool parseRgb(const std::string& s0, unsigned& rgb) {
    std::string s = s0;
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.erase(s.begin());
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n')) s.pop_back();
    if (!s.empty() && s[0] == '#') s.erase(s.begin());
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

std::wstring wFromU8(const std::string& s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n);
    return w;
}

std::string u8FromW(const std::wstring& w) {
    if (w.empty()) return "";
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
}

bool isSpaceW(wchar_t c) {
    return c == L' ' || c == L'\t' || c == L'\r' || c == L'\n' || c == 0x3000 || c == 0x00A0 ||
           (c >= 0x2000 && c <= 0x200A) || c == 0x202F || c == 0x205F;
}

bool isBreakChar(wchar_t c) {
    if (isSpaceW(c)) return true;
    switch (c) {
        case L'、': case L'。': case L'，': case L'．': case L'！': case L'？':
        case L',': case L'.': case L'!': case L'?': case L';': case L'；': case L'：': case L':':
            return true;
        default:
            return false;
    }
}

Color hexColor(unsigned rgb, float a) {
    Color c;
    c.r = ((rgb >> 16) & 0xFF) / 255.0f;
    c.g = ((rgb >> 8) & 0xFF) / 255.0f;
    c.b = (rgb & 0xFF) / 255.0f;
    c.a = a;
    return c;
}

}  // namespace

SubtitleOverlay::~SubtitleOverlay() { destroy(); }

bool SubtitleOverlay::create(Config* cfg) {
    if (hwnd_) return true;
    cfg_ = cfg;
    if (!gfx_.init()) return false;
    gfxReady_ = true;
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &SubtitleOverlay::proc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = L"WislandCppSubtitleOverlay";
    RegisterClassExW(&wc);
    hwnd_ = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE,
                            wc.lpszClassName, L"灵动moss 悬浮字幕", WS_POPUP, 0, 0, 1, 1, nullptr, nullptr,
                            wc.hInstance, this);
    if (!hwnd_) return false;
    readCfg();
    loadAnchorFromCfg();
    applyClickThrough();
    return true;
}

void SubtitleOverlay::destroy() {
    if (hwnd_) {
        ShowWindow(hwnd_, SW_HIDE);
        DestroyWindow(hwnd_);
        hwnd_ = nullptr;
    }
    shown_ = false;
    if (gfxReady_) {
        gfx_.shutdown();
        gfxReady_ = false;
    }
}

float SubtitleOverlay::dpiScale() const {
    return (float)overlayDpi(hwnd_) / 96.0f;
}

void SubtitleOverlay::readCfg() {
    if (!cfg_) return;
    enabled_ = cfg_->root.boolOr("live.overlay.enabled", true);
    std::string fam = cfg_->root.strOr("live.overlay.font_family", "Microsoft YaHei UI");
    std::wstring wf = wFromU8(fam);
    if (wf.empty()) wf = L"Microsoft YaHei UI";
    fontFamily_ = wf;
    fontSize_ = (int)std::lround(cfg_->root.numOr("live.overlay.font_size", 30.0));
    fontSize_ = (std::max)(10, (std::min)(120, fontSize_));
    unsigned rgb = 0;
    if (!parseRgb(cfg_->root.strOr("live.overlay.fill_color", "#FFFFFF"), rgb)) rgb = 0xFFFFFF;
    fillRgb_ = rgb;
    if (!parseRgb(cfg_->root.strOr("live.overlay.outline_color", "#000000"), rgb)) rgb = 0x000000;
    outlineRgb_ = rgb;
    outlineWidth_ = (int)std::lround(cfg_->root.numOr("live.overlay.outline_width", 3.0));
    outlineWidth_ = (std::max)(0, (std::min)(16, outlineWidth_));
    showJp_ = cfg_->root.boolOr("live.overlay.show_jp", true);
    smartSplit_ = cfg_->root.boolOr("live.overlay.smart_split", true);
    clickThrough_ = cfg_->root.boolOr("live.overlay.click_through", false);
}

void SubtitleOverlay::loadAnchorFromCfg() {
    hasAnchor_ = false;
    if (!cfg_) return;
    double x = cfg_->root.numOr("live.overlay.x", -1.0);
    double y = cfg_->root.numOr("live.overlay.y", -1.0);
    if (x >= 0 && y >= 0) {
        anchorCx_ = (float)x;
        anchorBy_ = (float)y;
        hasAnchor_ = true;
    }
}

void SubtitleOverlay::defaultAnchor(float& cx, float& by) const {
    RECT wa{0, 0, 1920, 1080};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
    float d = dpiScale();
    float lw = (float)(wa.right - wa.left) / d;
    float lh = (float)(wa.bottom - wa.top) / d;
    cx = (float)(wa.left + wa.right) * 0.5f / d;
    by = (float)wa.bottom / d - (std::max)(48.0f, std::round(lh * 0.065f));
    (void)lw;
}

void SubtitleOverlay::applyClickThrough() {
    if (!hwnd_) return;
    LONG ex = GetWindowLongW(hwnd_, GWL_EXSTYLE);
    LONG nw = clickThrough_ ? (ex | WS_EX_TRANSPARENT) : (ex & ~WS_EX_TRANSPARENT);
    if (nw != ex) {
        SetWindowLongW(hwnd_, GWL_EXSTYLE, nw);
        SetWindowPos(hwnd_, nullptr, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    }
}

bool SubtitleOverlay::shouldShow() const {
    if (!enabled_) return false;
    if (!running_ && !previewOn_) return false;
    std::wstring j, z;
    if (previewOn_ && !running_) {
        j = showJp_ ? pvJp_ : L"";
        z = pvZh_;
    } else {
        j = showJp_ ? jp_ : L"";
        z = zh_;
    }
    auto nonBlank = [](const std::wstring& s) {
        for (wchar_t c : s)
            if (c != L' ' && c != L'\t' && c != L'\r' && c != L'\n' && c != L'\x3000') return true;
        return false;
    };
    return nonBlank(j) || nonBlank(z);
}

void SubtitleOverlay::buildLines(const std::wstring& text0, float px, int weight, bool main, float maxW,
                                 bool smart, std::vector<std::wstring>& out) const {
    // 去掉首尾空白（含全角空格、不换行空格等 Unicode 空白）
    size_t a = 0, b = text0.size();
    while (a < b && isSpaceW(text0[a])) ++a;
    while (b > a && isSpaceW(text0[b - 1])) --b;
    if (a >= b) return;
    std::wstring text = text0.substr(a, b - a);
    size_t pos = 0;
    while (pos < text.size()) {
        size_t nl = text.find(L'\n', pos);
        std::wstring seg = (nl == std::wstring::npos) ? text.substr(pos) : text.substr(pos, nl - pos);
        pos = (nl == std::wstring::npos) ? text.size() : nl + 1;
        if (seg.empty()) continue;
        // 直接调用从原版 live/sentence.py 逐函数转写的排版实现：
        // smart=true 按句末标点成行、句内按小句边界折行并做行宽均衡 DP；false 退回旧的逐字硬折。
        std::vector<std::wstring> wrapped = live_text::wrapByWidth(
            seg, L"", [&](const std::wstring& t) { return gfx_.textWidth(t, px, weight); }, maxW, smart);
        for (const auto& ln : wrapped)
            if (!ln.empty()) out.push_back(ln);
    }
}

void SubtitleOverlay::relayout() {
    if (!hwnd_) return;
    float d = dpiScale();
    RECT wa{0, 0, 1920, 1080};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
    float availW = (float)(wa.right - wa.left) / d;
    float availH = (float)(wa.bottom - wa.top) / d;
    float ow = (float)outlineWidth_;
    float padXg = (std::max)(22.0f, std::round((float)fontSize_ * 0.55f)) + ow;
    float maxContentW = (std::max)(220.0f, std::round(availW * 0.86f) - 2.0f * padXg);

    std::wstring j = (previewOn_ && !running_) ? (showJp_ ? pvJp_ : L"") : (showJp_ ? jp_ : L"");
    std::wstring z = (previewOn_ && !running_) ? pvZh_ : zh_;
    float zhPx = (float)fontSize_;
    float jpPx = (std::max)(10.0f, std::round((float)fontSize_ * 0.62f));
    std::vector<std::wstring> jl, zl;
    if (!j.empty()) buildLines(j, jpPx, 500, false, maxContentW, smartSplit_, jl);
    if (!z.empty()) buildLines(z, zhPx, 600, true, maxContentW, smartSplit_, zl);
    if (!jl.empty() && !zl.empty()) {
        if (jl.size() > 2) jl.erase(jl.begin(), jl.end() - 2);
        if (zl.size() > 3) zl.erase(zl.begin(), zl.end() - 3);
    } else {
        if (jl.size() > 3) jl.erase(jl.begin(), jl.end() - 3);
        if (zl.size() > 3) zl.erase(zl.begin(), zl.end() - 3);
    }
    float gap = (std::max)(4.0f, std::round((float)fontSize_ * 0.24f));
    lines_.clear();
    bool hasPrev = false;
    for (const auto& t : jl) {
        OvLine ln;
        ln.text = t;
        ln.px = jpPx;
        ln.weight = 500;
        ln.main = false;
        ln.w = gfx_.textWidth(t, jpPx, 500);
        ln.lh = std::ceil(jpPx * 1.36f);
        ln.gapBefore = 0.0f;
        lines_.push_back(ln);
        hasPrev = true;
    }
    for (const auto& t : zl) {
        OvLine ln;
        ln.text = t;
        ln.px = zhPx;
        ln.weight = 600;
        ln.main = true;
        ln.w = gfx_.textWidth(t, zhPx, 600);
        ln.lh = std::ceil(zhPx * 1.36f);
        ln.gapBefore = (hasPrev && !jl.empty()) ? gap : 0.0f;
        lines_.push_back(ln);
        hasPrev = true;
    }
    float contentW = 0.0f, contentH = 0.0f;
    for (const auto& ln : lines_) {
        contentW = (std::max)(contentW, ln.w);
        contentH += ln.lh + ln.gapBefore;
    }
    padX_ = padXg;
    padY_ = (std::max)(10.0f, std::round((float)fontSize_ * 0.26f)) + ow;
    wLogical_ = (std::min)(availW, (std::max)(120.0f, std::round(contentW + padX_ * 2.0f)));
    hLogical_ = (std::min)(availH, (std::max)(40.0f, std::round(contentH + padY_ * 2.0f)));

    float cx, by;
    if (hasAnchor_) {
        cx = anchorCx_;
        by = anchorBy_;
    } else {
        defaultAnchor(cx, by);
    }
    // 锚点落在哪块屏幕，就用哪块屏幕的工作区夹紧
    POINT anchorPx{(LONG)std::lround(cx * d), (LONG)std::lround(by * d)};
    HMONITOR mon = MonitorFromPoint(anchorPx, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    float ml = (float)wa.left / d, mr = (float)wa.right / d, mt = (float)wa.top / d, mb = (float)wa.bottom / d;
    if (mon && GetMonitorInfoW(mon, &mi)) {
        ml = (float)mi.rcWork.left / d;
        mr = (float)mi.rcWork.right / d;
        mt = (float)mi.rcWork.top / d;
        mb = (float)mi.rcWork.bottom / d;
    }
    float half = wLogical_ * 0.5f;
    cx = (std::min)((std::max)(ml + half, cx), mr - half);
    by = (std::min)((std::max)(mt + hLogical_, by), mb);
    winX_ = std::round(cx - half);
    winY_ = std::round(by - hLogical_);
    anchorCx_ = cx;
    anchorBy_ = by;
    hasAnchor_ = true;

    int pw = (std::max)(1, (int)std::lround(wLogical_ * d));
    int ph = (std::max)(1, (int)std::lround(hLogical_ * d));
    int px = (int)std::lround(winX_ * d);
    int py = (int)std::lround(winY_ * d);
    SetWindowPos(hwnd_, HWND_TOPMOST, px, py, pw, ph, SWP_NOACTIVATE);
}

void SubtitleOverlay::paint() {
    if (!hwnd_ || !gfxReady_ || lines_.empty()) return;
    float d = dpiScale();
    int pw = (std::max)(1, (int)std::lround(wLogical_ * d));
    int ph = (std::max)(1, (int)std::lround(hLogical_ * d));
    gfx_.setFamily(fontFamily_);
    if (!gfx_.beginFrame(pw, ph, d)) return;
    Color fill = hexColor(fillRgb_, 1.0f);
    Color outline = hexColor(outlineRgb_, 1.0f);
    float y = padY_;
    float ow = (float)outlineWidth_;
    for (const auto& ln : lines_) {
        y += ln.gapBefore;
        float x = padX_;
        float ww = (std::max)(1.0f, wLogical_ - padX_ * 2.0f);
        if (ow > 0.0f) {
            // 描边：围绕字形一圈画描边色（八方向 + 斜向加密），再用字内颜色盖回
            const int N = 12;
            for (int k = 0; k < N; ++k) {
                float ang = (float)k * 6.28318530718f / (float)N;
                float dx = std::cos(ang) * ow;
                float dy = std::sin(ang) * ow;
                gfx_.text(ln.text, x + dx, y + dy, ww, ln.lh, ln.px, ln.weight, outline, 1, 1);
            }
        }
        gfx_.text(ln.text, x, y, ww, ln.lh, ln.px, ln.weight, fill, 1, 1);
        y += ln.lh;
    }
    gfx_.endFrame();

    HDC sdc = GetDC(nullptr);
    HDC mdc = CreateCompatibleDC(sdc);
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = pw;
    bi.bmiHeader.biHeight = -ph;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP hbm = CreateDIBSection(sdc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!hbm || !bits) {
        if (hbm) DeleteObject(hbm);
        DeleteDC(mdc);
        ReleaseDC(nullptr, sdc);
        return;
    }
    HGDIOBJ old = SelectObject(mdc, hbm);
    gfx_.copyTo(bits, pw * 4);
    POINT dst{(int)std::lround(winX_ * d), (int)std::lround(winY_ * d)};
    SIZE sz{pw, ph};
    POINT src{0, 0};
    BLENDFUNCTION bf{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
    UpdateLayeredWindow(hwnd_, sdc, &dst, &sz, mdc, &src, 0, &bf, ULW_ALPHA);
    SelectObject(mdc, old);
    DeleteObject(hbm);
    DeleteDC(mdc);
    ReleaseDC(nullptr, sdc);
}

void SubtitleOverlay::sync() {
    if (!hwnd_) return;
    if (!shouldShow()) {
        if (shown_) {
            ShowWindow(hwnd_, SW_HIDE);
            shown_ = false;
        }
        return;
    }
    relayout();
    paint();
    applyClickThrough();
    if (!shown_) {
        ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
        shown_ = true;
        SetWindowPos(hwnd_, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
}

void SubtitleOverlay::moveTo(float xLogical, float yLogical, bool save) {
    if (!hwnd_) return;
    float d = dpiScale();
    POINT centerPx{(LONG)std::lround((xLogical + wLogical_ * 0.5f) * d),
                   (LONG)std::lround((yLogical + hLogical_ * 0.5f) * d)};
    HMONITOR mon = MonitorFromPoint(centerPx, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    float ml = 0, mt = 0, mr = 1920, mb = 1080;
    if (mon && GetMonitorInfoW(mon, &mi)) {
        ml = (float)mi.rcWork.left / d;
        mr = (float)mi.rcWork.right / d;
        mt = (float)mi.rcWork.top / d;
        mb = (float)mi.rcWork.bottom / d;
    }
    float x = (std::min)((std::max)(ml, xLogical), mr - wLogical_);
    float y = (std::min)((std::max)(mt, yLogical), mb - hLogical_);
    winX_ = std::round(x);
    winY_ = std::round(y);
    anchorCx_ = winX_ + wLogical_ * 0.5f;
    anchorBy_ = winY_ + hLogical_;
    hasAnchor_ = true;
    int px = (int)std::lround(winX_ * d), py = (int)std::lround(winY_ * d);
    int pw = (std::max)(1, (int)std::lround(wLogical_ * d));
    int ph = (std::max)(1, (int)std::lround(hLogical_ * d));
    SetWindowPos(hwnd_, HWND_TOPMOST, px, py, pw, ph, SWP_NOACTIVATE);
    if (save && cfg_) {
        cfg_->root.set("live.overlay.x", js::Value::number((double)std::lround(anchorCx_)));
        cfg_->root.set("live.overlay.y", js::Value::number((double)std::lround(anchorBy_)));
        cfg_->save();
    }
    if (shown_) paint();
}

void SubtitleOverlay::resetPosition() {
    hasAnchor_ = false;
    if (cfg_) {
        cfg_->root.set("live.overlay.x", js::Value::number(-1));
        cfg_->root.set("live.overlay.y", js::Value::number(-1));
        cfg_->save();
    }
    if (shown_ || running_ || previewOn_) sync();
}

void SubtitleOverlay::setRunning(bool on) {
    running_ = on;
    if (!on) {
        jp_.clear();
        zh_.clear();
        previewOn_ = false;
        if (hwnd_) {
            KillTimer(hwnd_, 1);
            KillTimer(hwnd_, 2);
        }
    }
    sync();
}

void SubtitleOverlay::setJp(const std::wstring& jp, bool clearZh) {
    previewOn_ = false;
    if (hwnd_) {
        KillTimer(hwnd_, 1);
        KillTimer(hwnd_, 2);
    }
    jp_ = jp;
    if (clearZh) zh_.clear();
    sync();
}

void SubtitleOverlay::setZh(const std::wstring& zh) {
    previewOn_ = false;
    if (hwnd_) {
        KillTimer(hwnd_, 1);
        KillTimer(hwnd_, 2);
    }
    zh_ = zh;
    sync();
}

void SubtitleOverlay::clear() {
    jp_.clear();
    zh_.clear();
    previewOn_ = false;
    if (hwnd_) KillTimer(hwnd_, 1);
    sync();
}

void SubtitleOverlay::applyCfg() {
    readCfg();
    if (!hasAnchor_) loadAnchorFromCfg();
    applyClickThrough();
    if (shown_) {
        if (!shouldShow()) sync();
        else {
            relayout();
            paint();
        }
    } else {
        sync();
    }
}

void SubtitleOverlay::refreshNow() {
    applyCfg();
    sync();
}

void SubtitleOverlay::preview() {
    readCfg();
    if (!enabled_ && getenv("WISLAND_OVERLAY_PREVIEW")) enabled_ = true;
    if (!enabled_ || !hwnd_) return;
    if (running_) {
        applyClickThrough();
        relayout();
        paint();
        return;
    }
    KillTimer(hwnd_, 2);
    SetTimer(hwnd_, 2, 420, nullptr);
}

void SubtitleOverlay::setEnabled(bool on) {
    if (!cfg_) return;
    cfg_->root.set("live.overlay.enabled", js::Value::boolean(on));
    cfg_->save();
    readCfg();
    if (!on) {
        if (shown_) {
            ShowWindow(hwnd_, SW_HIDE);
            shown_ = false;
        }
    } else if (running_) {
        sync();
    }
}

void SubtitleOverlay::toggleClickThrough() {
    if (!cfg_) return;
    bool cur = cfg_->root.boolOr("live.overlay.click_through", false);
    cfg_->root.set("live.overlay.click_through", js::Value::boolean(!cur));
    cfg_->save();
    readCfg();
    applyClickThrough();
}

void SubtitleOverlay::showMenu(POINT screenPt) {
    if (!cfg_) return;
    readCfg();
    std::vector<StyledMenuItem> menu;
    auto add = [&](std::wstring text, std::function<void()> act) {
        StyledMenuItem it;
        it.text = std::move(text);
        it.action = std::move(act);
        menu.push_back(std::move(it));
    };
    auto sep = [&]() {
        StyledMenuItem it;
        it.separator = true;
        menu.push_back(std::move(it));
    };
    add((enabled_ ? L"✓  " : L"    ") + std::wstring(L"显示悬浮字幕（置顶）"), [this]() { setEnabled(!enabled_); });
    add((clickThrough_ ? L"✓  " : L"    ") + std::wstring(L"锁定位置（鼠标穿透）"), [this]() { toggleClickThrough(); });
    sep();
    add(L"重新居中到屏幕底部", [this]() { resetPosition(); });
    add(L"字幕字体与颜色…", [this]() { if (onOpenSettings) onOpenSettings(); });
    sep();
    add(L"隐藏悬浮字幕", [this]() { setEnabled(false); });
    SetForegroundWindow(hwnd_);
    styledMenu().open(hwnd_, std::move(menu), screenPt.x, screenPt.y);
}

LRESULT CALLBACK SubtitleOverlay::proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    SubtitleOverlay* self = nullptr;
    if (msg == WM_NCCREATE) {
        CREATESTRUCTW* cs = (CREATESTRUCTW*)lp;
        self = (SubtitleOverlay*)cs->lpCreateParams;
        SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)self);
        if (self) self->hwnd_ = h;
    } else {
        self = (SubtitleOverlay*)GetWindowLongPtrW(h, GWLP_USERDATA);
    }
    if (self) return self->handle(msg, wp, lp);
    return DefWindowProcW(h, msg, wp, lp);
}

LRESULT SubtitleOverlay::handle(UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;
        case WM_LBUTTONDOWN: {
            if (clickThrough_) return 0;
            POINT cur{};
            GetCursorPos(&cur);
            RECT wr{};
            GetWindowRect(hwnd_, &wr);
            dragOffX_ = (float)(cur.x - wr.left);
            dragOffY_ = (float)(cur.y - wr.top);
            dragging_ = true;
            SetCapture(hwnd_);
            return 0;
        }
        case WM_MOUSEMOVE: {
            if (dragging_) {
                POINT cur{};
                GetCursorPos(&cur);
                float d = dpiScale();
                moveTo(((float)cur.x - dragOffX_) / d, ((float)cur.y - dragOffY_) / d, false);
            }
            return 0;
        }
        case WM_LBUTTONUP: {
            if (dragging_) {
                dragging_ = false;
                if (GetCapture() == hwnd_) ReleaseCapture();
                moveTo(winX_, winY_, true);
            }
            return 0;
        }
        case WM_RBUTTONUP: {
            if (clickThrough_) return 0;
            POINT cur{};
            GetCursorPos(&cur);
            showMenu(cur);
            return 0;
        }
        case WM_TIMER: {
            if (wp == 2) {
                KillTimer(hwnd_, 2);
                if (!running_) {
                    previewOn_ = true;
                    sync();
                    SetTimer(hwnd_, 1, 2600, nullptr);
                }
            } else if (wp == 1) {
                KillTimer(hwnd_, 1);
                if (!running_) {
                    previewOn_ = false;
                    sync();
                }
            }
            return 0;
        }
        case WM_CLOSE:
            return 0;
        default:
            return DefWindowProcW(hwnd_, msg, wp, lp);
    }
}