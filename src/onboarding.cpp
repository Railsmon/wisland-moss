#include "onboarding.h"

#include <windowsx.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <utility>
#include <vector>

#include "config.h"
#include "theme.h"

namespace {

const wchar_t* kClass = L"WislandCppOnboarding";

enum : int {
    HIT_SKIP = 1,
    HIT_PREV = 2,
    HIT_NEXT = 3,
    HIT_EDGE = 10,
    HIT_THEME = 20,
    HIT_DOCK = 30,
    HIT_AUTO = 31,
};

std::wstring u8w(const std::string& s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
    return w;
}

Color raw(unsigned r, unsigned g, unsigned b, unsigned a = 255) {
    return Color{r / 255.0f, g / 255.0f, b / 255.0f, a / 255.0f};
}

Color withA(Color c, float mul) {
    c.a *= mul;
    return c;
}

void fillGrad(Gfx& g, float x, float y, float w, float h, D2D1_POINT_2F p0, D2D1_POINT_2F p1,
              const std::vector<std::pair<float, Color>>& stops) {
    if (!g.rt) return;
    std::vector<D2D1_GRADIENT_STOP> gs;
    gs.reserve(stops.size());
    for (const auto& st : stops) {
        D2D1_GRADIENT_STOP q{};
        q.position = st.first;
        q.color = D2D1_COLOR_F{st.second.r, st.second.g, st.second.b, st.second.a};
        gs.push_back(q);
    }
    ID2D1GradientStopCollection* col = nullptr;
    if (FAILED(g.rt->CreateGradientStopCollection(gs.data(), (UINT32)gs.size(), &col)) || !col) return;
    ID2D1LinearGradientBrush* br = nullptr;
    D2D1_LINEAR_GRADIENT_BRUSH_PROPERTIES prop{D2D1_POINT_2F{p0.x, p0.y}, D2D1_POINT_2F{p1.x, p1.y}};
    if (SUCCEEDED(g.rt->CreateLinearGradientBrush(prop, col, &br)) && br) {
        g.rt->FillRectangle(D2D1::RectF(x, y, x + w, y + h), br);
        br->Release();
    }
    col->Release();
}

void drawResourceLogo(Gfx& g, HINSTANCE inst, float x, float y, float size) {
    HICON hi = nullptr;
    if (inst) hi = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(101), IMAGE_ICON, 64, 64, LR_DEFAULTCOLOR);
    if (hi) {
        if (ID2D1Bitmap* bmp = g.iconBitmap(hi, 64)) {
            g.drawBitmap(bmp, x, y, size, size);
            bmp->Release();
        }
        DestroyIcon(hi);
        return;
    }
    g.fillRounded(x, y, size, size, size * 0.26f, rgba(theme().rgb_on()));
    g.text(L"灵", x, y, size, size, size * 0.55f, 700, rgba(0xFFFFFF, 1.0f), 1, 1);
}

// 与原版 settings.py 的 autostart 辅助保持一致：注册表 Run 项名 wisland
std::wstring autostartCommand() {
    wchar_t exe[MAX_PATH * 2]{};
    GetModuleFileNameW(nullptr, exe, MAX_PATH * 2);
    return L"\"" + std::wstring(exe) + L"\"";
}
bool autostartEnabled() {
    wchar_t buf[2048]{};
    DWORD sz = sizeof(buf), type = 0;
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", L"wisland",
                     RRF_RT_REG_SZ, &type, buf, &sz) != ERROR_SUCCESS)
        return false;
    return buf[0] != 0;
}
void setAutostart(bool on) {
    HKEY k = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", 0, nullptr, 0,
                        KEY_SET_VALUE, nullptr, &k, nullptr) != ERROR_SUCCESS)
        return;
    if (on) {
        std::wstring cmd = autostartCommand();
        RegSetValueExW(k, L"wisland", 0, REG_SZ, (const BYTE*)cmd.c_str(),
                       (DWORD)((cmd.size() + 1) * sizeof(wchar_t)));
    } else {
        RegDeleteValueW(k, L"wisland");
    }
    RegCloseKey(k);
}

}  // namespace

bool Onboarding::create(HINSTANCE inst, Config* cfg, std::function<void()> onApplied,
                        std::function<void(const std::string&)> onThemePreview) {
    inst_ = inst;
    cfg_ = cfg;
    onApplied_ = std::move(onApplied);
    onThemePreview_ = std::move(onThemePreview);
    if (!gfx_.init()) return false;
    applyPalette();

    edge_ = cfg_ ? cfg_->root.strOr("island.edge", "top") : "top";
    if (edge_ != "top" && edge_ != "bottom" && edge_ != "left" && edge_ != "right") edge_ = "top";
    theme_ = cfg_ ? cfg_->root.strOr("island.theme", "auto") : "auto";
    if (theme_ != "auto" && theme_ != "dark" && theme_ != "light") theme_ = "auto";
    dockOn_ = cfg_ ? cfg_->root.boolOr("dock.enabled", false) : false;
    autoOn_ = auto0_ = autostartEnabled();
    step_ = 0;
    if (wchar_t* sp = _wgetenv(L"WISLAND_ONBOARD_STEP")) {
        int v = _wtoi(sp);
        if (v >= 0 && v <= 3) step_ = v;
    }

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &Onboarding::proc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = nullptr;
    wc.lpszClassName = kClass;
    wc.hIcon = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(101), IMAGE_ICON, 32, 32, LR_DEFAULTCOLOR);
    wc.hIconSm = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(101), IMAGE_ICON, 16, 16, LR_DEFAULTCOLOR);
    RegisterClassExW(&wc);

    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU;
    RECT rc{0, 0, 700, 540};
    AdjustWindowRectEx(&rc, style, FALSE, 0);
    int ww = rc.right - rc.left, wh = rc.bottom - rc.top;
    RECT wa{0, 0, 1280, 720};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
    int wx = wa.left + ((wa.right - wa.left) - ww) / 2;
    int wy = wa.top + ((wa.bottom - wa.top) - wh) / 2;
    hwnd_ = CreateWindowExW(WS_EX_TOPMOST | WS_EX_APPWINDOW, kClass, L"欢迎使用 灵动moss", style, wx, wy, ww, wh,
                            nullptr, nullptr, inst, this);
    if (!hwnd_) return false;
    using FnDpi = UINT(WINAPI*)(HWND);
    static FnDpi getDpi = (FnDpi)GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetDpiForWindow");
    if (getDpi) {
        UINT d = getDpi(hwnd_);
        if (d > 0) dpi_ = (float)d / 96.0f;
    }
    // 高 DPI 下按逻辑尺寸 700×540 放大物理客户区（与 Qt setFixedSize 的逻辑像素一致），重新居中
    {
        RECT crc{0, 0, (LONG)llround(700.0f * dpi_), (LONG)llround(540.0f * dpi_)};
        AdjustWindowRectEx(&crc, style, FALSE, 0);
        int pww = crc.right - crc.left, pwh = crc.bottom - crc.top;
        int px = wa.left + ((wa.right - wa.left) - pww) / 2;
        int py = wa.top + ((wa.bottom - wa.top) - pwh) / 2;
        SetWindowPos(hwnd_, HWND_TOPMOST, px, py, pww, pwh, SWP_NOACTIVATE);
    }
    return true;
}

void Onboarding::destroy() {
    if (hwnd_) {
        DestroyWindow(hwnd_);
        hwnd_ = nullptr;
    }
    gfx_.shutdown();
}

void Onboarding::show() {
    if (!hwnd_) return;
    ShowWindow(hwnd_, SW_SHOWNORMAL);
    SetWindowPos(hwnd_, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
    SetForegroundWindow(hwnd_);
    paint();
}

void Onboarding::applyPalette() {
    std::string rawName = cfg_ ? cfg_->themeName() : "dark";
    bool custom = (rawName == "custom");
    std::string name = rawName;
    if (name.empty() || name == "auto" || name == "custom") name = theme().dark ? "dark" : "light";
    std::string ui = cfg_ ? cfg_->root.strOr("ui.settings_theme", "follow") : "follow";
    if (ui == "light" || ui == "dark") name = ui;

    auto C = [](unsigned rgb) { return rgba(rgb, 1.0f); };
    if (name == "light") {
        pal_.content = C(0xF7F8FB); pal_.card = C(0xFFFFFF); pal_.border = C(0xE5E7EB);
        pal_.text1 = C(0x111827); pal_.text2 = C(0x6B7280); pal_.text3 = C(0x9CA3AF);
        pal_.accent = C(0x2563EB); pal_.accentHover = C(0x1D4ED8); pal_.onAccent = C(0xFFFFFF);
        pal_.toggle = C(0x22C55E); pal_.off = C(0xD1D5DB);
    } else if (name == "rouge") {
        pal_.content = C(0x131317); pal_.card = C(0x1C1C22); pal_.border = C(0x2E2E37);
        pal_.text1 = C(0xF6F6F8); pal_.text2 = C(0xB9B3BD); pal_.text3 = C(0x7D7783);
        pal_.accent = C(0xFF7CA2); pal_.accentHover = C(0xF0608C); pal_.onAccent = C(0x141416);
        pal_.toggle = C(0xFF7CA2); pal_.off = C(0x4A4650);
    } else if (name == "sky") {
        pal_.content = C(0xF4F7FB); pal_.card = C(0xFFFFFF); pal_.border = C(0xD6E3EF);
        pal_.text1 = C(0x0C2038); pal_.text2 = C(0x4A637D); pal_.text3 = C(0x8499AD);
        pal_.accent = C(0x1667C9); pal_.accentHover = C(0x1257AD); pal_.onAccent = C(0xFFFFFF);
        pal_.toggle = C(0x1667C9); pal_.off = C(0xC9D6E2);
    } else {
        pal_.content = C(0x1E1F24); pal_.card = C(0x26272D); pal_.border = C(0x33353D);
        pal_.text1 = C(0xF2F3F5); pal_.text2 = C(0xA4A8B3); pal_.text3 = C(0x737885);
        pal_.accent = C(0x3B82F6); pal_.accentHover = C(0x2F6FE0); pal_.onAccent = C(0xFFFFFF);
        pal_.toggle = C(0x35C98E); pal_.off = C(0x4A4D57);
    }
    if (custom) {
        Color ac = rgba(theme().rgb_on(), 1.0f);
        pal_.accent = pal_.accentHover = pal_.toggle = ac;
    }
}

void Onboarding::hit(float x, float y, float w, float h, int id) { hits_.push_back(Hit{x, y, w, h, id}); }

int Onboarding::pick(float x, float y) const {
    for (auto it = hits_.rbegin(); it != hits_.rend(); ++it)
        if (x >= it->x && y >= it->y && x <= it->x + it->w && y <= it->y + it->h) return it->id;
    return 0;
}

void Onboarding::setStep(int step) {
    if (step < 0) step = 0;
    if (step > 3) step = 3;
    step_ = step;
    hoverId_ = 0;
    pressId_ = 0;
    paint();
}

void Onboarding::next() {
    if (step_ < 3) setStep(step_ + 1);
    else persist();
}

void Onboarding::prev() {
    if (step_ > 0) setStep(step_ - 1);
}

void Onboarding::persist() {
    if (!cfg_) return;
    cfg_->root.set("island.edge", js::Value::string(edge_.empty() ? "top" : edge_));
    cfg_->root.set("island.theme", js::Value::string(theme_.empty() ? "auto" : theme_));
    cfg_->root.set("dock.enabled", js::Value::boolean(dockOn_));
    cfg_->root.set("ui.onboarded", js::Value::boolean(true));
    cfg_->save();
    g_theme.set(theme_.empty() ? "auto" : theme_);
    if (onApplied_) onApplied_();
    if (autoOn_ != auto0_) {
        setAutostart(autoOn_);
        auto0_ = autoOn_;
    }
    ShowWindow(hwnd_, SW_HIDE);
    gfx_.shutdown();
}

void Onboarding::skip() {
    if (cfg_) {
        cfg_->root.set("ui.onboarded", js::Value::boolean(true));
        cfg_->save();
        if (onApplied_) onApplied_();
    }
    ShowWindow(hwnd_, SW_HIDE);
    gfx_.shutdown();
}

void Onboarding::onActivate(int id) {
    if (id == HIT_SKIP) {
        skip();
    } else if (id == HIT_PREV) {
        prev();
    } else if (id == HIT_NEXT) {
        next();
    } else if (id >= HIT_EDGE && id < HIT_EDGE + 4) {
        static const char* kEdges[] = {"top", "bottom", "left", "right"};
        edge_ = kEdges[id - HIT_EDGE];
        paint();
    } else if (id >= HIT_THEME && id < HIT_THEME + 3) {
        static const char* kThemes[] = {"auto", "dark", "light"};
        theme_ = kThemes[id - HIT_THEME];
        if (onThemePreview_) onThemePreview_(theme_);
        paint();
    } else if (id == HIT_DOCK) {
        dockOn_ = !dockOn_;
        paint();
    } else if (id == HIT_AUTO) {
        autoOn_ = !autoOn_;
        paint();
    }
}

LRESULT CALLBACK Onboarding::proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    Onboarding* self = nullptr;
    if (msg == WM_NCCREATE) {
        CREATESTRUCTW* cs = (CREATESTRUCTW*)lp;
        self = (Onboarding*)cs->lpCreateParams;
        SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)self);
        if (self) self->hwnd_ = h;
    } else {
        self = (Onboarding*)GetWindowLongPtrW(h, GWLP_USERDATA);
    }
    if (!self) return DefWindowProcW(h, msg, wp, lp);
    return self->handle(msg, wp, lp);
}

LRESULT Onboarding::handle(UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            BeginPaint(hwnd_, &ps);
            EndPaint(hwnd_, &ps);
            paint();
            return 0;
        }
        case WM_SIZE:
            if (wp != SIZE_MINIMIZED) paint();
            return 0;
        case WM_DPICHANGED: {
            dpi_ = (float)(HIWORD(wp)) / 96.0f;
            RECT* r = (RECT*)lp;
            DWORD style = (DWORD)GetWindowLongPtrW(hwnd_, GWL_STYLE);
            RECT crc{0, 0, (LONG)llround(700.0f * dpi_), (LONG)llround(540.0f * dpi_)};
            AdjustWindowRectEx(&crc, style, FALSE, 0);
            SetWindowPos(hwnd_, nullptr, r->left, r->top, crc.right - crc.left, crc.bottom - crc.top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
            paint();
            return 0;
        }
        case WM_MOUSEMOVE: {
            if (!trackingMouse_) {
                TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd_, 0};
                TrackMouseEvent(&tme);
                trackingMouse_ = true;
            }
            float x = GET_X_LPARAM(lp) / dpi_, y = GET_Y_LPARAM(lp) / dpi_;
            int id = pick(x, y);
            if (id != hoverId_) {
                hoverId_ = id;
                paint();
            }
            return 0;
        }
        case WM_MOUSELEAVE:
            trackingMouse_ = false;
            if (hoverId_) {
                hoverId_ = 0;
                paint();
            }
            return 0;
        case WM_SETCURSOR:
            if (LOWORD(lp) == HTCLIENT) {
                if (hoverId_) {
                    SetCursor(LoadCursorW(nullptr, IDC_HAND));
                    return TRUE;
                }
                SetCursor(LoadCursorW(nullptr, IDC_ARROW));
                return TRUE;
            }
            break;
        case WM_LBUTTONDOWN: {
            float x = GET_X_LPARAM(lp) / dpi_, y = GET_Y_LPARAM(lp) / dpi_;
            pressId_ = pick(x, y);
            return 0;
        }
        case WM_LBUTTONUP: {
            float x = GET_X_LPARAM(lp) / dpi_, y = GET_Y_LPARAM(lp) / dpi_;
            int id = pick(x, y);
            int was = pressId_;
            pressId_ = 0;
            if (const wchar_t* lg = _wgetenv(L"WISLAND_OCLICK")) {
                FILE* f = nullptr;
                if (_wfopen_s(&f, lg, L"a") == 0 && f) {
                    fwprintf(f, L"down/up %.1f,%.1f dpi=%.2f id=%d was=%d hits=%d step=%d\n", x, y, dpi_, id, was,
                             (int)hits_.size(), step_);
                    fclose(f);
                }
            }
            if (id && id == was) onActivate(id);
            return 0;
        }
        case WM_KEYDOWN:
            if (wp == VK_ESCAPE) {
                skip();
                return 0;
            }
            if (wp == VK_RETURN) {
                next();
                return 0;
            }
            break;
        case WM_CLOSE:
            // 与原版一致：直接关窗不算完成引导（不写 ui.onboarded），下次启动仍会出现
            ShowWindow(hwnd_, SW_HIDE);
            gfx_.shutdown();
            return 0;
        case WM_DESTROY:
            gfx_.shutdown();
            return 0;
        default:
            break;
    }
    return DefWindowProcW(hwnd_, msg, wp, lp);
}

// ---------------- 绘制 ----------------

void Onboarding::drawHeader() {
    drawResourceLogo(gfx_, inst_, 30, 24, 34);
    gfx_.text(L"灵动moss", 74, 24, 220, 20, 14.0f, 600, pal_.text1, 0, 1);
    gfx_.text(L"轻量、安静的桌面效率伙伴", 74, 43, 300, 16, 10.5f, 400, pal_.text3, 0, 1);

    // 步骤圆点（4 个，每个占 20 宽，总宽 80，高 12）
    float dx = 478.0f, dy = 35.0f;
    for (int i = 0; i < 4; ++i) {
        if (i == step_) gfx_.fillRounded(dx + i * 20.0f, dy + 3.0f, 16.0f, 6.0f, 3.0f, pal_.accent);
        else gfx_.fillCircle(dx + i * 20.0f + 5.0f, dy + 6.0f, 3.0f, pal_.border);
    }
    std::wstring sl = std::to_wstring(step_ + 1) + L" / 4";
    gfx_.text(sl, 568, 27, 28, 28, 11.0f, 500, pal_.text3, 1, 1);
    hit(604, 26, 66, 30, HIT_SKIP);
    gfx_.text(L"跳过引导", 604, 26, 66, 30, 12.0f, 400, hoverId_ == HIT_SKIP ? pal_.text1 : pal_.text2, 1, 1);
}

void Onboarding::drawFooter() {
    if (step_ > 0) {
        bool hov = hoverId_ == HIT_PREV;
        gfx_.strokeRounded(30, 482, 78, 36, 10, 1.0f, pal_.border);
        gfx_.text(L"上一步", 30, 482, 78, 36, 13.0f, 400, hov ? pal_.text1 : pal_.text2, 1, 1);
        hit(30, 482, 78, 36, HIT_PREV);
    }
    bool last = step_ == 3;
    std::wstring hint = last ? L"准备好开始使用啦" : L"之后可随时在设置中心修改这些选项";
    gfx_.text(hint, 118, 482, 360, 36, 10.5f, 400, pal_.text3, 0, 1);

    float nw = last ? 150.0f : 126.0f;
    float nx = 670.0f - nw;
    bool nh = hoverId_ == HIT_NEXT;
    gfx_.fillRounded(nx, 482, nw, 36, 10, nh ? pal_.accentHover : pal_.accent);
    gfx_.text(last ? L"完成并开始使用" : L"下一步", nx, 482, nw, 36, 13.0f, 600, pal_.onAccent, 1, 1);
    hit(nx, 482, nw, 36, HIT_NEXT);
}

void Onboarding::drawHeroPreview(float x, float y, float w, float h) {
    gfx_.fillRounded(x + 0.5f, y + 0.5f, w - 1, h - 1, 18, pal_.card);
    gfx_.strokeRounded(x + 0.5f, y + 0.5f, w - 1, h - 1, 18, 1.0f, pal_.border);

    gfx_.pushRoundedClip(x + 1, y + 1, w - 2, h - 2, 17);
    fillGrad(gfx_, x + 1, y + 1, w - 2, h - 2, D2D1_POINT_2F{x, y}, D2D1_POINT_2F{x + w, y + h},
             {{0.0f, raw(38, 94, 190, 90)},
              {0.55f, raw(28, 31, 46, 130)},
              {1.0f, raw(122, 65, 170, 80)}});
    gfx_.popRoundedClip();

    Color accent = pal_.accent;
    // 顶部灵动岛
    float iw = (std::min)(320.0f, w - 80.0f);
    float ix = x + (w - iw) / 2.0f, iy = y + 18.0f, ih = 38.0f;
    gfx_.fillRounded(ix, iy, iw, ih, 19, raw(8, 9, 12, 235));
    gfx_.strokeRounded(ix, iy, iw, ih, 19, 1.0f, raw(255, 255, 255, 28));
    gfx_.text(L"15:17", ix + 18, iy, 70, ih, 12.5f, 600, raw(245, 247, 252), 0, 1);
    gfx_.text(L"☀ 7°  电量 66%", ix + 92, iy, 130, ih, 11.5f, 400, raw(255, 255, 255, 190), 0, 1);
    gfx_.text(L"● 专注 18:42", ix + iw - 164, iy, 146, ih, 11.0f, 600, rgba(0x34C759), 2, 1);

    // 中部说明
    gfx_.text(L"平时安静贴在屏幕边缘，需要时再展开", x + 24, y + 68, w - 48, 22, 12.0f, 500,
              raw(230, 235, 248, 210), 1, 1);

    // 底部 Dock
    float dw = (std::min)(420.0f, w - 110.0f);
    float dx = x + (w - dw) / 2.0f, dy = y + 88.0f, dh = 36.0f;
    gfx_.fillRounded(dx, dy, dw, dh, 13, raw(30, 34, 48, 165));
    gfx_.strokeRounded(dx, dy, dw, dh, 13, 1.0f, raw(255, 255, 255, 38));
    static const unsigned kCols[] = {0xFF9F0A, 0x5E5CE6, 0x30D158, 0x64D2FF, 0xBF5AF2, 0xFF375F};
    float step = (dw - 36.0f) / 6.0f;
    for (int i = 0; i < 6; ++i) {
        float size = 23.0f;
        float cx = dx + 18.0f + step * i + (step - size) / 2.0f;
        float cy = dy + (dh - size) / 2.0f;
        gfx_.fillRounded(cx, cy, size, size, 8, rgba(kCols[i]));
    }
    gfx_.text(L"桌面 Dock · 常用应用随手可达", x + 20, y + 130, w - 40, 18, 10.5f, 500, withA(accent, 135.0f / 255.0f), 1, 1);
}

void Onboarding::drawChoiceCard(float x, float y, float w, float h, const std::wstring& title,
                                const std::wstring& desc, bool selected, bool hasSwatch, int swatchIdx) {
    Color bg = selected ? withA(pal_.accent, 28.0f / 255.0f) : pal_.card;
    Color border = selected ? pal_.accent : pal_.border;
    gfx_.fillRounded(x, y, w, h, 12, bg);
    gfx_.strokeRounded(x, y, w, h, 12, 1.0f, border);

    float contentX = x + 12.0f;
    if (hasSwatch) {
        static const unsigned kSw[3][2] = {
            {0x2B2D31, 0xF2F2F7},
            {0x111318, 0x2C2F36},
            {0xF5F6FA, 0xCFD5E2},
        };
        float sx = contentX, sy = y + (h - 28.0f) / 2.0f;
        int idx = swatchIdx >= 0 && swatchIdx < 3 ? swatchIdx : 0;
        for (int i = 0; i < 2; ++i) {
            float cx = sx + 10.0f + i * 4.0f, cy = sy + 14.0f - i * 2.0f;
            gfx_.fillCircle(cx, cy, 7.0f, rgba(kSw[idx][i]));
            gfx_.strokeCircle(cx, cy, 7.0f, 1.0f, raw(0, 0, 0, 60));
        }
        contentX += 38.0f;
    }
    float textW = x + w - 12.0f - 18.0f - 10.0f - contentX;
    if (textW < 20.0f) textW = 20.0f;
    gfx_.text(title, contentX, y + 10.0f, textW, 18.0f, 13.0f, 600, pal_.text1, 0, 1);
    gfx_.text(desc, contentX, y + 29.0f, textW, h - 38.0f, 10.5f, 400, pal_.text2, 0, 0, true);
    if (selected) {
        float mx = x + w - 12.0f - 18.0f, my = y + 10.0f;
        gfx_.fillCircle(mx + 9.0f, my + 9.0f, 9.0f, pal_.accent);
        gfx_.text(L"✓", mx, my, 18.0f, 18.0f, 11.0f, 700, pal_.onAccent, 1, 1);
    }
}

void Onboarding::drawToggleRow(float x, float y, float w, float h, const std::wstring& glyph,
                               const std::wstring& title, const std::wstring& desc, bool on, int hitId) {
    gfx_.fillRounded(x, y, w, h, 13, pal_.card);
    gfx_.strokeRounded(x, y, w, h, 13, 1.0f, pal_.border);
    gfx_.fillRounded(x + 14, y + 14, 34, 34, 10, withA(pal_.accent, 34.0f / 255.0f));
    gfx_.icon(glyph, x + 14 + 17.0f, y + 14 + 17.0f, 18.0f, pal_.accent);
    float tx = x + 60.0f;
    float textW = w - 60.0f - 14.0f - 44.0f - 12.0f;
    gfx_.text(title, tx, y + 14.0f, textW, 20.0f, 13.5f, 600, pal_.text1, 0, 1);
    gfx_.text(desc, tx, y + 38.0f, textW, h - 48.0f, 11.0f, 400, pal_.text2, 0, 0, true);

    float sx = x + w - 14.0f - 44.0f, sy = y + (h - 24.0f) / 2.0f;
    gfx_.fillRounded(sx, sy, 44, 24, 12, on ? pal_.toggle : pal_.off);
    float kx = on ? sx + 44.0f - 3.0f - 9.0f : sx + 3.0f + 9.0f;
    gfx_.fillCircle(kx, sy + 12.0f, 9.0f, rgba(0xFFFFFF, 0.98f));
    hit(sx - 4, sy - 4, 52, 32, hitId);
}

void Onboarding::drawTipCard(float x, float y, float w, float h, const std::wstring& title,
                             const std::wstring& text) {
    gfx_.fillRounded(x, y, w, h, 12, withA(pal_.accent, 20.0f / 255.0f));
    gfx_.strokeRounded(x, y, w, h, 12, 1.0f, withA(pal_.accent, 55.0f / 255.0f));
    float tlw = gfx_.textWidth(title, 12.0f, 600);
    gfx_.text(title, x + 13.0f, y + 10.0f, tlw + 4.0f, 18.0f, 12.0f, 600, pal_.accent, 0, 1);
    float tx = x + 13.0f + tlw + 10.0f;
    gfx_.text(text, tx, y + 10.0f, x + w - 13.0f - tx, h - 20.0f, 11.5f, 400, pal_.text2, 0, 0, true);
}

void Onboarding::drawGuideCard(float x, float y, float w, float h, const std::wstring& glyph,
                               const std::wstring& title, const std::wstring& desc) {
    gfx_.fillRounded(x, y, w, h, 12, pal_.card);
    gfx_.strokeRounded(x, y, w, h, 12, 1.0f, pal_.border);
    gfx_.fillRounded(x + 12, y + 11, 30, 30, 9, withA(pal_.accent, 34.0f / 255.0f));
    gfx_.icon(glyph, x + 12 + 15.0f, y + 11 + 15.0f, 17.0f, pal_.accent);
    float tx = x + 52.0f;
    float tw = w - 52.0f - 12.0f;
    gfx_.text(title, tx, y + 11.0f, tw, 18.0f, 12.5f, 600, pal_.text1, 0, 1);
    gfx_.text(desc, tx, y + 32.0f, tw, h - 43.0f, 10.5f, 400, pal_.text2, 0, 0, true);
}

void Onboarding::drawWelcome(float top) {
    gfx_.text(L"把常用工具，收进一只灵动的岛", 30, top, 640, 30, 22.0f, 700, pal_.text1, 0, 1);
    gfx_.text(L"灵动moss 把时间天气、媒体控制、专注、翻译、待办等高频功能，放到屏幕边缘一只随时展开的小岛上。",
              30, top + 34, 640, 38, 12.0f, 400, pal_.text2, 0, 0, true);
    drawHeroPreview(30, top + 82, 640, 156);

    struct Mini { const wchar_t* t; const wchar_t* s; };
    static const Mini kMini[3] = {
        {L"收起态", L"不挡屏幕，重要信息一眼可见"},
        {L"展开即用", L"不切窗口，常用操作一步完成"},
        {L"桌面 Dock", L"常用应用和文件，随手启动"},
    };
    float cw = (640.0f - 20.0f) / 3.0f;
    float cy = top + 250.0f, ch = 72.0f;
    for (int i = 0; i < 3; ++i) {
        float x = 30.0f + i * (cw + 10.0f);
        gfx_.fillRounded(x, cy, cw, ch, 12, pal_.card);
        gfx_.strokeRounded(x, cy, cw, ch, 12, 1.0f, pal_.border);
        gfx_.text(kMini[i].t, x + 12, cy + 10, cw - 24, 18, 12.5f, 600, pal_.text1, 0, 1);
        gfx_.text(kMini[i].s, x + 12, cy + 31, cw - 24, ch - 38, 10.5f, 400, pal_.text2, 0, 0, true);
    }
    gfx_.text(L"接下来用 4 个小步骤完成基础选择；不想设置也没关系，可以直接跳过。", 30, top + 334, 640, 18,
              11.0f, 400, pal_.text3, 0, 1);
}

void Onboarding::drawAppearance(float top) {
    gfx_.text(L"先把它放在顺手的位置", 30, top, 640, 30, 22.0f, 700, pal_.text1, 0, 1);
    gfx_.text(L"位置和主题都可以随时在设置里修改，也可以直接拖动灵动岛换边。", 30, top + 34, 640, 20, 12.0f, 400,
              pal_.text2, 0, 1);

    gfx_.text(L"灵动岛停靠位置", 30, top + 66, 640, 18, 12.0f, 500, pal_.text2, 0, 1);
    struct EdgeM { const char* k; const wchar_t* t; const wchar_t* d; };
    static const EdgeM kEdges[] = {
        {"top", L"顶部", L"居中贴顶，不挡内容"},
        {"bottom", L"底部", L"贴近任务栏上方"},
        {"left", L"左侧", L"贴左边缘竖直停靠"},
        {"right", L"右侧", L"贴右边缘竖直停靠"},
    };
    float ew = (640.0f - 24.0f) / 4.0f;
    float ey = top + 96.0f;
    for (int i = 0; i < 4; ++i) {
        float x = 30.0f + i * (ew + 8.0f);
        bool sel = edge_ == kEdges[i].k;
        drawChoiceCard(x, ey, ew, 64.0f, kEdges[i].t, kEdges[i].d, sel, false, 0);
        hit(x, ey, ew, 64.0f, HIT_EDGE + i);
    }

    gfx_.text(L"外观主题", 30, top + 172, 640, 18, 12.0f, 500, pal_.text2, 0, 1);
    struct ThemeM { const char* k; const wchar_t* t; const wchar_t* d; };
    static const ThemeM kThemes[] = {
        {"auto", L"跟随系统", L"随 Windows 深色 / 浅色自动切换"},
        {"dark", L"深色", L"深色玻璃质感，适合夜间与暗色桌面"},
        {"light", L"浅色", L"明亮清爽，适合浅色壁纸与白天使用"},
    };
    float tw = (640.0f - 16.0f) / 3.0f;
    float ty = top + 202.0f;
    for (int i = 0; i < 3; ++i) {
        float x = 30.0f + i * (tw + 8.0f);
        bool sel = theme_ == kThemes[i].k;
        drawChoiceCard(x, ty, tw, 76.0f, kThemes[i].t, kThemes[i].d, sel, true, i);
        hit(x, ty, tw, 76.0f, HIT_THEME + i);
    }
    drawTipCard(30, top + 290, 640, 56, L"推荐",
                L"不确定选哪个？先用「顶部 + 跟随系统」。之后可在设置里修改，也可以直接拖动灵动岛换边。");
}

void Onboarding::drawDock(float top) {
    gfx_.text(L"选择桌面搭配", 30, top, 640, 30, 22.0f, 700, pal_.text1, 0, 1);
    gfx_.text(L"Dock 栏与灵动岛互不遮挡，展开灵动岛时 Dock 会自动让位；开机启动也可以随时在设置里开关。",
              30, top + 34, 640, 38, 12.0f, 400, pal_.text2, 0, 0, true);
    drawToggleRow(30, top + 84, 640, 82, L"\uECA5", L"启用桌面 Dock 栏",
                  L"在屏幕边缘停靠一条应用栏，支持拖入应用、文件夹和文件；自动隐藏、布局导入导出都可在设置中调整。",
                  dockOn_, HIT_DOCK);
    drawToggleRow(30, top + 178, 640, 82, L"\uE7E8", L"开机自动启动 灵动moss",
                  L"登录 Windows 后自动运行，不需要时可以从托盘菜单退出。", autoOn_, HIT_AUTO);
    drawTipCard(30, top + 272, 640, 58, L"小提示",
                L"先空着也能正常使用。以后打开设置 → Dock 栏，就可以添加应用、调整图标大小和自动隐藏。");
}

void Onboarding::drawGuide(float top) {
    gfx_.text(L"一分钟了解怎么用", 30, top, 640, 30, 22.0f, 700, pal_.text1, 0, 1);
    gfx_.text(L"记住下面几个入口就够了，更多细节可以在设置页和悬停提示里看到。", 30, top + 34, 640, 20, 12.0f, 400,
              pal_.text2, 0, 1);

    std::string hkToggle = cfg_ ? cfg_->root.strOr("hotkeys.toggle", "Ctrl+Alt+I") : "Ctrl+Alt+I";
    std::string hkTrans = cfg_ ? cfg_->root.strOr("hotkeys.translate", "Ctrl+Alt+J") : "Ctrl+Alt+J";
    std::string hkClip = cfg_ ? cfg_->root.strOr("hotkeys.clipboard", "Ctrl+Alt+V") : "Ctrl+Alt+V";
    std::wstring hkLine = u8w(hkToggle) + L" 展开/收起 · " + u8w(hkTrans) + L" 翻译剪贴板 · " +
                          u8w(hkClip) + L" 剪贴板历史（冲突时可在设置更换）。";
    struct Guide { const wchar_t* g; const wchar_t* t; std::wstring d; };
    Guide gs[6] = {
        {L"\uE823", L"收起态",
         L"贴在屏幕边缘显示时间、天气、媒体、专注或实时字幕；重要通知会短暂浮现，结束后自动恢复。"},
        {L"\uE80F", L"展开主页",
         L"鼠标悬停或点击灵动岛即可展开，这里有媒体控制、快捷开关和常用功能页面入口。"},
        {L"\uE9E9", L"导航与顺序",
         L"顶部图标切页；在导航栏右键可以调整页面顺序或恢复默认，不会打乱已保存配置。"},
        {L"\uECA5", L"桌面 Dock", L"把常用应用、文件夹或文件拖进来即可添加；支持拖动排序、自动隐藏和布局导入导出。"},
        {L"\uE765", L"全局热键", hkLine},
        {L"\uE713", L"设置与诊断",
         L"双击托盘图标打开设置；支持分类查找、恢复本页默认值，开发与诊断页可复制脱敏状态信息。"},
    };
    float cw = (640.0f - 8.0f) / 2.0f;
    float gy = top + 64.0f, ch = 76.0f, gap = 8.0f;
    for (int i = 0; i < 6; ++i) {
        float x = 30.0f + (i % 2) * (cw + gap);
        float y = gy + (i / 2) * (ch + gap);
        drawGuideCard(x, y, cw, ch, gs[i].g, gs[i].t, gs[i].d);
    }
    gfx_.text(L"准备好后点右下角「完成并开始使用」。以上选择之后都可以在设置里更改。", 30, top + 320, 640, 18,
              11.0f, 400, pal_.text3, 0, 1);
}

void Onboarding::paint() {
    if (painting_ || !hwnd_ || !gfx_.d2d) return;
    painting_ = true;

    using FnDpi = UINT(WINAPI*)(HWND);
    static FnDpi getDpi = (FnDpi)GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetDpiForWindow");
    if (getDpi) {
        UINT d = getDpi(hwnd_);
        if (d > 0) dpi_ = (float)d / 96.0f;
    }
    RECT rc{};
    GetClientRect(hwnd_, &rc);
    if (rc.right > 0 && rc.bottom > 0) {
        w_ = (int)llround(rc.right / dpi_);
        h_ = (int)llround(rc.bottom / dpi_);
    }
    if (!gfx_.beginFrame((int)llround(w_ * dpi_), (int)llround(h_ * dpi_), dpi_)) {
        painting_ = false;
        return;
    }
    hits_.clear();

    // 背景：content → content(.55) → card 的斜向渐变 + 右上角强调色柔光（对齐原版 paintEvent）
    fillGrad(gfx_, 0, 0, (float)w_, (float)h_, D2D1_POINT_2F{0, 0}, D2D1_POINT_2F{(float)w_, (float)h_},
             {{0.0f, pal_.content}, {0.55f, pal_.content}, {1.0f, pal_.card}});
    gfx_.fillGlow((float)w_ - 40.0f, -40.0f, 280.0f, 280.0f, 280.0f, withA(pal_.accent, 52.0f / 255.0f),
                  withA(pal_.accent, 0.0f));

    drawHeader();
    float top = 76.0f;
    if (step_ == 0) drawWelcome(top);
    else if (step_ == 1) drawAppearance(top);
    else if (step_ == 2) drawDock(top);
    else drawGuide(top);
    drawFooter();

    gfx_.endFrame();
    present();
    painting_ = false;
}

void Onboarding::present() {
    std::vector<uint8_t> px;
    int stride = 0;
    if (!gfx_.readPixels(px, stride)) return;
    for (size_t i = 3; i < px.size(); i += 4) px[i] = 255;  // 普通窗口，强制不透明

    if (const wchar_t* dump = _wgetenv(L"WISLAND_ODUMP"); dump && *dump) {
        FILE* f = nullptr;
        if (_wfopen_s(&f, dump, L"wb") == 0 && f) {
            BITMAPFILEHEADER fh{};
            BITMAPINFOHEADER ih{};
            ih.biSize = sizeof(BITMAPINFOHEADER);
            ih.biWidth = gfx_.w;
            ih.biHeight = gfx_.h;
            ih.biPlanes = 1;
            ih.biBitCount = 32;
            ih.biCompression = BI_RGB;
            ih.biSizeImage = (DWORD)px.size();
            fh.bfType = 0x4D42;
            fh.bfOffBits = sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER);
            fh.bfSize = fh.bfOffBits + (DWORD)px.size();
            fwrite(&fh, sizeof(fh), 1, f);
            fwrite(&ih, sizeof(ih), 1, f);
            for (int y = gfx_.h - 1; y >= 0; --y)
                fwrite(&px[(size_t)y * gfx_.w * 4], (size_t)gfx_.w * 4, 1, f);
            fclose(f);
        }
    }

    HDC dc = GetDC(hwnd_);
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = gfx_.w;
    bi.bmiHeader.biHeight = -gfx_.h;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    SetDIBitsToDevice(dc, 0, 0, gfx_.w, gfx_.h, 0, 0, 0, gfx_.h, px.data(), &bi, DIB_RGB_COLORS);
    ReleaseDC(hwnd_, dc);
}