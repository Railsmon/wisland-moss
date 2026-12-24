#include "dock_edit.h"

#include <commdlg.h>
#include <shlobj.h>
#include <windowsx.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

#include "json.h"

namespace {

const wchar_t* kCls = L"WislandCppDockEdit";
const float kW = 640.f;   // DIP
const float kH = 320.f;

struct R {
    float x, y, w, h;
};

// 三个输入框
const R kBox[3] = {
    {120.f, 92.f, 472.f, 38.f},
    {120.f, 148.f, 330.f, 38.f},
    {120.f, 204.f, 330.f, 38.f},
};
// 六个按钮：1 文件… 2 文件夹… 3 选择… 4 默认 5 取消 6 保存
const R kBtns[6] = {
    {458.f, 148.f, 72.f, 38.f}, {538.f, 148.f, 84.f, 38.f},
    {458.f, 204.f, 72.f, 38.f}, {538.f, 204.f, 84.f, 38.f},
    {436.f, 262.f, 84.f, 36.f}, {532.f, 262.f, 90.f, 36.f},
};

std::wstring u8w(const std::string& s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring out(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), out.data(), n);
    return out;
}

std::string wu8(const std::wstring& w) {
    if (w.empty()) return "";
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string out(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), out.data(), n, nullptr, nullptr);
    return out;
}

bool inRect(float x, float y, const R& r) {
    return x >= r.x && x <= r.x + r.w && y >= r.y && y <= r.y + r.h;
}

}  // namespace

bool DockEdit::open(HWND owner, Config* cfg, int launcherIdx, std::function<void()> onSaved) {
    if (hwnd_) close();
    if (!cfg) return false;
    js::Value* ln = cfg->root.path("launcher");
    if (!ln || ln->type != js::Value::Type::Arr) return false;
    if (launcherIdx < 0 || launcherIdx >= (int)ln->arr.size()) return false;

    cfg_ = cfg;
    idx_ = launcherIdx;
    onSaved_ = std::move(onSaved);
    const js::Value& o = ln->arr[idx_];
    value_[0] = u8w(o.strOr("name", ""));
    value_[1] = u8w(o.strOr("path", ""));
    value_[2] = u8w(o.strOr("icon", ""));
    focus_ = 0;
    hoverBtn_ = 0;
    for (int i = 0; i < 3; ++i) {
        caret_[i] = (int)value_[i].size();
        sel_[i] = -1;
        scroll_[i] = 0;
    }
    dragSel_ = false;

    HDC dc = GetDC(nullptr);
    dpi_ = GetDeviceCaps(dc, LOGPIXELSX) / 96.0f;
    ReleaseDC(nullptr, dc);
    if (dpi_ < 1.f) dpi_ = 1.f;

    if (!gfx_.init()) return false;

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &DockEdit::wndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kCls;
    RegisterClassExW(&wc);

    const int pw = (int)lround(kW * dpi_), ph = (int)lround(kH * dpi_);
    RECT wa{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
    const int px = wa.left + ((wa.right - wa.left) - pw) / 2;
    const int py = wa.top + ((wa.bottom - wa.top) - ph) / 2;

    owner_ = owner;
    hwnd_ = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOOLWINDOW, kCls, L"自定义 Dock 图标", WS_POPUP,
                            px, py, pw, ph, owner, nullptr, wc.hInstance, this);
    if (!hwnd_) return false;
    paint();
    ShowWindow(hwnd_, SW_SHOW);
    SetForegroundWindow(hwnd_);
    SetFocus(hwnd_);
    return true;
}

void DockEdit::close() {
    if (hwnd_) {
        HWND h = hwnd_;
        hwnd_ = nullptr;
        DestroyWindow(h);
    }
    if (owner_) {
        SetForegroundWindow(owner_);
        SetFocus(owner_);
    }
    owner_ = nullptr;
}

void DockEdit::refocus() {
    if (!hwnd_) return;
    SetForegroundWindow(hwnd_);
    SetFocus(hwnd_);
    paint();
}

void DockEdit::paint() {
    if (!hwnd_) return;
    const int pw = (int)lround(kW * dpi_), ph = (int)lround(kH * dpi_);
    if (!gfx_.beginFrame(pw, ph, dpi_)) return;

    // 卡片阴影（三层）
    gfx_.fillRounded(10.f, 16.f, kW - 20.f, kH - 26.f, 20.f, rgba(0x0F172A, 0.05f));
    gfx_.fillRounded(12.f, 14.f, kW - 24.f, kH - 24.f, 19.f, rgba(0x0F172A, 0.06f));
    gfx_.fillRounded(12.f, 12.f, kW - 24.f, kH - 26.f, 18.f, rgba(0xF1F5F9, 1.f));
    // 卡片
    gfx_.fillRounded(12.f, 12.f, kW - 24.f, kH - 30.f, 18.f, white(1.f));
    gfx_.strokeRounded(12.f, 12.f, kW - 24.f, kH - 30.f, 18.f, 1.f, rgba(0xDFE5EC, 1.f));

    // 标题
    gfx_.text(L"自定义 Dock 图标", 36.f, 30.f, 400.f, 26.f, 17.f, 700, rgba(0x1E293B, 1.f), 0, 1);
    gfx_.text(L"编辑这个快捷方式的名称、目标与图标", 36.f, 58.f, 520.f, 20.f, 12.f, 500,
              rgba(0x7C8899, 1.f), 0, 1);

    // 标签
    const wchar_t* labels[3] = {L"名称", L"目标路径", L"图标路径"};
    for (int i = 0; i < 3; ++i)
        gfx_.text(labels[i], 36.f, kBox[i].y, 76.f, kBox[i].h, 13.f, 600, rgba(0x475569, 1.f), 0, 1);

    // 输入框
    for (int i = 0; i < 3; ++i) {
        const R& b = kBox[i];
        const bool f = (focus_ == i);
        gfx_.fillRounded(b.x, b.y, b.w, b.h, 10.f, f ? white(1.f) : rgba(0xF8FAFC, 1.f));
        gfx_.strokeRounded(b.x, b.y, b.w, b.h, 10.f, f ? 1.8f : 1.f,
                           f ? rgba(0x2563EB, 1.f) : rgba(0xDFE5EC, 1.f));
        const float pad = 11.f, avail = b.w - pad * 2.f - 2.f;
        // 光标前的宽度决定可视起点，保证插入点始终可见
        const int n = (int)value_[i].size();
        int st = scroll_[i];
        if (st > caret_[i]) st = caret_[i];
        if (st < 0) st = 0;
        float leftW = gfx_.textWidth(value_[i].substr(st, caret_[i] - st), 13.5f, 500);
        while (leftW > avail * 0.82f && st < caret_[i]) {
            ++st;
            leftW = gfx_.textWidth(value_[i].substr(st, caret_[i] - st), 13.5f, 500);
        }
        scroll_[i] = st;
        std::wstring show = value_[i].substr(st);
        while (!show.empty() && gfx_.textWidth(show, 13.5f, 500) > avail) show.pop_back();
        const float textX = b.x + pad;

        // 选区高亮
        if (f && sel_[i] >= 0 && sel_[i] != caret_[i]) {
            int lo = (std::min)(sel_[i], caret_[i]);
            int hi = (std::max)(sel_[i], caret_[i]);
            int end = st + (int)show.size();
            lo = (std::max)(lo, st);
            hi = (std::min)(hi, end);
            if (hi > lo) {
                float x1 = textX + gfx_.textWidth(value_[i].substr(st, lo - st), 13.5f, 500);
                float x2 = textX + gfx_.textWidth(value_[i].substr(st, hi - st), 13.5f, 500);
                gfx_.fillRounded(x1, b.y + 6.f, x2 - x1, b.h - 12.f, 4.f, rgba(0x2563EB, 0.20f));
            }
        }

        if (!show.empty()) {
            gfx_.text(show, textX, b.y, avail, b.h, 13.5f, 500, rgba(0x0F172A, 1.f), 0, 1);
        } else if (i == 2 && n == 0) {
            gfx_.text(L"留空则自动使用目标程序 / 文件夹的图标", textX, b.y, avail, b.h, 12.5f, 500,
                      rgba(0x9AA7B8, 1.f), 0, 1);
        }
        if (f) {
            float cx = textX + gfx_.textWidth(value_[i].substr((size_t)st, (size_t)(caret_ - st)), 13.5f, 500);
            if (cx > textX + avail) cx = textX + avail;
            gfx_.fillRect(cx + 0.5f, b.y + 10.f, 1.7f, b.h - 20.f, rgba(0x2563EB, 1.f));
        }
    }

    // 按钮
    auto btn = [&](int id, const wchar_t* txt, bool primary) {
        const R& b = kBtns[id - 1];
        const bool hv = (hoverBtn_ == id);
        if (primary) {
            gfx_.fillRounded(b.x, b.y, b.w, b.h, 9.f, rgba(0x2563EB, hv ? 1.f : 0.94f));
        } else {
            gfx_.fillRounded(b.x, b.y, b.w, b.h, 9.f, rgba(hv ? 0xE7EEF7 : 0xF1F5F9, 1.f));
            gfx_.strokeRounded(b.x, b.y, b.w, b.h, 9.f, 1.f, rgba(0xDCE4ED, 1.f));
        }
        gfx_.text(txt, b.x, b.y, b.w, b.h, 12.5f, 600,
                  primary ? white(1.f) : rgba(0x334155, 1.f), 1, 1);
    };
    btn(1, L"文件…", false);
    btn(2, L"文件夹…", false);
    btn(3, L"选择…", false);
    btn(4, L"默认", false);
    btn(5, L"取消", false);
    btn(6, L"保存", true);

    if (gfx_.rt) gfx_.rt->EndDraw();
    std::vector<uint8_t> px;
    int stride = 0;
    if (!gfx_.readPixels(px, stride)) return;

    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = pw;
    bi.bmiHeader.biHeight = -ph;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    HDC sdc = GetDC(nullptr);
    HDC mdc = CreateCompatibleDC(sdc);
    void* bits = nullptr;
    HBITMAP hbm = CreateDIBSection(sdc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    ReleaseDC(nullptr, sdc);
    if (!hbm || !bits) return;
    memcpy(bits, px.data(), (size_t)stride * ph);
    HGDIOBJ old = SelectObject(mdc, hbm);
    RECT wr{};
    GetWindowRect(hwnd_, &wr);
    POINT dst{wr.left, wr.top};
    SIZE szp{pw, ph};
    POINT src{0, 0};
    BLENDFUNCTION blend{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
    UpdateLayeredWindow(hwnd_, nullptr, &dst, &szp, mdc, &src, 0, &blend, ULW_ALPHA);
    SelectObject(mdc, old);
    DeleteObject(hbm);
    DeleteDC(mdc);
}

bool DockEdit::hitBtn(int x, int y, int id) const {
    if (id < 1 || id > 6) return false;
    return inRect((float)x, (float)y, kBtns[id - 1]);
}

// 把输入框内的 x 坐标换算成字符索引
int DockEdit::charAtX(int i, float x) {
    const R& b = kBox[i];
    const float pad = 11.f;
    float rel = x - (b.x + pad);
    if (rel <= 0) return scroll_[i];
    const int st = scroll_[i];
    int best = st;
    float bestD = 1e9f;
    const int n = (int)value_[i].size();
    for (int k = st; k <= n; ++k) {
        float w = gfx_.textWidth(value_[i].substr(st, k - st), 13.5f, 500);
        float d = std::fabs(w - rel);
        if (d < bestD) { bestD = d; best = k; }
        if (w > rel + 40.f) break;
    }
    return best;
}

void DockEdit::deleteSelection(int i) {
    if (sel_[i] < 0 || sel_[i] == caret_[i]) return;
    int lo = (std::min)(sel_[i], caret_[i]);
    int hi = (std::max)(sel_[i], caret_[i]);
    value_[i].erase(lo, hi - lo);
    caret_[i] = lo;
    sel_[i] = -1;
}

void DockEdit::copySelection() {
    const int i = focus_;
    std::wstring sel;
    if (sel_[i] >= 0 && sel_[i] != caret_[i]) {
        int lo = (std::min)(sel_[i], caret_[i]);
        int hi = (std::max)(sel_[i], caret_[i]);
        sel = value_[i].substr(lo, hi - lo);
    }
    if (sel.empty()) return;
    if (!OpenClipboard(hwnd_)) return;
    EmptyClipboard();
    const size_t bytes = (sel.size() + 1) * sizeof(wchar_t);
    HGLOBAL hg = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (hg) {
        void* p = GlobalLock(hg);
        if (p) {
            memset(p, 0, bytes);
            memcpy(p, sel.c_str(), bytes);
            GlobalUnlock(hg);
            if (!SetClipboardData(CF_UNICODETEXT, hg)) GlobalFree(hg);
        } else {
            GlobalFree(hg);
        }
    }
    CloseClipboard();
}

void DockEdit::insertText(int i, const std::wstring& s) {
    deleteSelection(i);
    if (value_[i].size() + s.size() > 900) return;
    value_[i].insert(caret_[i], s);
    caret_[i] += (int)s.size();
    sel_[i] = -1;
}

void DockEdit::pickFile() {
    if (!hwnd_) return;
    wchar_t buf[1024] = {};
    wcsncpy_s(buf, value_[1].c_str(), 1023);
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = hwnd_;
    ofn.lpstrFilter =
        L"程序与快捷方式\0*.exe;*.lnk;*.bat;*.cmd\0所有文件\0*.*\0\0";
    ofn.lpstrFile = buf;
    ofn.nMaxFile = 1024;
    ofn.lpstrTitle = L"选择程序或文件";
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (GetOpenFileNameW(&ofn)) { value_[1] = buf; caret_[1] = (int)value_[1].size(); sel_[1] = -1; scroll_[1] = 0; }
    refocus();
}

void DockEdit::pickFolder() {
    if (!hwnd_) return;
    BROWSEINFOW bi{};
    bi.hwndOwner = hwnd_;
    bi.lpszTitle = L"选择文件夹";
    bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
    LPITEMIDLIST pidl = SHBrowseForFolderW(&bi);
    if (pidl) {
        wchar_t path[MAX_PATH] = {};
        if (SHGetPathFromIDListW(pidl, path)) { value_[1] = path; caret_[1] = (int)value_[1].size(); sel_[1] = -1; scroll_[1] = 0; }
        CoTaskMemFree(pidl);
    }
    refocus();
}

void DockEdit::pickIcon() {
    if (!hwnd_) return;
    wchar_t buf[1024] = {};
    wcsncpy_s(buf, value_[2].c_str(), 1023);
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = hwnd_;
    ofn.lpstrFilter =
        L"图标与图片\0*.ico;*.png;*.jpg;*.jpeg;*.webp;*.bmp;*.exe\0所有文件\0*.*\0\0";
    ofn.lpstrFile = buf;
    ofn.nMaxFile = 1024;
    ofn.lpstrTitle = L"选择图标或图片";
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (GetOpenFileNameW(&ofn)) { value_[2] = buf; caret_[2] = (int)value_[2].size(); sel_[2] = -1; scroll_[2] = 0; }
    refocus();
}

void DockEdit::save() {
    if (!cfg_ || idx_ < 0) return;
    js::Value* ln = cfg_->root.path("launcher");
    if (!ln || ln->type != js::Value::Type::Arr || idx_ >= (int)ln->arr.size()) return;
    js::Value& o = ln->arr[idx_];

    const std::wstring path = value_[1];
    if (!path.empty()) {
        o.set("path", js::Value::string(wu8(path)));
        const DWORD attr = GetFileAttributesW(path.c_str());
        const bool folder = (attr != INVALID_FILE_ATTRIBUTES) && (attr & FILE_ATTRIBUTE_DIRECTORY);
        std::erase_if(o.obj, [](const auto& kv) { return kv.first == "folder"; });
        if (folder) o.set("folder", js::Value::boolean(true));
        if (path.size() > 4 && _wcsicmp(path.c_str() + path.size() - 4, L".exe") == 0) {
            size_t s = path.find_last_of(L"\\/");
            std::wstring base = (s == std::wstring::npos) ? path : path.substr(s + 1);
            o.set("exe", js::Value::string(wu8(base)));
        }
    }
    const std::wstring name = value_[0];
    if (!name.empty()) o.set("name", js::Value::string(wu8(name)));
    std::erase_if(o.obj, [](const auto& kv) { return kv.first == "icon"; });
    if (!value_[2].empty()) o.set("icon", js::Value::string(wu8(value_[2])));

    cfg_->save();
    auto cb = onSaved_;
    close();
    if (cb) cb();
}

LRESULT CALLBACK DockEdit::wndProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    DockEdit* self = nullptr;
    if (msg == WM_NCCREATE) {
        CREATESTRUCTW* cs = (CREATESTRUCTW*)lp;
        self = (DockEdit*)cs->lpCreateParams;
        SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)self);
        self->hwnd_ = h;
    } else {
        self = (DockEdit*)GetWindowLongPtrW(h, GWLP_USERDATA);
    }
    if (!self) return DefWindowProcW(h, msg, wp, lp);
    return self->handle(msg, wp, lp);
}

LRESULT DockEdit::handle(UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_ERASEBKGND:
            return 1;
        case WM_LBUTTONDOWN: {
            const float x = (float)GET_X_LPARAM(lp) / dpi_;
            const float y = (float)GET_Y_LPARAM(lp) / dpi_;
            for (int i = 0; i < 3; ++i) {
                if (inRect(x, y, kBox[i])) {
                    focus_ = i;
                    // 按 列/行 规则定位光标，按住拖动可以选区
                    const int clickCount = 1;
                    (void)clickCount;
                    int at = charAtX(i, x);
                    if ((GetKeyState(VK_SHIFT) & 0x8000) && sel_[i] < 0) sel_[i] = caret_[i];
                    caret_[i] = at;
                    if (!(GetKeyState(VK_SHIFT) & 0x8000)) sel_[i] = -1;
                    dragSel_ = true;
                    SetCapture(hwnd_);
                    paint();
                    return 0;
                }
            }
            dragSel_ = false;
            for (int id = 1; id <= 6; ++id) {
                if (inRect(x, y, kBtns[id - 1])) {
                    if (id == 1) pickFile();
                    else if (id == 2) pickFolder();
                    else if (id == 3) pickIcon();
                    else if (id == 4) {
                        value_[2].clear();
                        paint();
                    } else if (id == 5) {
                        close();
                    } else {
                        save();
                    }
                    return 0;
                }
            }
            return 0;
        }
        case WM_MOUSEMOVE: {
            const float x = (float)GET_X_LPARAM(lp) / dpi_;
            const float y = (float)GET_Y_LPARAM(lp) / dpi_;
            if (dragSel_) {
                // 拖选：更新光标，锚点保持不变
                if (sel_[focus_] < 0) sel_[focus_] = caret_[focus_];
                int at = charAtX(focus_, x);
                if (at != caret_[focus_]) {
                    caret_[focus_] = at;
                    paint();
                }
                return 0;
            }
            int hv = 0;
            for (int id = 1; id <= 6; ++id)
                if (inRect(x, y, kBtns[id - 1])) hv = id;
            if (hv != hoverBtn_) {
                hoverBtn_ = hv;
                paint();
            }
            return 0;
        }
        case WM_LBUTTONUP:
            if (dragSel_) {
                dragSel_ = false;
                if (GetCapture() == hwnd_) ReleaseCapture();
                if (sel_[focus_] == caret_[focus_]) sel_[focus_] = -1;
                paint();
                return 0;
            }
            break;
        case WM_CHAR: {
            const wchar_t ch = (wchar_t)wp;
            if (ch >= 32 && ch != 127) {
                wchar_t buf[2] = {ch, 0};
                insertText(focus_, buf);
                paint();
            }
            return 0;
        }
        case WM_SETCURSOR: {
            POINT p;
            GetCursorPos(&p);
            ScreenToClient(hwnd_, &p);
            const float x = (float)p.x / dpi_, y = (float)p.y / dpi_;
            bool hand = false;
            for (int id = 1; id <= 6; ++id)
                if (inRect(x, y, kBtns[id - 1])) hand = true;
            SetCursor(LoadCursorW(nullptr, hand ? IDC_HAND : IDC_IBEAM));
            return TRUE;
        }
        case WM_KEYDOWN: {
            const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
            const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
            const int f = focus_;
            auto moveCaret = [&](int to) {
                to = (std::max)(0, (std::min)(to, (int)value_[f].size()));
                if (shift) {
                    if (sel_[f] < 0) sel_[f] = caret_[f];
                } else {
                    sel_[f] = -1;
                }
                caret_[f] = to;
                paint();
            };
            if (ctrl && wp == 'V') {
                if (OpenClipboard(hwnd_)) {
                    HANDLE h = GetClipboardData(CF_UNICODETEXT);
                    if (h) {
                        const wchar_t* p = (const wchar_t*)GlobalLock(h);
                        if (p) {
                            std::wstring ins;
                            for (const wchar_t* q = p; *q && ins.size() < 900; ++q)
                                if (*q >= 32 && *q != L'\r' && *q != L'\n') ins += *q;
                            GlobalUnlock(h);
                            if (!ins.empty()) insertText(f, ins);
                        }
                    }
                    CloseClipboard();
                    paint();
                }
                return 0;
            }
            if (ctrl && wp == 'C') {
                copySelection();
                return 0;
            }
            if (ctrl && wp == 'X') {
                copySelection();
                deleteSelection(f);
                paint();
                return 0;
            }
            if (ctrl && wp == 'A') {
                sel_[f] = 0;
                caret_[f] = (int)value_[f].size();
                paint();
                return 0;
            }
            if (wp == VK_LEFT) { moveCaret(caret_[f] - 1); return 0; }
            if (wp == VK_RIGHT) { moveCaret(caret_[f] + 1); return 0; }
            if (wp == VK_HOME) { moveCaret(0); return 0; }
            if (wp == VK_END) { moveCaret((int)value_[f].size()); return 0; }
            if (wp == VK_BACK) {
                if (sel_[f] >= 0 && sel_[f] != caret_[f]) {
                    deleteSelection(f);
                } else if (caret_[f] > 0) {
                    value_[f].erase(caret_[f] - 1, 1);
                    --caret_[f];
                }
                paint();
                return 0;
            }
            if (wp == VK_DELETE) {
                if (sel_[f] >= 0 && sel_[f] != caret_[f]) {
                    deleteSelection(f);
                } else if (caret_[f] < (int)value_[f].size()) {
                    value_[f].erase(caret_[f], 1);
                }
                paint();
                return 0;
            }
            if (wp == VK_ESCAPE) {
                close();
                return 0;
            }
            if (wp == VK_RETURN) {
                save();
                return 0;
            }
            if (wp == VK_TAB) {
                focus_ = (focus_ + 1) % 3;
                paint();
                return 0;
            }
            break;
        }
        case WM_DESTROY:
            hwnd_ = nullptr;
            return 0;
    }
    return hwnd_ ? DefWindowProcW(hwnd_, msg, wp, lp) : 0;
}
