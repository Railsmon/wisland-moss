#include "dock.h"

#include <d2d1helper.h>
#include <windows.h>
#include <commctrl.h>
#include <ole2.h>
#pragma comment(linker, "/manifestdependency:\"type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")
#include <commoncontrols.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <wincodec.h>
#include <windowsx.h>
#include <tlhelp32.h>

#include <algorithm>
#include <cmath>
#include <cstring>

#include "theme.h"
#include "styled_menu.h"
#include "fullscreen_state.h"

namespace {

const wchar_t* kCls = L"WislandCppDock";

std::wstring utf8toW(const std::string& s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), w.data(), n);
    return w;
}

std::string wcharToUtf8(const std::wstring& w) {
    if (w.empty()) return "";
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

bool fileExists(const std::wstring& p) {
    DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES;
}

// 直接把 png / ico 图片文件当图标用（用户自己放图时走这条）
HICON imageFileToIcon(const std::wstring& path) {
    const size_t dot = path.find_last_of(L'.');
    if (dot == std::wstring::npos) return nullptr;
    std::wstring ext = path.substr(dot);
    for (auto& c : ext) c = (wchar_t)towlower(c);
    if (ext == L".ico") {
        HICON h = (HICON)LoadImageW(nullptr, path.c_str(), IMAGE_ICON, 0, 0, LR_LOADFROMFILE);
        return h;
    }
    if (ext != L".png" && ext != L".jpg" && ext != L".jpeg" && ext != L".webp" &&
        ext != L".bmp")
        return nullptr;

    IWICImagingFactory* fac = nullptr;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(&fac))))
        return nullptr;
    IWICBitmapDecoder* dec = nullptr;
    IWICBitmapFrameDecode* frame = nullptr;
    IWICFormatConverter* conv = nullptr;
    HICON ic = nullptr;
    if (SUCCEEDED(fac->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ,
                                                 WICDecodeMetadataCacheOnDemand, &dec)) &&
        SUCCEEDED(dec->GetFrame(0, &frame)) && SUCCEEDED(fac->CreateFormatConverter(&conv)) &&
        SUCCEEDED(conv->Initialize(frame, GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone,
                                   nullptr, 0.0, WICBitmapPaletteTypeMedianCut))) {
        UINT w = 0, h = 0;
        conv->GetSize(&w, &h);
        if (w && h && w <= 1024 && h <= 1024) {
            BITMAPV5HEADER bi{};
            bi.bV5Size = sizeof(bi);
            bi.bV5Width = (LONG)w;
            bi.bV5Height = -(LONG)h;
            bi.bV5Planes = 1;
            bi.bV5BitCount = 32;
            bi.bV5Compression = BI_BITFIELDS;
            bi.bV5RedMask = 0x00FF0000;
            bi.bV5GreenMask = 0x0000FF00;
            bi.bV5BlueMask = 0x000000FF;
            bi.bV5AlphaMask = 0xFF000000;
            HDC dc = CreateCompatibleDC(nullptr);
            void* bits = nullptr;
            HBITMAP color = CreateDIBSection(dc, (BITMAPINFO*)&bi, DIB_RGB_COLORS, &bits,
                                             nullptr, 0);
            if (color && bits) {
                if (SUCCEEDED(conv->CopyPixels(nullptr, w * 4, w * h * 4, (BYTE*)bits))) {
                    HBITMAP mask = CreateBitmap((int)w, (int)h, 1, 1, nullptr);
                    ICONINFO ii{};
                    ii.fIcon = TRUE;
                    ii.hbmColor = color;
                    ii.hbmMask = mask;
                    ic = CreateIconIndirect(&ii);
                    if (mask) DeleteObject(mask);
                }
                DeleteObject(color);
            }
            DeleteDC(dc);
        }
    }
    if (conv) conv->Release();
    if (frame) frame->Release();
    if (dec) dec->Release();
    fac->Release();
    return ic;
}

struct ShortcutInfo {
    std::wstring target;
    std::wstring icon;
    int iconIndex = 0;
};

std::wstring dirOf(const std::wstring& path) {
    std::wstring p = path;
    for (auto& c : p) if (c == L'/') c = L'\\';
    const size_t s = p.find_last_of(L'\\');
    return s == std::wstring::npos ? L"" : p.substr(0, s + 1);
}

// 解析快捷方式自带的 IconLocation（资源管理器显示图标时优先用它，而不是目标 exe 的资源）
std::wstring normalizeIconPath(const std::wstring& raw, const std::wstring& lnkPath,
                               const std::wstring& target) {
    std::wstring p = raw;
    while (!p.empty() && (p.front() == L' ' || p.front() == L'\t')) p.erase(p.begin());
    while (!p.empty() && (p.back() == L' ' || p.back() == L'\t')) p.pop_back();
    if (p.size() >= 2 && p.front() == L'"' && p.back() == L'"') p = p.substr(1, p.size() - 2);
    if (p.empty()) return L"";
    wchar_t exp[MAX_PATH * 4]{};
    constexpr DWORD kExpCap = (DWORD)(sizeof(exp) / sizeof(exp[0]));
    const DWORD n = ExpandEnvironmentStringsW(p.c_str(), exp, kExpCap);
    if (n > 0 && n < kExpCap) p = exp;
    for (auto& c : p) if (c == L'/') c = L'\\';
    if (!PathIsRelativeW(p.c_str())) return p;
    const std::wstring d1 = dirOf(lnkPath);
    const std::wstring d2 = target.empty() ? L"" : dirOf(target);
    for (const std::wstring& d : {d1, d2}) {
        if (d.empty()) continue;
        const std::wstring c = d + p;
        if (GetFileAttributesW(c.c_str()) != INVALID_FILE_ATTRIBUTES) return c;
    }
    return d1.empty() ? p : d1 + p;
}

ShortcutInfo resolveShortcut(const std::wstring& path, bool wantIcon) {
    ShortcutInfo out;
    const size_t dot = path.find_last_of(L'.');
    if (dot == std::wstring::npos) return out;
    std::wstring ext = path.substr(dot);
    for (auto& c : ext) c = (wchar_t)towlower(c);
    if (ext == L".url") {
        wchar_t buf[1024]{};
        GetPrivateProfileStringW(L"InternetShortcut", L"IconFile", L"", buf, 1024, path.c_str());
        out.icon = normalizeIconPath(buf, path, L"");
        out.iconIndex = GetPrivateProfileIntW(L"InternetShortcut", L"IconIndex", 0, path.c_str());
        return out;
    }
    if (ext != L".lnk") return out;
    static const GUID kCLSID_ShellLink = {0x00021401, 0x0000, 0x0000, {0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};
    IShellLinkW* sl = nullptr;
    IPersistFile* pf = nullptr;
    if (SUCCEEDED(CoCreateInstance(kCLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, __uuidof(IShellLinkW), (void**)&sl)) && sl) {
        if (SUCCEEDED(sl->QueryInterface(__uuidof(IPersistFile), (void**)&pf)) && pf) {
            if (SUCCEEDED(pf->Load(path.c_str(), STGM_READ))) {
                wchar_t buf[MAX_PATH * 2]{};
                WIN32_FIND_DATAW fd{};
                if (SUCCEEDED(sl->GetPath(buf, MAX_PATH * 2, &fd, 0)) && buf[0]) out.target = buf;
                if (wantIcon) {
                    wchar_t ibuf[MAX_PATH * 2]{};
                    int idx = 0;
                    if (SUCCEEDED(sl->GetIconLocation(ibuf, MAX_PATH * 2, &idx)) && ibuf[0]) {
                        out.icon = normalizeIconPath(ibuf, path, out.target);
                        out.iconIndex = idx;
                    }
                }
            }
            pf->Release();
        }
        sl->Release();
    }
    return out;
}

std::wstring resolveShortcutTarget(const std::wstring& path) {
    return resolveShortcut(path, false).target;
}

// 按指定索引从可执行文件 / DLL / .ico 中取高清图标
HICON loadIconAt(const std::wstring& file, int index) {
    if (file.empty() || GetFileAttributesW(file.c_str()) == INVALID_FILE_ATTRIBUTES) return nullptr;
    const size_t dot = file.find_last_of(L'.');
    std::wstring ext = dot == std::wstring::npos ? L"" : file.substr(dot);
    for (auto& c : ext) c = (wchar_t)towlower(c);
    if (ext != L".ico") {
        if (HICON pic = imageFileToIcon(file)) return pic;
    }
    const UINT sizes[2] = {256, 48};
    for (UINT sz : sizes) {
        HICON lg = nullptr, sm = nullptr;
        const HRESULT hr = SHDefExtractIconW(file.c_str(), index, 0, &lg, &sm,
                                             MAKELONG(sz, sz));
        if (sm) DestroyIcon(sm);
        if (SUCCEEDED(hr) && lg) return lg;
        if (lg) DestroyIcon(lg);
    }
    if (ext == L".ico" && index == 0) {
        if (HICON pic = imageFileToIcon(file)) return pic;
    }
    HICON icoLarge = nullptr, icoSmall = nullptr;
    if (ExtractIconExW(file.c_str(), index, &icoLarge, &icoSmall, 1) > 0 && icoLarge) {
        if (icoSmall) DestroyIcon(icoSmall);
        return icoLarge;
    }
    if (icoSmall) DestroyIcon(icoSmall);
    return nullptr;
}

// 高清系统图标（Jumbo 256 → ExtraLarge 48 → 普通 32）：与原版 file_icon 一致，
// 优先走 Shell ImageList，特殊文件夹（::{CLSID} / shell:）先解析成 PIDL 再查询。
HICON shellHiResIcon(const std::wstring& path, bool folder) {
    SHFILEINFOW sfi{};
    UINT flags = SHGFI_SYSICONINDEX;
    PIDLIST_ABSOLUTE pidl = nullptr;
    const wchar_t* target = path.c_str();
    int targetAttr = 0;
    if (path.rfind(L"::", 0) == 0 || path.rfind(L"shell:", 0) == 0) {
        std::wstring spec = path.rfind(L"::", 0) == 0 ? (L"shell:" + path) : path;
        if (SUCCEEDED(SHParseDisplayName(spec.c_str(), nullptr, &pidl, 0, nullptr)) && pidl) {
            target = (const wchar_t*)pidl;
            flags |= SHGFI_PIDL;
        } else {
            flags |= SHGFI_USEFILEATTRIBUTES;
            targetAttr = FILE_ATTRIBUTE_DIRECTORY;
        }
    } else if (!fileExists(path)) {
        flags |= SHGFI_USEFILEATTRIBUTES;
        targetAttr = folder ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
    }
    const bool ok = SHGetFileInfoW(target, targetAttr, &sfi, sizeof(sfi), flags) != 0;
    if (pidl) CoTaskMemFree(pidl);
    if (!ok) return nullptr;
    const int levels[2] = {SHIL_JUMBO, SHIL_EXTRALARGE};
    for (int lv : levels) {
        IImageList* pil = nullptr;
        if (SUCCEEDED(SHGetImageList(lv, IID_PPV_ARGS(&pil))) && pil) {
            HICON h = nullptr;
            if (SUCCEEDED(pil->GetIcon(sfi.iIcon, ILD_TRANSPARENT, &h)) && h) {
                pil->Release();
                return h;
            }
            pil->Release();
        }
    }
    return nullptr;
}

// 从文件 / 文件夹 / 快捷方式取图标
HICON loadIcon(const std::wstring& path, bool folder) {
    if (path.empty()) return nullptr;
    if (fileExists(path)) {
        if (HICON pic = imageFileToIcon(path)) return pic;
    }
    const ShortcutInfo sc = folder ? ShortcutInfo{} : resolveShortcut(path, true);
    // 快捷方式显式指定的图标位置优先（与资源管理器一致），避免忽略 IconLocation
    // 直接取目标 exe 图标而落到通用默认图标（如 sai2.exe 本身是通用图标、快捷方式指向 sai-icon）。
    if (!sc.icon.empty() && fileExists(sc.icon)) {
        if (HICON pic = loadIconAt(sc.icon, sc.iconIndex)) return pic;
    }
    std::wstring target = sc.target;
    if (!target.empty() && GetFileAttributesW(target.c_str()) != INVALID_FILE_ATTRIBUTES) {
        if (HICON pic = imageFileToIcon(target)) return pic;
    }
    // 先取 Shell 清晰图标（Jumbo 256/ExtraLarge），避免 ExtractIconEx 只有 32px 导致
    // 不同来源的图标清晰度和内边距不一致、在同一排里看起来大小不齐。
    if (HICON hi = shellHiResIcon(target.empty() ? path : target, folder)) return hi;
    HICON ic = nullptr;
    if (!folder && path.rfind(L"::", 0) != 0) {
        HICON icoBig = nullptr, icoSmall = nullptr;
        int got = ExtractIconExW(path.c_str(), 0, &icoBig, &icoSmall, 1);
        if (got > 0 && icoSmall) DestroyIcon(icoSmall);
        if (got > 0) ic = icoBig;
    }
    if (!ic) {
        SHFILEINFOW sfi{};
        DWORD attr = folder ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
        UINT flags = SHGFI_ICON | SHGFI_LARGEICON | SHGFI_SHELLICONSIZE;
        if (!fileExists(path) || path.rfind(L"::", 0) == 0) flags |= SHGFI_USEFILEATTRIBUTES;
        if (SHGetFileInfoW(path.c_str(), attr, &sfi, sizeof(sfi), flags)) ic = sfi.hIcon;
    }
    return ic;
}

}  // namespace

// 供外部（调试 / 岛内跳转）直接打开 launcher 项的编辑对话框
void Dock::openLauncherEdit(int launchIdx) {
    if (!hwnd_ || !cfg_) return;
    edit_.open(hwnd_, cfg_, launchIdx, [this] { reload(); });
}


// 供其他模块复用（岛内快速启动页取图标）
HICON loadIconShared(const std::wstring& path, bool folder) { return loadIcon(path, folder); }

// ---------------- DockGhost：拖动跟随虚影 ----------------

LRESULT CALLBACK DockGhost::wndProc(HWND h, UINT m, WPARAM wp, LPARAM lp) {
    return DefWindowProcW(h, m, wp, lp);
}

bool DockGhost::create() {
    if (hwnd_) return true;
    if (!gfx_.init()) return false;
    const wchar_t* cls = L"WislandCppDockGhost";
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &DockGhost::wndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = cls;
    RegisterClassExW(&wc);
    hwnd_ = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT,
                            cls, L"", WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, wc.hInstance,
                            nullptr);
    return hwnd_ != nullptr;
}

void DockGhost::destroy() {
    if (bmp_) { bmp_->Release(); bmp_ = nullptr; }
    if (hwnd_) { DestroyWindow(hwnd_); hwnd_ = nullptr; }
    shown_ = false;
}

void DockGhost::hide() {
    if (hwnd_ && shown_) ShowWindow(hwnd_, SW_HIDE);
    shown_ = false;
}

void DockGhost::place(POINT pt, bool removeMode, float dpi) {
    if (!hwnd_) return;
    dpi_ = dpi;
    const int w = (int)lround(128.0f * dpi);
    const int h = (int)lround(96.0f * dpi);
    px_ = pt.x - w / 2;
    py_ = pt.y - (int)lround(32.0f * dpi);
    if (!shown_ || removeMode != remove_ || dirty_) {
        remove_ = removeMode;
        paint();
        dirty_ = false;
        if (!shown_) {
            ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
            shown_ = true;
        }
    } else {
        SetWindowPos(hwnd_, HWND_TOPMOST, px_, py_, 0, 0,
                     SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
    }
}

void DockGhost::paint() {
    if (!hwnd_) return;
    const int w = (int)lround(128.0f * dpi_);
    const int h = (int)lround(96.0f * dpi_);
    if (!gfx_.beginFrame(w, h, dpi_)) return;
    if (!bmp_ && ico_) bmp_ = gfx_.iconBitmap(ico_, 96);
    const float cx = 64.f;
    const float x = cx - 24.f, y = 6.f, sz = 48.f;
    const float op = remove_ ? 0.72f : 0.90f;
    if (bmp_) {
        gfx_.drawBitmap(bmp_, x, y, sz, sz, op);
    } else {
        gfx_.fillRounded(x, y, sz, sz, sz * 0.24f, rgba(0x27303F, 0.62f * op));
        if (!name_.empty())
            gfx_.text(name_.substr(0, 1), x, y, sz, sz, sz * 0.44f, 700, white(0.95f * op), 1, 1);
    }
    if (remove_) {
        const float bx = x + sz - 14.f, by = y - 2.f;
        gfx_.fillCircle(bx + 9.f, by + 9.f, 9.f, rgba(0xDC2626, 1.f));
        gfx_.strokePath({D2D1::Point2F(bx + 5.4f, by + 5.4f),
                         D2D1::Point2F(bx + 12.6f, by + 12.6f)}, 2.1f, white(1.f));
        gfx_.strokePath({D2D1::Point2F(bx + 12.6f, by + 5.4f),
                         D2D1::Point2F(bx + 5.4f, by + 12.6f)}, 2.1f, white(1.f));
        const float pw = 96.f, ph = 22.f;
        const float pxx = cx - pw / 2.f, pyy = 60.f;
        gfx_.fillRounded(pxx, pyy, pw, ph, ph / 2.f, rgba(0xDC2626, 0.90f));
        gfx_.text(L"松手从 Dock 移除", pxx, pyy, pw, ph, 11.f, 600, white(1.f), 1, 1);
    }
    if (gfx_.rt) gfx_.rt->EndDraw();
    std::vector<uint8_t> px;
    int stride = 0;
    if (!gfx_.readPixels(px, stride)) return;

    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    HDC sdc = GetDC(nullptr);
    HDC mdc = CreateCompatibleDC(sdc);
    void* bits = nullptr;
    HBITMAP hbm = CreateDIBSection(sdc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    ReleaseDC(nullptr, sdc);
    if (!hbm || !bits) return;
    memcpy(bits, px.data(), (size_t)stride * h);
    HGDIOBJ old = SelectObject(mdc, hbm);
    POINT dst{px_, py_};
    SIZE szp{w, h};
    POINT src{0, 0};
    BLENDFUNCTION blend{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
    UpdateLayeredWindow(hwnd_, nullptr, &dst, &szp, mdc, &src, 0, &blend, ULW_ALPHA);
    SelectObject(mdc, old);
    DeleteObject(hbm);
    DeleteDC(mdc);
}

bool Dock::darkTheme() const {
    std::string t = cfg_ ? cfg_->root.strOr("island.theme", "dark") : "dark";
    if (cfg_ && t == "custom") t = cfg_->root.strOr("skin.custom.base", "dark");
    if (t == "auto") t = theme().dark ? "dark" : "light";
    return t != "light";
}

bool Dock::create(Config* cfg) {
    cfg_ = cfg;
    const bool dbg = GetEnvironmentVariableW(L"WISLAND_DOCKDBG", nullptr, 0) != 0;
    if (!gfx_.init()) return false;

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = &Dock::wndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kCls;
    ATOM atom = RegisterClassExW(&wc);

    hwnd_ = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, kCls, L"Wisland Dock",
                            WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, wc.hInstance, this);
    if (!hwnd_) return false;
    // Dock 的提示沿用原版 QtWidgets.QToolTip：浅色小提示，而非灵动岛导航气泡
    tip_.setStyle(HintWindow::QtToolTip);
    DragAcceptFiles(hwnd_, TRUE);
    // 以管理员身份运行时允许普通权限的资源管理器继续向 Dock 拖放
    ChangeWindowMessageFilterEx(hwnd_, WM_DROPFILES, MSGFLT_ALLOW, nullptr);
    ChangeWindowMessageFilterEx(hwnd_, WM_COPYDATA, MSGFLT_ALLOW, nullptr);
    ChangeWindowMessageFilterEx(hwnd_, 0x0049 /* WM_COPYGLOBALDATA */, MSGFLT_ALLOW, nullptr);
    dropTarget_ = new DockDropTarget(this);
    if (FAILED(RegisterDragDrop(hwnd_, dropTarget_))) {
        dropTarget_->Release();
        dropTarget_ = nullptr;
    }
    if (dbg) {
        std::wstring msg = L"dock atom=" + std::to_wstring(atom) + L" hwnd=" +
                           std::to_wstring((long long)(LONG_PTR)hwnd_);
        std::string a = "D:\\wisland-cpp\\shots\\dock_dbg.txt";
        FILE* f = nullptr;
        if (fopen_s(&f, a.c_str(), "w") == 0 && f) {
            fwrite(msg.c_str(), 2, msg.size(), f);
            fclose(f);
        }
    }

    hideTimer_ = SetTimer(hwnd_, 2, 120, nullptr);
    reload();
    return true;
}

void Dock::destroy() {
    if (hideTimer_) { KillTimer(hwnd_, hideTimer_); hideTimer_ = 0; }
    if (animTimer_) { KillTimer(hwnd_, animTimer_); animTimer_ = 0; }
    ghost_.destroy();
    tip_.destroy();
    if (dropTarget_) {
        if (hwnd_) RevokeDragDrop(hwnd_);
        dropTarget_->Release();
        dropTarget_ = nullptr;
    }
    releaseItems();
    if (hwnd_) { DestroyWindow(hwnd_); hwnd_ = nullptr; }
    gfx_.shutdown();
}

void Dock::releaseItems() {
    for (auto& it : items_) {
        if (it.bmp) { it.bmp->Release(); it.bmp = nullptr; }
        if (it.ico) { DestroyIcon(it.ico); it.ico = nullptr; }
    }
    items_.clear();
}

namespace {
BOOL CALLBACK collectRunningWindow(HWND w, LPARAM lp) {
    if (!IsWindowVisible(w)) return TRUE;
    DWORD pid = 0;
    GetWindowThreadProcessId(w, &pid);
    if (!pid) return TRUE;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return TRUE;
    wchar_t buf[MAX_PATH * 2];
    DWORD len = MAX_PATH * 2;
    if (QueryFullProcessImageNameW(h, 0, buf, &len)) {
        std::wstring full(buf, len);
        size_t pos = full.find_last_of(L"\\/");
        std::wstring base = pos == std::wstring::npos ? full : full.substr(pos + 1);
        for (auto& c : base) c = (wchar_t)towlower(c);
        auto* v = (std::vector<std::wstring>*)lp;
        if (!base.empty() && std::find(v->begin(), v->end(), base) == v->end()) v->push_back(base);
    }
    CloseHandle(h);
    return TRUE;
}

std::wstring fmtBytes(unsigned long long n) {
    double v = (double)n;
    const wchar_t* units[4] = {L"B", L"KB", L"MB", L"GB"};
    int u = 0;
    while (v >= 1024.0 && u < 3) { v /= 1024.0; ++u; }
    wchar_t buf[64];
    if (u == 0) swprintf(buf, 64, L"%.0f %ls", v, units[u]);
    else swprintf(buf, 64, L"%.1f %ls", v, units[u]);
    return buf;
}
}  // namespace

void Dock::refreshRunning() {
    runningExes_.clear();
    if (enabled() && showDot()) EnumWindows(collectRunningWindow, (LPARAM)&runningExes_);
    runPollMs_ = GetTickCount64();
}

bool Dock::isRunning(const std::wstring& exe) const {
    if (exe.empty()) return false;
    std::wstring low = exe;
    for (auto& c : low) c = (wchar_t)towlower(c);
    return std::find(runningExes_.begin(), runningExes_.end(), low) != runningExes_.end();
}

void Dock::buildItems() {
    releaseItems();
    if (!cfg_) return;
    js::Value* di = cfg_->root.path("dock.items");

    struct SysDef {
        const char* key;
        const wchar_t* name;
        const wchar_t* path;
        bool folder;
    };
    SysDef defs[] = {
        {"start", L"开始", L"", false},
        {"recycle", L"回收站", L"::{645FF040-5081-101B-9F08-00AA002F954E}", true},
        {"explorer", L"文件资源管理器", L"C:\\Windows\\explorer.exe", false},
        {"control", L"控制面板", L"C:\\Windows\\System32\\control.exe", false},
    };
    for (auto& d : defs) {
        bool on = true;
        if (di && di->type == js::Value::Type::Obj) {
            const js::Value* v = di->path(d.key);
            if (v && v->type == js::Value::Type::Bool) on = v->b;
        }
        if (!on) continue;
        DockItem it;
        it.name = d.name;
        it.path = d.path;
        it.sysKey = d.key;
        it.folder = d.folder;
        if (!it.path.empty()) it.ico = loadIcon(it.path, it.folder);
        items_.push_back(it);
    }

    if (cfg_->root.boolOr("dock.show_apps", true)) {
        const js::Value* ln = cfg_->root.path("launcher");
        if (ln && ln->type == js::Value::Type::Arr) {
            for (size_t i = 0; i < ln->arr.size(); ++i) {
                const js::Value& o = ln->arr[i];
                std::wstring p = utf8toW(o.strOr("path", ""));
                if (p.empty() || !fileExists(p)) continue;
                // Shell API 不认正斜杠，统一反斜杠后图标查询才和原版一致
                if (p.rfind(L"shell:", 0) != 0 && p.rfind(L"::", 0) != 0)
                    for (auto& c : p) if (c == L'/') c = L'\\';
                DockItem it;
                it.name = utf8toW(o.strOr("name", ""));
                if (it.name.empty()) {
                    size_t s = p.find_last_of(L"\\/");
                    it.name = s == std::wstring::npos ? p : p.substr(s + 1);
                }
                it.path = p;
                it.exe = utf8toW(o.strOr("exe", ""));
                if (it.exe.empty() && p.size() > 4 && p.substr(p.size() - 4) == L".exe")
                    it.exe = it.name;
                it.launchIdx = (int)i;
                DWORD attr = GetFileAttributesW(p.c_str());
                it.folder = (attr & FILE_ATTRIBUTE_DIRECTORY) != 0;
                std::wstring ic = utf8toW(o.strOr("icon", ""));
                it.ico = loadIcon(ic.empty() ? p : ic, it.folder);
                items_.push_back(it);
            }
        }
    }

    const int n = (int)items_.size();
    animInit_ = false;
    layoutBases();
    for (int i = 0; i < n; ++i) {
        scales_[i] = 1.f;
        curX_[i] = 0;
        curY_[i] = 0;
        curW_[i] = iconSize();
        items_[i].bounceT = 0.f;
    }
    hover_ = -1;
    mag_ = magTarget_ = 0.f;
    smoothAxis_ = cursorAxis_ = -1.f;
}

// 按当前 items_ 的顺序重算基准坐标与整体尺寸（拖动交换顺序时复用）
void Dock::layoutBases() {
    const int n = (int)items_.size();
    vertical_ = vertical();
    float icon = iconSize();
    float gap = iconGap();
    float head = icon * (std::max)(0.2f, (maxScale() - 1.0f)) + LABEL_H + 14;
    float side = (std::max)(36.0f, icon * (0.9f + 0.45f * maxScale()));
    float refl = showReflection() ? icon * REFLECT : 8.f;
    float span = n > 0 ? n * icon + (n - 1) * gap : 80.f;
    if (vertical_) {
        w_ = head + PAD * 2 + icon + refl;
        h_ = (std::max)(60.0f, side * 2 + PAD * 2 + span);
    } else {
        w_ = (std::max)(60.0f, side * 2 + PAD * 2 + span);
        h_ = (std::max)(60.0f, head + PAD * 2 + icon + refl);
    }
    float y0 = side + PAD + icon / 2;
    float x0 = side + PAD + icon / 2;
    for (int i = 0; i < n; ++i) {
        baseX_[i] = vertical_ ? 0 : x0 + i * (icon + gap);
        baseY_[i] = vertical_ ? y0 + i * (icon + gap) : 0;
        if (!animInit_) {
            animX_[i] = baseX_[i];
            animY_[i] = baseY_[i];
        }
        if (scales_[i] <= 0) scales_[i] = 1.f;
        curW_[i] = icon * scales_[i];
    }
    animInit_ = true;
}

std::wstring Dock::diagSummary() const {
    if (!enabled()) return L"已关闭 · Dock 栏当前被禁用";
    bool vis = hwnd_ && IsWindowVisible(hwnd_);
    const wchar_t* st = dragging_ ? L"拖动中"
                        : dropActive_ ? L"拖入目标"
                        : autoHidden_ ? L"已自动隐藏"
                        : vis ? L"可见" : L"隐藏";
    std::string z = zMode();
    const wchar_t* zt = z == "top" ? L"置顶" : (z == "bottom" ? L"底层" : L"普通");
    wchar_t buf[256];
    swprintf(buf, 256, L"状态=%ls · 图标 %zu 个 · 层级=%ls · 自动隐藏=%ls · 岛展开=%ls", st, items_.size(), zt,
             autoHide() ? L"开" : L"关", islandExpanded_ ? L"是" : L"否");
    return buf;
}

void Dock::reload() {
    if (!hwnd_) return;
    buildItems();
    const bool on = enabled();
    if (!on || fsHidden_) {
        ShowWindow(hwnd_, SW_HIDE);
        return;
    }
    computeWave();
    refreshRunning();
    position();
    applyWindowMode();
    autoHidden_ = false;
    ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
    dirty_ = true;
    paint();
    if (GetEnvironmentVariableW(L"WISLAND_DOCKDBG", nullptr, 0)) {
        RECT rc{};
        GetWindowRect(hwnd_, &rc);
        std::wstring msg = L"reload w=" + std::to_wstring((int)w_) + L" h=" + std::to_wstring((int)h_) +
                           L" items=" + std::to_wstring(items_.size()) + L" rect=" +
                           std::to_wstring(rc.left) + L"," + std::to_wstring(rc.top) + L"," +
                           std::to_wstring(rc.right) + L"," + std::to_wstring(rc.bottom) +
                           L" vis=" + std::to_wstring(IsWindowVisible(hwnd_));
        FILE* f = nullptr;
        if (fopen_s(&f, "D:\\wisland-cpp\\shots\\dock_dbg.txt", "a") == 0 && f) {
            fwrite(msg.c_str(), 2, msg.size(), f);
            fwrite(L"\n", 2, 1, f);
            fclose(f);
        }
    }
}

void Dock::applyWindowMode() {
    if (!hwnd_) return;
    std::string z = zMode();
    HWND ins = nullptr;
    if (z == "top") ins = HWND_TOPMOST;
    else if (z == "bottom") ins = HWND_BOTTOM;
    else ins = HWND_NOTOPMOST;
    SetWindowPos(hwnd_, ins, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
}

void Dock::position() {
    if (!hwnd_) return;
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    HMONITOR mon = MonitorFromWindow(hwnd_, MONITOR_DEFAULTTOPRIMARY);
    if (!mon || !GetMonitorInfoW(mon, &mi)) return;
    RECT g = mi.rcWork;
    dpi_ = (float)GetDpiForWindow(hwnd_) / 96.f;
    if (dpi_ <= 0.f) dpi_ = 1.f;
    int w = (int)lround(w_ * dpi_), h = (int)lround(h_ * dpi_);
    double off = offset();
    float m = edgeMargin();
    int x = 0, y = 0;
    std::string e = edge();
    if (e == "bottom") {
        x = (int)lround(g.left + (g.right - g.left - w) * off);
        y = g.bottom - h - (int)lround(m);
    } else if (e == "top") {
        x = (int)lround(g.left + (g.right - g.left - w) * off);
        y = g.top + (int)lround(m);
    } else if (e == "left") {
        x = g.left + (int)lround(m);
        y = (int)lround(g.top + (g.bottom - g.top - h) * off);
    } else {
        x = g.right - w - (int)lround(m);
        y = (int)lround(g.top + (g.bottom - g.top - h) * off);
    }
    SetWindowPos(hwnd_, nullptr, x, y, w, h, SWP_NOZORDER | SWP_NOACTIVATE);
}

// 波浪放大：与 Python 版一致的指数衰减 + 推开位移
void Dock::computeWave() {
    const int n = (int)items_.size();
    const float icon = iconSize();
    const float gap = iconGap();
    const bool refl = showReflection();
    const float reflH = refl ? icon * REFLECT : 8.f;
    vertical_ = vertical();
    if (n == 0) {
        shelf_ = {};
        return;
    }
    const float ms = (std::max)(1.0f, maxScale());
    const float sigma = icon * 1.12f;
    const bool active = (smoothAxis_ >= 0 && mag_ > 0.002f && ms > 1.001f);
    for (int i = 0; i < n; ++i) {
        float base = vertical_ ? animY_[i] : animX_[i];
        float s = 1.f;
        if (active) {
            float d = base - smoothAxis_;
            s = 1.f + (ms - 1.f) * mag_ * std::exp(-(d * d) / (2.f * sigma * sigma));
        }
        scales_[i] = s;
    }
    float centers[64];
    for (int i = 0; i < n; ++i) centers[i] = vertical_ ? animY_[i] : animX_[i];
    if (active) {
        float offs[64]{};
        for (int i = 0; i < n; ++i) {
            float extra = (scales_[i] - 1.f) * icon * 0.62f;
            for (int j = 0; j < n; ++j) {
                if (j == i) continue;
                float decay = std::pow(0.6f, (float)std::abs(j - i));
                if (j < i) offs[j] -= extra * decay;
                else offs[j] += extra * decay;
            }
        }
        float shifted[64];
        for (int i = 0; i < n; ++i) shifted[i] = centers[i] + offs[i];
        float minGap = gap * 0.85f;
        for (int i = 1; i < n; ++i) {
            float need = shifted[i - 1] + (scales_[i - 1] + scales_[i]) * icon * 0.5f + minGap;
            if (shifted[i] < need) {
                float diff = need - shifted[i];
                for (int k = i; k < n; ++k) shifted[k] += diff;
                for (int k = 0; k < n; ++k) shifted[k] -= diff * 0.5f;
            }
        }
        for (int i = 0; i < n; ++i) centers[i] = shifted[i];
    }

    std::string style = bgStyle();
    std::string e = edge();
    vertical_ = vertical();
    float shelfPad = style == "pill" ? 8.f : PAD;
    float firstL = 1e9f, lastR = -1e9f, firstT = 1e9f, lastB = -1e9f;
    for (int i = 0; i < n; ++i) {
        float sz = icon * scales_[i];
        float lift = 0.f;
        if (e == "bottom") {
            float baseBottom = h_ - PAD - reflH;
            lift = (scales_[i] - 1.f) * (icon * 0.22f);
            curX_[i] = centers[i] - sz / 2;
            curY_[i] = baseBottom - sz - lift;
        } else if (e == "top") {
            float baseTop = PAD;
            lift = (scales_[i] - 1.f) * (icon * 0.22f);
            curX_[i] = centers[i] - sz / 2;
            curY_[i] = baseTop + lift;
        } else if (e == "left") {
            float baseLeft = PAD + reflH;
            lift = (scales_[i] - 1.f) * (icon * 0.08f);
            curX_[i] = baseLeft + lift;
            curY_[i] = centers[i] - sz / 2;
        } else {
            float baseRight = w_ - PAD - reflH;
            lift = (scales_[i] - 1.f) * (icon * 0.08f);
            curX_[i] = baseRight - sz - lift;
            curY_[i] = centers[i] - sz / 2;
        }
        curW_[i] = sz;
        firstL = (std::min)(firstL, curX_[i]);
        lastR = (std::max)(lastR, curX_[i] + sz);
        firstT = (std::min)(firstT, curY_[i]);
        lastB = (std::max)(lastB, curY_[i] + sz);
    }
    (void)firstL;
    (void)lastR;
    (void)firstT;
    (void)lastB;

    if (e == "bottom") {
        float baseBottom = h_ - PAD - reflH;
        if (style == "pill") {
            float top_y = baseBottom - icon - 8.f;
            float sh_h = icon + (refl ? reflH : 0.f) + 14.f;
            shelf_ = {(long)(firstL - shelfPad), (long)top_y, (long)(lastR + shelfPad),
                      (long)(top_y + sh_h)};
        } else {
            float top_y = baseBottom - icon * 0.38f;
            float sh_h = icon * 0.38f + (refl ? reflH : 0.f) + PAD - 2.f;
            shelf_ = {(long)(firstL - shelfPad), (long)top_y, (long)(lastR + shelfPad),
                      (long)(top_y + sh_h)};
        }
    } else if (e == "top") {
        float baseTop = PAD;
        shelf_ = {(long)(firstL - shelfPad), 2,
                  (long)(lastR + shelfPad), (long)(baseTop + icon + PAD - 2.f)};
    } else if (e == "left") {
        float baseLeft = PAD + reflH;
        float shw = baseLeft + icon * (style == "pill" ? 0.95f : 0.40f) - 2.f;
        shelf_ = {2, (long)(firstT - shelfPad), (long)shw, (long)(lastB + shelfPad)};
    } else {
        float shw = icon * (style == "pill" ? 0.95f : 0.40f) + reflH + PAD - 2.f;
        shelf_ = {(long)(w_ - shw - 2.f), (long)(firstT - shelfPad), (long)(w_ - 2),
                  (long)(lastB + shelfPad)};
    }
}

// 悬停判定带：背景板 ∪ 所有图标当前矩形，再外扩 12/10（跟原版 _hit_band 一致）
RECT Dock::hitBand() const {
    RECT b = shelf_;
    bool any = false;
    const int n = (int)items_.size();
    for (int i = 0; i < n; ++i) {
        const float sz = curW_[i] > 0.f ? curW_[i] : iconSize();
        RECT r{(LONG)lround(curX_[i]), (LONG)lround(curY_[i]), (LONG)lround(curX_[i] + sz),
               (LONG)lround(curY_[i] + sz)};
        if (!any) { b = r; any = true; }
        else {
            b.left = (std::min)(b.left, r.left);
            b.top = (std::min)(b.top, r.top);
            b.right = (std::max)(b.right, r.right);
            b.bottom = (std::max)(b.bottom, r.bottom);
        }
    }
    if (!any) return shelf_;
    RECT u = b;
    u.left = (std::min)(u.left, shelf_.left);
    u.top = (std::min)(u.top, shelf_.top);
    u.right = (std::max)(u.right, shelf_.right);
    u.bottom = (std::max)(u.bottom, shelf_.bottom);
    InflateRect(&u, 12, 10);
    return u;
}

void Dock::moveCursorTo(POINT pt) {
    if (!hwnd_) return;
    RECT rc;
    GetWindowRect(hwnd_, &rc);
    POINT local{(int)lround((pt.x - rc.left) / dpi_), (int)lround((pt.y - rc.top) / dpi_)};
    float axis = vertical_ ? (float)local.y : (float)local.x;
    RECT band = hitBand();
    bool inBand = local.x >= band.left && local.x <= band.right && local.y >= band.top &&
                  local.y <= band.bottom;
    if (inBand) {
        cursorAxis_ = axis;
        magTarget_ = 1.f;
        hover_ = hitIcon(pt);
        if (zMode() == "normal") SetWindowPos(hwnd_, HWND_TOP, 0, 0, 0, 0,
                                              SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        leaveTick_ = 0;
    } else {
        magTarget_ = 0.f;
        hover_ = -1;
    }
    inBand_ = inBand;
    wake();
}

int Dock::hitIcon(POINT pt) const {
    const int n = (int)items_.size();
    if (n == 0 || !hwnd_) return -1;
    RECT rc;
    GetWindowRect(hwnd_, &rc);
    const float lx = (float)((pt.x - rc.left) / dpi_);
    const float ly = (float)((pt.y - rc.top) / dpi_);
    const float icon = iconSize(), gap = iconGap();
    RECT band = hitBand();
    if (lx < band.left || lx > band.right || ly < band.top || ly > band.bottom) return -1;
    const float axis = vertical_ ? ly : lx;
    // 以静态基准中心取最近项：图标之间被波浪推开的缝隙同样算命中（原版同款判定）
    const int n2 = n;
    float lo = 1e9f, hi = -1e9f;
    for (int i = 0; i < n2; ++i) {
        float c = vertical_ ? animY_[i] : animX_[i];
        lo = (std::min)(lo, c);
        hi = (std::max)(hi, c);
    }
    if (axis < lo - icon * 0.5f - gap * 0.5f - 2.f ||
        axis > hi + icon * 0.5f + gap * 0.5f + 2.f)
        return -1;
    int best = 0;
    float bestD = 1e9f;
    for (int i = 0; i < n2; ++i) {
        float c = vertical_ ? animY_[i] : animX_[i];
        float d = std::abs(c - axis);
        if (d < bestD) { bestD = d; best = i; }
    }
    if (hover_ >= 0 && hover_ < n2 && hover_ != best) {
        float cur = vertical_ ? animY_[hover_] : animX_[hover_];
        if (std::abs(cur - axis) - bestD < 3.f) return hover_;
    }
    return best;
}

void Dock::wake() {
    if (!animTimer_) animTimer_ = SetTimer(hwnd_, 1, 8, nullptr);
}

void Dock::tick() {
    // 真实帧间隔（限制在 4~50ms），弹簧手感与原版 Spring 一致
    static LARGE_INTEGER freq{};
    static LARGE_INTEGER last{};
    if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    float dt = 0.016f;
    if (last.QuadPart) {
        dt = (float)((double)(now.QuadPart - last.QuadPart) / (double)freq.QuadPart);
        dt = clampf(dt, 0.004f, 0.05f);
    }
    last = now;
    if (GetTickCount64() - runPollMs_ > 2000) refreshRunning();
    // 让位动画：交换顺序后，图标从旧位置平滑滑到新位置
    bool shifting = false;
    {
        const int n = (int)items_.size();
        // 指数逼近（与帧率无关）：时间常数约 65ms，120Hz 与 60Hz 下观感一致
        const float k = 1.f - std::exp(-dt / 0.065f);
        for (int i = 0; i < n; ++i) {
            animX_[i] += (baseX_[i] - animX_[i]) * k;
            animY_[i] += (baseY_[i] - animY_[i]) * k;
            if (std::abs(animX_[i] - baseX_[i]) < 0.25f) animX_[i] = baseX_[i];
            if (std::abs(animY_[i] - baseY_[i]) < 0.25f) animY_[i] = baseY_[i];
            if (animX_[i] != baseX_[i] || animY_[i] != baseY_[i]) shifting = true;
        }
    }
    // 弹簧：轴向跟随（stiffness 900 / ratio 1.0）与放大强度（800 / 1.008），分子步积分
    {
        const int steps = (std::max)(1, (int)std::ceil(dt / 0.004f));
        const float h = dt / steps;
        if (cursorAxis_ >= 0) {
            if (smoothAxis_ < 0) { smoothAxis_ = cursorAxis_; axisVel_ = 0.f; }
            const float k = 900.f, c = 60.f;
            for (int s = 0; s < steps; ++s) {
                float a = (cursorAxis_ - smoothAxis_) * k - axisVel_ * c;
                axisVel_ += a * h;
                smoothAxis_ += axisVel_ * h;
            }
        }
        const float k2 = 800.f, c2 = 57.f;
        for (int s = 0; s < steps; ++s) {
            float a = (magTarget_ - mag_) * k2 - magVel_ * c2;
            magVel_ += a * h;
            mag_ += magVel_ * h;
        }
        mag_ = clampf(mag_, 0.f, 1.f);
    }
    bool animating = shifting || std::abs(magTarget_ - mag_) > 0.004f ||
                     std::abs(axisVel_) > 0.4f || std::abs(magVel_) > 0.02f;
    for (auto& it : items_) {
        if (it.bounceT > 0.f) {
            it.bounceT += dt;
            if (it.bounceT > 0.68f) it.bounceT = -1.f;
            animating = true;
        }
    }
    if (magTarget_ > 0.f) {
        POINT pt;
        GetCursorPos(&pt);
        RECT rc;
        GetWindowRect(hwnd_, &rc);
        POINT lp{(int)lround((pt.x - rc.left) / dpi_), (int)lround((pt.y - rc.top) / dpi_)};
        RECT band = hitBand();
        InflateRect(&band, 8, 8);
        if (lp.x < band.left || lp.x > band.right || lp.y < band.top || lp.y > band.bottom) {
            magTarget_ = 0.f;
            hover_ = -1;
            inBand_ = false;
        }
    }
    if (magTarget_ == 0.f && !animating) {
        smoothAxis_ = cursorAxis_ = -1.f;
        axisVel_ = magVel_ = 0.f;
    }
    computeWave();
    paint();
    if (!animating && magTarget_ == 0.f) {
        KillTimer(hwnd_, 1);
        animTimer_ = 0;
    }
}

// 圆角虚线框（拖入外部文件时给 Dock 背景板画原版 2px DashLine 轮廓）
static void dockDashedRounded(Gfx& g, float x, float y, float w, float h, float rad, float sw, Color c) {
    if (rad > h / 2.0f) rad = h / 2.0f;
    if (rad > w / 2.0f) rad = w / 2.0f;
    const float HP = 1.5707963f;
    std::vector<D2D1_POINT_2F> pts;
    auto arc = [&](float cx, float cy, float a0) {
        for (int i = 1; i <= 6; ++i) {
            float a = a0 + (float)i * (HP / 6.0f);
            pts.push_back({cx + std::cos(a) * rad, cy + std::sin(a) * rad});
        }
    };
    pts.push_back({x + rad, y});
    pts.push_back({x + w * 0.5f, y});
    pts.push_back({x + w - rad, y});
    arc(x + w - rad, y + rad, -HP);
    pts.push_back({x + w, y + h * 0.5f});
    pts.push_back({x + w, y + h - rad});
    arc(x + w - rad, y + h - rad, 0.0f);
    pts.push_back({x + w * 0.5f, y + h});
    pts.push_back({x + rad, y + h});
    arc(x + rad, y + h - rad, HP);
    pts.push_back({x, y + h * 0.5f});
    pts.push_back({x, y + rad});
    arc(x + rad, y + rad, 3.1415926f);
    pts.push_back({x + rad, y});
    std::vector<D2D1_POINT_2F> seg;
    float dist = 0.f;
    for (size_t i = 1; i < pts.size(); ++i) {
        D2D1_POINT_2F a = pts[i - 1], b = pts[i];
        float len = std::sqrt((b.x - a.x) * (b.x - a.x) + (b.y - a.y) * (b.y - a.y));
        if (len < 1e-4f) continue;
        float t = 0.f;
        while (t < len) {
            float rem = len - t;
            float phase = std::fmod(dist, 7.0f);
            if (phase < 4.0f) {
                float take = (std::min)(rem, 4.0f - phase);
                float t1 = t + take;
                if (seg.empty()) seg.push_back({a.x + (b.x - a.x) * t / len, a.y + (b.y - a.y) * t / len});
                seg.push_back({a.x + (b.x - a.x) * t1 / len, a.y + (b.y - a.y) * t1 / len});
                if (take >= rem - 1e-4f) {
                    if (seg.size() > 1) g.polyline(seg, sw, c);
                    seg.clear();
                }
                t = t1;
                dist += take;
            } else {
                float skip = (std::min)(rem, 7.0f - phase);
                if (seg.size() > 1) g.polyline(seg, sw, c);
                seg.clear();
                t += skip;
                dist += skip;
            }
        }
    }
    if (seg.size() > 1) g.polyline(seg, sw, c);
}

void Dock::paint() {
    if (!hwnd_ || !IsWindowVisible(hwnd_)) return;
    if (painting_) { dirty_ = true; return; }
    painting_ = true;
    dirty_ = false;

    int w = (int)lround(w_), h = (int)lround(h_);
    dpi_ = (float)GetDpiForWindow(hwnd_) / 96.f;
    if (dpi_ <= 0) dpi_ = 1.f;
    w = (int)(w * dpi_ + 0.5f);
    h = (int)(h * dpi_ + 0.5f);
    if (!gfx_.beginFrame(w, h, dpi_)) { painting_ = false; return; }


    // 背景
    std::string style = bgStyle();
    float op = bgOpacity();
    float rad = cornerRadius();
    bool dark = darkTheme();
    float sx = shelf_.left, sy = shelf_.top;
    float sw = (float)(shelf_.right - shelf_.left), sh = (float)(shelf_.bottom - shelf_.top);
    if (style == "pill") rad = (std::min)(sw, sh) / 2.f;
    float borderA = showBorder() ? (dark ? 65.f : 190.f) * op / 255.f : 0.f;
    if (style != "none" && op > 0.004f && sw > 2 && sh > 2) {
        if (style == "shelf" && edge() == "bottom") {
            float tilt = (std::min)(14.f, sw * 0.04f);
            std::vector<D2D1_POINT_2F> poly = {
                {sx + tilt, sy}, {sx + sw - tilt, sy}, {sx + sw, sy + sh - 2}, {sx, sy + sh - 2}};
            gfx_.fillPolygon(poly, dark ? rgba(0x30384C, 0.78f * op) : rgba(0xFFFFFF, 0.78f * op));
            if (borderA > 0)
                gfx_.strokePath(poly, 1.f, white(borderA), true);
        } else if (style == "solid") {
            Color bg = dark ? rgba(0x181C26, 0.94f * op) : rgba(0xF8FAFE, 0.95f * op);
            gfx_.fillRounded(sx, sy, sw, sh, rad, bg);
            if (borderA > 0)
                gfx_.strokeRounded(sx, sy, sw, sh, rad, 1.f, white(borderA));
        } else {
            Color top = dark ? rgba(0x222838, 0.725f * op) : rgba(0xFFFFFF, 0.765f * op);
            Color mid = dark ? rgba(0x161A26, 0.824f * op) : rgba(0xF2F6FC, 0.843f * op);
            Color bot = dark ? rgba(0x0E111A, 0.882f * op) : rgba(0xE0E8F5, 0.894f * op);
            if (sh > 4) {
                // 原版为 top → 40% mid → bottom 的三段连续渐变
                gfx_.fillRoundedGrad3(sx, sy, sw, sh, rad, top, 0.4f, mid, bot);
            } else {
                gfx_.fillRoundedGrad(sx, sy, sw, sh, rad, mid, bot);
            }
            if (borderA > 0) {
                gfx_.strokeRounded(sx, sy, sw, sh, rad, 1.f, white(borderA));
                // 顶部高光
                float inset = (std::max)(8.f, rad * 0.7f);
                gfx_.fillRounded(sx + inset, sy + 1.f, (std::max)(0.f, sw - inset * 2), 1.f, 0.5f,
                                 white((dark ? 52.f : 120.f) * op / 255.f));
            }
        }
    }

    // 拖入外部文件：虚线提示框 + 插入目标线（对齐 dock.py paintEvent）
    if (dropActive_ && sw > 2 && sh > 2) {
        Color oc = theme().on_color(1.f);
        if (items_.empty()) {
            dockDashedRounded(gfx_, sx, sy, sw, sh, 12.f, 2.f, oc);
        } else {
            gfx_.fillRounded(sx - 4.f, sy - 4.f, sw + 8.f, sh + 8.f, 14.f, theme().on_color(36.f / 255.f));
            dockDashedRounded(gfx_, sx - 4.f, sy - 4.f, sw + 8.f, sh + 8.f, 14.f, 2.f, oc);
            int refIdx = -1;
            bool forward = false;
            float best = 0.f;
            for (int i = 0; i < (int)items_.size(); ++i) {
                if (items_[i].launchIdx < 0 || items_[i].launchIdx < dropSlot_) continue;
                float sz = curW_[i] > 0.f ? curW_[i] : iconSize();
                float center = vertical_ ? (curY_[i] + sz / 2.f) : (curX_[i] + sz / 2.f);
                if (refIdx < 0 || center < best) {
                    refIdx = i;
                    best = center;
                    forward = true;
                }
            }
            if (refIdx < 0) {
                for (int i = 0; i < (int)items_.size(); ++i) {
                    if (items_[i].launchIdx < 0) continue;
                    float sz = curW_[i] > 0.f ? curW_[i] : iconSize();
                    float center = vertical_ ? (curY_[i] + sz / 2.f) : (curX_[i] + sz / 2.f);
                    if (refIdx < 0 || center > best) {
                        refIdx = i;
                        best = center;
                    }
                }
                forward = false;
            }
            if (refIdx >= 0 && dropSlot_ >= 0) {
                Color col = theme().sem("info");
                float sz = curW_[refIdx] > 0.f ? curW_[refIdx] : iconSize();
                if (vertical_) {
                    float y = forward ? (curY_[refIdx] - 3.f) : (curY_[refIdx] + sz + 3.f);
                    float x0 = sx + 6.f, x1 = sx + sw - 6.f;
                    gfx_.polyline({{x0, y}, {x1, y}}, 3.f, col);
                    gfx_.fillCircle(x0, y, 3.5f, col);
                    gfx_.fillCircle(x1, y, 3.5f, col);
                } else {
                    float x = forward ? (curX_[refIdx] - 3.f) : (curX_[refIdx] + sz + 3.f);
                    float y0 = sy + 4.f, y1 = sy + sh - 6.f;
                    gfx_.polyline({{x, y0}, {x, y1}}, 3.f, col);
                    gfx_.fillCircle(x, y0, 3.5f, col);
                    gfx_.fillCircle(x, y1, 3.5f, col);
                }
            }
        }
    }

    // 图标（按缩放从小到大叠放）
    int order[64];
    for (int i = 0; i < (int)items_.size(); ++i) order[i] = i;
    for (int i = 1; i < (int)items_.size(); ++i)
        for (int j = i; j > 0 && scales_[order[j]] < scales_[order[j - 1]]; --j)
            std::swap(order[j], order[j - 1]);

    const float reflH = iconSize() * REFLECT;
    // 透明底也要有一条几乎不可见的命中层（alpha=1/255），否则图标间隙和图标上方
    // 的透明像素会让分层窗口收不到鼠标，波浪放大和名称气泡就会断。
    if (style == "none") {
        float l = 1e9f, t = 1e9f, r2 = -1e9f, b2 = -1e9f;
        for (int i = 0; i < (int)items_.size(); ++i) {
            const float sz2 = curW_[i] > 0.f ? curW_[i] : iconSize();
            l = (std::min)(l, curX_[i]);
            t = (std::min)(t, curY_[i]);
            r2 = (std::max)(r2, curX_[i] + sz2);
            b2 = (std::max)(b2, curY_[i] + sz2);
        }
        if (r2 > l)
            gfx_.fillRounded(l - 8.f, t - 10.f, (r2 - l) + 16.f, (b2 - t) + 20.f, 14.f,
                             rgba(0x000000, 1.f / 255.f));
    }
    for (int k = 0; k < (int)items_.size(); ++k) {
        int i = order[k];
        DockItem& it = items_[i];
        if (!it.bmp && it.ico) it.bmp = gfx_.iconBitmap(it.ico, 128);
        float sz = curW_[i];
        float x = curX_[i], y = curY_[i];
        float jump = 0.f;
        if (it.bounceT > 0.f) {
            float el = it.bounceT;
            jump = std::abs(std::sin(el / 0.68f * 3.14159f * 2.f)) * std::exp(-el * 2.4f) *
                   (iconSize() * 0.48f);
        }
        if (vertical_)
            x += jump;
        else
            y -= jump;
        // 拖出 Dock 待松手移除时，原位置图标压暗（跟原版一致）
        const float dim = (dragging_ && i == dragIdx_ && dragOut_) ? 0.25f : 1.f;
        if (it.sysKey == "start") {
            // 原版定制 Win11 蓝色四格徽标：四周留 14%，2×2 圆角方块按深浅蓝排列
            float margin = sz * 0.14f;
            float inner = sz - margin * 2.f;
            float gap = (std::max)(1.6f, inner * 0.065f);
            float cw = (inner - gap) / 2.f;
            float rad = (std::max)(1.5f, cw * 0.14f);
            float ox = x + margin, oy = y + margin;
            const unsigned cols[4] = {0x4CC2FF, 0x38BDF8, 0x0284C7, 0x0369A1};
            for (int row = 0; row < 2; ++row)
                for (int col = 0; col < 2; ++col)
                    gfx_.fillRounded(ox + col * (cw + gap), oy + row * (cw + gap), cw, cw, rad,
                                     rgba(cols[row * 2 + col], dim));
            continue;
        }
        if (!it.bmp) {
            // 没有可用图标时画占位块 + 首字，保证这一格能点中、能拖动
            const bool dk = darkTheme();
            Color bg = dk ? rgba(0xFFFFFF, 0.14f * dim) : rgba(0x111827, 0.12f * dim);
            gfx_.fillRounded(x, y, sz, sz, sz * 0.24f, bg);
            if (!it.name.empty())
                gfx_.text(it.name.substr(0, 1), x, y, sz, sz, sz * 0.44f, 700,
                          dk ? rgba(0xF8FAFC, 0.86f * dim) : rgba(0x1F2937, 0.78f * dim), 1, 1);
            continue;
        }
        if (showReflection() && edge() == "bottom") {
            // 原版倒影：上下镜像后只露出图标底部一小段，并向下逐渐淡出
            float rh = (std::max)(4.f, reflH * (0.85f + 0.15f * scales_[i]));
            float ry = y + sz + 2.f;
            const float bands[3] = {0.34f, 0.19f, 0.06f};
            for (int bk = 0; bk < 3; ++bk) {
                float bh = rh / 3.f;
                gfx_.pushClip(x, ry + bh * bk, sz, bh + 0.5f);
                D2D1_MATRIX_3X2_F m = D2D1::Matrix3x2F::Scale(1.f, -1.f) *
                                     D2D1::Matrix3x2F::Translation(x, ry + sz);
                gfx_.xform(m);
                gfx_.drawBitmap(it.bmp, 0, 0, sz, sz, bands[bk] * dim);
                gfx_.xformReset();
                gfx_.popClip();
            }
        }
        gfx_.drawBitmap(it.bmp, x, y, sz, sz, dim);

        // 运行指示点：进程同名在跑
        if (showDot() && !it.exe.empty() && isRunning(it.exe)) {
            float cx, cy;
            std::string ed = edge();
            if (ed == "bottom") { cx = x + sz / 2.f; cy = shelf_.bottom - 5.f; }
            else if (ed == "left") { cx = shelf_.left + 5.f; cy = y + sz / 2.f; }
            else if (ed == "right") { cx = shelf_.right - 5.f; cy = y + sz / 2.f; }
            else { cx = x + sz / 2.f; cy = shelf_.top + 5.f; }
            gfx_.fillCircle(cx, cy, 3.5f, rgba(0x000000, (dark ? 0.2745f : 0.431f) * dim));
            gfx_.fillCircle(cx, cy, 2.3f, white(dim));
        }
    }

    // 悬停名称气泡
    if (showLabel() && hover_ >= 0 && hover_ < (int)items_.size() && mag_ > 0.25f) {
        DockItem& it = items_[hover_];
        float tw = gfx_.textWidth(it.name, 12.f, 600) + 20.f;
        const float th = 24.f;
        float bx, by;
        float ix = curX_[hover_], iy = curY_[hover_], is = curW_[hover_];
        std::string e = edge();
        if (e == "bottom") {
            bx = (std::max)(4.f, (std::min)(w_ - tw - 4.f, ix + is / 2.f - tw / 2.f));
            by = (std::max)(2.f, iy - th - 8.f);
        } else if (e == "left") {
            bx = (std::min)(w_ - tw - 4.f, ix + is + 10.f);
            by = (std::max)(4.f, (std::min)(h_ - th - 4.f, iy + is / 2.f - th / 2.f));
        } else {
            bx = (std::max)(4.f, ix - tw - 10.f);
            by = (std::max)(4.f, (std::min)(h_ - th - 4.f, iy + is / 2.f - th / 2.f));
        }
        float al = (std::min)(1.f, mag_);
        gfx_.fillRounded(bx, by, tw, th, th / 2.f, rgba(0x121620, 0.86f * al));
        gfx_.strokeRounded(bx, by, tw, th, th / 2.f, 1.f, white(0.22f * al));
        gfx_.text(it.name, bx, by, tw, th, 12.f, 600, rgba(0xF8FAFC, 0.96f * al), 1, 1);
    }

    if (GetEnvironmentVariableW(L"WISLAND_DOCKDBG", nullptr, 0)) {
        std::wstring msg = L"paint shelf=" + std::to_wstring(shelf_.left) + L"," +
                           std::to_wstring(shelf_.top) + L"," + std::to_wstring(shelf_.right) +
                           L"," + std::to_wstring(shelf_.bottom) + L" style=" +
                           std::to_wstring(style.size()) + L" w=" + std::to_wstring((int)w_) +
                           L" h=" + std::to_wstring((int)h_) + L" hover=" + std::to_wstring(hover_) +
                           L" mag=" + std::to_wstring((int)(mag_ * 100)) + L" n=" +
                           std::to_wstring((int)items_.size()) + L" lab=" +
                           std::to_wstring(showLabel() ? 1 : 0);
        FILE* f = nullptr;
        if (fopen_s(&f, "D:\\wisland-cpp\\shots\\dock_dbg.txt", "a") == 0 && f) {
            fwrite(msg.c_str(), 2, msg.size(), f);
            fwrite(L"\n", 2, 1, f);
            fclose(f);
        }
    }
    HRESULT hrDraw = gfx_.rt ? gfx_.rt->EndDraw() : E_FAIL;
    if (GetEnvironmentVariableW(L"WISLAND_DOCKDBG", nullptr, 0)) {
        std::wstring msg = L"enddraw=" + std::to_wstring((long)hrDraw);
        FILE* f = nullptr;
        if (fopen_s(&f, "D:\\wisland-cpp\\shots\\dock_dbg.txt", "a") == 0 && f) {
            fwrite(msg.c_str(), 2, msg.size(), f);
            fwrite(L"\n", 2, 1, f);
            fclose(f);
        }
    }
    std::vector<uint8_t> px;
    int stride = 0;
    if (gfx_.readPixels(px, stride)) {
        if (GetEnvironmentVariableW(L"WISLAND_DOCKDBG", nullptr, 0)) {
            long sum = 0;
            for (size_t i = 3; i < px.size(); i += 4) sum += px[i];
            std::wstring msg = L"px=" + std::to_wstring(px.size()) + L" stride=" + std::to_wstring(stride)
                               + L" alphaSum=" + std::to_wstring(sum);
            FILE* f = nullptr;
            if (fopen_s(&f, "D:\\wisland-cpp\\shots\\dock_dbg.txt", "a") == 0 && f) {
                fwrite(msg.c_str(), 2, msg.size(), f);
                fwrite(L"\n", 2, 1, f);
                fclose(f);
            }
        }
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bi.bmiHeader.biWidth = w;
        bi.bmiHeader.biHeight = -h;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        HDC sdc = GetDC(nullptr);
        HDC mdc = CreateCompatibleDC(sdc);
        void* bits = nullptr;
        HBITMAP hbm = CreateDIBSection(sdc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        ReleaseDC(nullptr, sdc);
        if (hbm && bits) {
            memcpy(bits, px.data(), (size_t)stride * h);
            HGDIOBJ old = SelectObject(mdc, hbm);
            RECT rc;
            GetWindowRect(hwnd_, &rc);
            POINT dst{rc.left, rc.top};
            SIZE sz{w, h};
            POINT src{0, 0};
            if (GetEnvironmentVariableW(L"WISLAND_DOCKDBG", nullptr, 0)) {
                // 导出渲染结果 BGRA 原始数据，便于核对
                FILE* f = nullptr;
                if (fopen_s(&f, "D:\\wisland-cpp\\shots\\dock_px.raw", "wb") == 0 && f) {
                    fwrite(px.data(), 1, (size_t)stride * h, f);
                    fclose(f);
                }
            }
            BLENDFUNCTION blend{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
            BOOL ok = UpdateLayeredWindow(hwnd_, nullptr, &dst, &sz, mdc, &src, 0, &blend,
                                         ULW_ALPHA);
            if (GetEnvironmentVariableW(L"WISLAND_DOCKDBG", nullptr, 0)) {
                std::wstring msg = L"ulw=" + std::to_wstring(ok) + L" err=" +
                                   std::to_wstring(GetLastError()) + L" size=" +
                                   std::to_wstring(w) + L"x" + std::to_wstring(h);
                FILE* f = nullptr;
                if (fopen_s(&f, "D:\\wisland-cpp\\shots\\dock_dbg.txt", "a") == 0 && f) {
                    fwrite(msg.c_str(), 2, msg.size(), f);
                    fwrite(L"\n", 2, 1, f);
                    fclose(f);
                }
            }
            SelectObject(mdc, old);
            DeleteObject(hbm);
        }
        if (mdc) DeleteDC(mdc);
    }
    painting_ = false;
}

void Dock::launch(int idx) {
    if (idx < 0 || idx >= (int)items_.size()) return;
    DockItem& it = items_[idx];
    it.bounceT = 0.0001f;
    wake();
    if (it.sysKey == "start") {
        keybd_event(VK_LWIN, 0, 0, 0);
        keybd_event(VK_LWIN, 0, KEYEVENTF_KEYUP, 0);
        return;
    }
    std::wstring target = it.path;
    if (target.empty()) return;
    if (it.folder && target.rfind(L"::", 0) == 0)
        ShellExecuteW(nullptr, L"open", L"explorer.exe", target.c_str(), nullptr, SW_SHOWNORMAL);
    else if (it.folder)
        ShellExecuteW(nullptr, L"open", target.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    else
        ShellExecuteW(nullptr, L"open", target.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

// 把当前 items_ 里 launcher 项的新顺序写回 config，并重新编号
void Dock::commitOrder() {
    if (!cfg_) return;
    js::Value* ln = cfg_->root.path("launcher");
    if (!ln || ln->type != js::Value::Type::Arr) return;
    std::vector<js::Value> old = ln->arr;
    std::vector<js::Value> nw;
    std::vector<char> used(old.size(), 0);
    int next = 0;
    for (auto& it : items_) {
        if (it.launchIdx >= 0 && it.launchIdx < (int)old.size() && !used[it.launchIdx]) {
            nw.push_back(old[it.launchIdx]);
            used[it.launchIdx] = 1;
            it.launchIdx = next++;
        }
    }
    for (size_t i = 0; i < old.size(); ++i)
        if (!used[i]) nw.push_back(old[i]);
    if (nw.size() != old.size()) return;
    ln->arr = nw;
    cfg_->save();
}

void Dock::removeItem(int idx) {
    if (!cfg_ || idx < 0 || idx >= (int)items_.size()) return;
    DockItem& it = items_[idx];
    if (!it.sysKey.empty()) {
        cfg_->root.set("dock.items." + it.sysKey, js::Value::boolean(false));
        cfg_->save();
        reload();
        return;
    }
    js::Value* ln = cfg_->root.path("launcher");
    if (ln && ln->type == js::Value::Type::Arr && it.launchIdx >= 0 &&
        it.launchIdx < (int)ln->arr.size()) {
        ln->arr.erase(ln->arr.begin() + it.launchIdx);
        cfg_->save();
        reload();
    }
}

namespace {
std::wstring dockLower(std::wstring s) {
    for (auto& c : s) c = (wchar_t)towlower(c);
    return s;
}

std::wstring dockBaseName(const std::wstring& path) {
    size_t s = path.find_last_of(L"\\/");
    return s == std::wstring::npos ? path : path.substr(s + 1);
}

std::wstring dockPathKey(const std::wstring& path) {
    wchar_t full[MAX_PATH * 4];
    DWORD n = GetFullPathNameW(path.c_str(), MAX_PATH * 4, full, nullptr);
    std::wstring s = (n > 0 && n < MAX_PATH * 4) ? std::wstring(full, n) : path;
    for (auto& c : s) {
        if (c == L'/') c = L'\\';
        c = (wchar_t)towlower(c);
    }
    while (s.size() > 1 && s.back() == L'\\') s.pop_back();
    return s;
}

bool dockDropExtOk(const std::wstring& path) {
    std::wstring base = dockLower(dockBaseName(path));
    size_t dot = base.find_last_of(L'.');
    if (dot == std::wstring::npos) return false;
    std::wstring ext = base.substr(dot);
    return ext == L".exe" || ext == L".lnk" || ext == L".url" || ext == L".bat" || ext == L".cmd";
}

void dockValidateDrop(const std::vector<std::wstring>& paths, std::vector<std::wstring>& accepted,
                      std::vector<std::wstring>& reasons) {
    accepted.clear();
    reasons.clear();
    for (const auto& p : paths) {
        std::wstring base = dockBaseName(p);
        if (base.empty()) base = p;
        DWORD attr = p.empty() ? INVALID_FILE_ATTRIBUTES : GetFileAttributesW(p.c_str());
        if (attr == INVALID_FILE_ATTRIBUTES) {
            reasons.push_back(base + L"：路径不存在");
            continue;
        }
        if ((attr & FILE_ATTRIBUTE_DIRECTORY) || dockDropExtOk(p)) {
            accepted.push_back(p);
        } else {
            reasons.push_back(base + L"：不支持的文件类型（仅支持应用、快捷方式、脚本和文件夹）");
        }
    }
}

bool dockExtractPaths(IDataObject* data, std::vector<std::wstring>& out) {
    out.clear();
    if (!data) return false;
    FORMATETC fe{};
    fe.cfFormat = CF_HDROP;
    fe.ptd = nullptr;
    fe.dwAspect = DVASPECT_CONTENT;
    fe.lindex = -1;
    fe.tymed = TYMED_HGLOBAL;
    STGMEDIUM stg{};
    if (FAILED(data->GetData(&fe, &stg))) return false;
    HDROP hd = (HDROP)stg.hGlobal;
    UINT cnt = hd ? DragQueryFileW(hd, 0xFFFFFFFF, nullptr, 0) : 0;
    for (UINT i = 0; i < cnt; ++i) {
        UINT len = DragQueryFileW(hd, i, nullptr, 0);
        if (!len) continue;
        std::wstring p(len + 1, L'\0');
        DragQueryFileW(hd, i, p.data(), len + 1);
        p.resize(len);
        out.push_back(p);
    }
    ReleaseStgMedium(&stg);
    return true;
}
}  // namespace

void Dock::showTip(const std::wstring& text) {
    if (text.empty()) return;
    POINT pt;
    GetCursorPos(&pt);
    // Qt QToolTip.showText 默认 msec=-1：按文本长度自动定时（10s + 40ms/字符）
    int ms = 10000 + (int)text.size() * 40;
    tip_.showText(text, pt.x, pt.y, ms);
}

int Dock::computeDropSlot(float axis) const {
    for (size_t i = 0; i < items_.size(); ++i) {
        if (items_[i].launchIdx < 0) continue;
        float sz = curW_[i] > 0.f ? curW_[i] : iconSize();
        float center = vertical_ ? (curY_[i] + sz / 2.f) : (curX_[i] + sz / 2.f);
        if (axis < center) return items_[i].launchIdx;
    }
    if (cfg_) {
        const js::Value* lp = cfg_->root.path("launcher");
        if (lp && lp->type == js::Value::Type::Arr) return (int)lp->arr.size();
    }
    return 0;
}

float Dock::dropAxisFromScreen(POINTL pt) const {
    POINT p{pt.x, pt.y};
    if (hwnd_) ScreenToClient(hwnd_, &p);
    float scale = dpi_ > 0.f ? dpi_ : 1.f;
    return vertical_ ? p.y / scale : p.x / scale;
}

void Dock::dropEnter(const std::vector<std::wstring>& paths, float axis) {
    std::vector<std::wstring> accepted, reasons;
    dockValidateDrop(paths, accepted, reasons);
    if (accepted.empty()) {
        dropActive_ = false;
        dropSlot_ = -1;
        if (!paths.empty()) showTip(reasons.empty() ? L"无法识别拖入的文件" : reasons[0]);
        dirty_ = true;
        wake();
        return;
    }
    dropActive_ = true;
    dropSlot_ = computeDropSlot(axis);
    if (!reasons.empty()) showTip(L"已忽略 " + std::to_wstring(reasons.size()) + L" 个不支持的项目");
    dirty_ = true;
    wake();
}

void Dock::dropHover(float axis) {
    if (!dropActive_) return;
    int slot = computeDropSlot(axis);
    if (slot != dropSlot_) {
        dropSlot_ = slot;
        dirty_ = true;
    }
    wake();
}

void Dock::dropLeave() {
    if (dropActive_ || dropSlot_ >= 0) {
        dropActive_ = false;
        dropSlot_ = -1;
        dirty_ = true;
        wake();
    }
}

void Dock::dropCommit(const std::vector<std::wstring>& paths, float axis) {
    dropActive_ = false;
    dropSlot_ = -1;
    dropPaths(paths, axis);
    dirty_ = true;
    wake();
}

void Dock::dropPaths(const std::vector<std::wstring>& paths, float axis) {
    if (!cfg_) return;
    // 对齐原版 dock.py _validate_drop_paths / dropEvent：目录与应用、快捷方式、脚本、批处理可添加，其余给出原因
    std::vector<std::wstring> accepted, reasons;
    dockValidateDrop(paths, accepted, reasons);
    if (accepted.empty()) {
        showTip(reasons.empty() ? L"没有可添加的项目" : reasons[0]);
        return;
    }
    js::Value arr;
    const js::Value* lp = cfg_->root.path("launcher");
    if (lp && lp->type == js::Value::Type::Arr) arr = *lp;
    else arr.type = js::Value::Type::Arr;

    std::vector<std::wstring> existing;
    for (const auto& o : arr.arr) existing.push_back(dockPathKey(utf8toW(o.strOr("path", ""))));

    int dup = 0;
    std::vector<js::Value> fresh;
    for (const auto& p : accepted) {
        std::wstring key = dockPathKey(p);
        bool isDup = false;
        for (const auto& e : existing)
            if (e == key) { isDup = true; break; }
        if (isDup) {
            dup++;
            continue;
        }
        existing.push_back(key);
        DWORD attr = GetFileAttributesW(p.c_str());
        bool folder = (attr & FILE_ATTRIBUTE_DIRECTORY) != 0;
        std::wstring nm = dockBaseName(p);
        if (!folder) {
            size_t dot = nm.find_last_of(L'.');
            if (dot != std::wstring::npos && dot > 0) nm = nm.substr(0, dot);
        }
        if (nm.empty()) nm = L"新项目";
        js::Value o;
        o.type = js::Value::Type::Obj;
        o.set("name", js::Value::string(wcharToUtf8(nm)));
        o.set("path", js::Value::string(wcharToUtf8(p)));
        if (folder) o.set("folder", js::Value::boolean(true));
        fresh.push_back(o);
    }

    if (!fresh.empty()) {
        // 原版 _compute_drop_slot：落在哪个 launcher 图标之前，就插入对应 launcher 序号
        int slot = computeDropSlot(axis);
        if (slot < 0 || slot > (int)arr.arr.size()) slot = (int)arr.arr.size();
        arr.arr.insert(arr.arr.begin() + slot, fresh.begin(), fresh.end());
        cfg_->root.set("launcher", arr);
        if (!cfg_->root.boolOr("dock.show_apps", true)) {
            cfg_->root.set("dock.show_apps", js::Value::boolean(true));
        }
        cfg_->save();
        reload();
        std::wstring msg = L"已添加 " + std::to_wstring(fresh.size()) + L" 个项目";
        std::vector<std::wstring> extra;
        if (dup > 0) extra.push_back(std::to_wstring(dup) + L" 个已在 Dock 中");
        if (!reasons.empty()) extra.push_back(std::to_wstring(reasons.size()) + L" 个失败");
        for (size_t i = 0; i < extra.size(); ++i) msg += (i == 0 ? L"；" : L"，") + extra[i];
        showTip(msg);
        return;
    }
    if (dup > 0 && reasons.empty()) {
        showTip(L"这个项目已经在 Dock 中了");
    } else if (!reasons.empty()) {
        showTip(reasons.size() == 1
                    ? reasons[0]
                    : std::to_wstring(reasons.size()) + L" 个项目无法添加：" + reasons[0]);
    } else {
        showTip(L"没有可添加的项目");
    }
}

// ---------- OLE 拖放目标：对齐原版 dragEnter/Move/Leave 的虚线框、插入指示线 ----------
HRESULT STDMETHODCALLTYPE DockDropTarget::QueryInterface(REFIID riid, void** ppv) {
    if (!ppv) return E_POINTER;
    if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IDropTarget)) {
        *ppv = static_cast<IDropTarget*>(this);
        AddRef();
        return S_OK;
    }
    *ppv = nullptr;
    return E_NOINTERFACE;
}

static void dockKeepEffect(DWORD* eff) {
    if (!eff) return;
    if (*eff == DROPEFFECT_NONE) *eff = DROPEFFECT_COPY;
}

HRESULT STDMETHODCALLTYPE DockDropTarget::DragEnter(IDataObject* data, DWORD, POINTL pt, DWORD* effect) {
    std::vector<std::wstring> paths;
    dockExtractPaths(data, paths);
    std::vector<std::wstring> accepted, reasons;
    dockValidateDrop(paths, accepted, reasons);
    ok_ = !accepted.empty();
    if (!dock_ || !ok_) {
        if (dock_) dock_->dropLeave();
        if (effect) *effect = DROPEFFECT_NONE;
        return S_OK;
    }
    dock_->dropEnter(paths, dock_->dropAxisFromScreen(pt));
    dockKeepEffect(effect);
    return S_OK;
}

HRESULT STDMETHODCALLTYPE DockDropTarget::DragOver(DWORD, POINTL pt, DWORD* effect) {
    if (!dock_ || !ok_) {
        if (effect) *effect = DROPEFFECT_NONE;
        return S_OK;
    }
    dock_->dropHover(dock_->dropAxisFromScreen(pt));
    dockKeepEffect(effect);
    return S_OK;
}

HRESULT STDMETHODCALLTYPE DockDropTarget::DragLeave() {
    ok_ = false;
    if (dock_) dock_->dropLeave();
    return S_OK;
}

HRESULT STDMETHODCALLTYPE DockDropTarget::Drop(IDataObject* data, DWORD, POINTL pt, DWORD* effect) {
    std::vector<std::wstring> paths;
    dockExtractPaths(data, paths);
    std::vector<std::wstring> accepted, reasons;
    dockValidateDrop(paths, accepted, reasons);
    ok_ = false;
    if (dock_) dock_->dropCommit(paths, dock_->dropAxisFromScreen(pt));
    if (accepted.empty()) {
        if (effect) *effect = DROPEFFECT_NONE;
    } else {
        dockKeepEffect(effect);
    }
    return S_OK;
}

void Dock::showMenu(POINT screenPt) {
    if (!hwnd_) return;
    int idx = hover_;
    if (idx < 0 || idx >= (int)items_.size()) {
        POINT p;
        GetCursorPos(&p);
        idx = hitIcon(p);
    }
    std::vector<StyledMenuItem> menu;
    auto add = [&](std::wstring text, std::function<void()> act, bool disabled = false) {
        StyledMenuItem it;
        it.text = std::move(text);
        it.action = std::move(act);
        it.disabled = disabled;
        menu.push_back(std::move(it));
    };
    auto sep = [&]() {
        StyledMenuItem it;
        it.separator = true;
        menu.push_back(std::move(it));
    };
    if (idx >= 0 && idx < (int)items_.size()) {
        DockItem& it = items_[idx];
        add(L"打开 " + it.name, [this, idx]() { launch(idx); });
        if (it.sysKey == "recycle") {
            SHQUERYRBINFO rb{};
            rb.cbSize = sizeof(rb);
            ULONGLONG rsize = 0, rcnt = 0;
            if (SUCCEEDED(SHQueryRecycleBinW(nullptr, &rb))) {
                rsize = rb.i64Size > 0 ? (ULONGLONG)rb.i64Size : 0;
                rcnt = rb.i64NumItems > 0 ? (ULONGLONG)rb.i64NumItems : 0;
            }
            if (rcnt > 0) {
                add(L"清空回收站（" + std::to_wstring(rcnt) + L" 项 · " + fmtBytes(rsize) + L"）",
                    [this]() { emptyRecycle(); });
            } else {
                add(L"清空回收站（回收站已是空的）", nullptr, true);
            }
        }
        if (it.launchIdx >= 0) {
            const int li = it.launchIdx;
            if (!it.folder) {
                add(L"以管理员身份打开", [this, idx]() {
                    if (idx >= 0 && idx < (int)items_.size() && !items_[idx].path.empty())
                        ShellExecuteW(nullptr, L"runas", items_[idx].path.c_str(), nullptr, nullptr,
                                      SW_SHOWNORMAL);
                });
            }
            add(L"编辑图标与路径…", [this, li]() {
                hover_ = -1;
                magTarget_ = 0.f;
                edit_.open(hwnd_, cfg_, li, [this] { reload(); });
            });
            add(L"从 Dock / 快速启动移除", [this, idx]() {
                hover_ = -1;
                removeItem(idx);
            });
        } else if (!it.sysKey.empty()) {
            add(L"在 Dock 中隐藏此图标", [this, idx]() {
                hover_ = -1;
                removeItem(idx);
            });
        }
        sep();
    }
    {
        std::string cur = zMode();
        std::wstring curLabel = cur == "top" ? L"置顶" : (cur == "bottom" ? L"桌面底层" : L"普通");
        StyledMenuItem zm;
        zm.text = L"窗口层级（" + curLabel + L"）…";
        auto addZ = [&](const char* key, const wchar_t* label) {
            StyledMenuItem zi;
            zi.text = (cur == key ? L"✓  " : L"    ") + std::wstring(label);
            std::string k = key;
            zi.action = [this, k]() {
                cfg_->root.set("dock.z_mode", js::Value::string(k));
                cfg_->root.set("dock.always_on_top", js::Value::boolean(k == "top"));
                cfg_->save();
                applyWindowMode();
            };
            zm.submenu.push_back(std::move(zi));
        };
        addZ("normal", L"普通窗口（不总在最前）");
        addZ("bottom", L"贴近桌面底层");
        addZ("top", L"始终置顶");
        menu.push_back(std::move(zm));
    }
    {
        bool ah = autoHide();
        add((ah ? L"✓  " : L"    ") + std::wstring(L"靠近边缘自动隐藏"), [this, ah]() {
            cfg_->root.set("dock.auto_hide", js::Value::boolean(!ah));
            cfg_->save();
            autoHidden_ = false;
            ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
        });
    }
    add(L"Dock 栏外观与设置…", [this]() { if (onSettings_) onSettings_(); });
    add(L"管理快速启动应用…", [this]() { if (onOpenLaunch_) onOpenLaunch_(); });
    sep();
    add(L"关闭 Dock 栏", [this]() {
        cfg_->root.set("dock.enabled", js::Value::boolean(false));
        cfg_->save();
        ShowWindow(hwnd_, SW_HIDE);
    });
    SetForegroundWindow(hwnd_);
    styledMenu().open(hwnd_, std::move(menu), screenPt.x, screenPt.y);
}

void Dock::emptyRecycle() {
    SHQUERYRBINFO rb{};
    rb.cbSize = sizeof(rb);
    ULONGLONG rsize = 0, rcnt = 0;
    if (SUCCEEDED(SHQueryRecycleBinW(nullptr, &rb))) {
        rsize = rb.i64Size > 0 ? (ULONGLONG)rb.i64Size : 0;
        rcnt = rb.i64NumItems > 0 ? (ULONGLONG)rb.i64NumItems : 0;
    }
    if (rcnt == 0) {
        showTip(L"回收站已经是空的");
        return;
    }
    // 对齐原版 dock.py _confirm_empty_recycle：标题「清空回收站」、警告图标、主文 + 说明、按钮「清空回收站 / 取消」，默认与 ESC 均为取消
    std::wstring info = L"共 " + std::to_wstring(rcnt) + L" 个项目（" + fmtBytes(rsize) + L"），清空后无法恢复。";
    const TASKDIALOG_BUTTON buttons[] = {
        {IDYES, L"清空回收站"},
        {IDNO, L"取消"},
    };
    TASKDIALOGCONFIG tc{};
    tc.cbSize = sizeof(tc);
    tc.hwndParent = hwnd_;
    tc.hInstance = GetModuleHandleW(nullptr);
    tc.dwFlags = TDF_ALLOW_DIALOG_CANCELLATION | TDF_POSITION_RELATIVE_TO_WINDOW;
    tc.dwCommonButtons = 0;
    tc.pszWindowTitle = L"清空回收站";
    tc.pszMainIcon = TD_WARNING_ICON;
    tc.pszMainInstruction = L"要永久删除回收站中的所有项目吗？";
    tc.pszContent = info.c_str();
    tc.cButtons = ARRAYSIZE(buttons);
    tc.pButtons = buttons;
    tc.nDefaultButton = IDNO;
    int clicked = IDNO;
    if (FAILED(TaskDialogIndirect(&tc, &clicked, nullptr, nullptr)) || clicked != IDYES) return;
    HRESULT emptyHr = SHEmptyRecycleBinW(nullptr, nullptr,
                                         SHERB_NOCONFIRMATION | SHERB_NOPROGRESSUI | SHERB_NOSOUND);
    dirty_ = true;
    paint();
    showTip(SUCCEEDED(emptyHr) ? L"回收站已清空" : L"清空回收站失败，请稍后重试");
}

void Dock::setIslandExpanded(bool on) {
    // 对齐 dock.py set_island_expanded：灵动岛展开期间暂停自动隐藏，收起后恢复轮询
    islandExpanded_ = on;
    leaveTick_ = 0;
    if (!on && hwnd_ && enabled() && autoHide()) pollAutoHide();
}

void Dock::setFullscreenHidden(bool hidden) {
    if (hidden == fsHidden_) return;
    fsHidden_ = hidden;
    if (!hwnd_) return;
    if (hidden) {
        leaveTick_ = 0;
        magTarget_ = 0.f;
        hover_ = -1;
        ShowWindow(hwnd_, SW_HIDE);
    } else if (enabled() && !autoHidden_) {
        ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
        applyWindowMode();
        dirty_ = true;
        wake();
    }
}

void Dock::pollFullscreen() {
    if (!hwnd_ || !cfg_) return;
    if (!enabled()) {
        fsProbe_ = -1;
        fsHidden_ = false;
        return;
    }
    if (!cfg_->root.boolOr("island.hide_fullscreen", false)) {
        fsProbe_ = -1;
        if (fsHidden_) setFullscreenHidden(false);
        return;
    }
    ULONGLONG now = GetTickCount64();
    if (now - lastFsMs_ < 120) return;
    lastFsMs_ = now;
    int full = wislandForegroundIsFullscreen(hwnd_) ? 1 : 0;
    if (fsProbe_ != full) {
        fsProbe_ = full;
        fsProbeSince_ = now;
    } else if (now - fsProbeSince_ >= 250) {
        bool wantHide = (full == 1);
        if (wantHide != fsHidden_) setFullscreenHidden(wantHide);
    }
}

void Dock::pollAutoHide() {
    if (!hwnd_ || !enabled()) return;
    if (autoHide() && (dropActive_ || dragging_ || islandExpanded_)) {
        leaveTick_ = 0;
        return;
    }
    POINT pt;
    GetCursorPos(&pt);
    RECT rc;
    GetWindowRect(hwnd_, &rc);
    std::string e = edge();
    // 用完整显示器边缘而不是窗口边缘（Dock 距屏幕边缘还有 margin 时也能唤出）
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    HMONITOR mon = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
    RECT scr = rc;
    if (mon && GetMonitorInfoW(mon, &mi)) scr = mi.rcMonitor;
    bool nearEdge = false;
    if (e == "bottom") nearEdge = pt.y >= scr.bottom - 4 && pt.x >= rc.left && pt.x <= rc.right;
    else if (e == "top") nearEdge = pt.y <= scr.top + 4 && pt.x >= rc.left && pt.x <= rc.right;
    else if (e == "left") nearEdge = pt.x <= scr.left + 4 && pt.y >= rc.top && pt.y <= rc.bottom;
    else nearEdge = pt.x >= scr.right - 4 && pt.y >= rc.top && pt.y <= rc.bottom;

    float scale = dpi_ > 0.f ? dpi_ : 1.f;
    int lx = (int)lround((pt.x - rc.left) / scale);
    int ly = (int)lround((pt.y - rc.top) / scale);
    RECT band = hitBand();
    bool insideRect = lx >= band.left && lx <= band.right && ly >= band.top && ly <= band.bottom;
    if (autoHide()) {
        if (nearEdge && autoHidden_) {
            autoHidden_ = false;
            ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
            applyWindowMode();
            wake();
        } else if (!insideRect && !autoHidden_) {
            if (!leaveTick_) leaveTick_ = GetTickCount();
            else if (GetTickCount() - leaveTick_ > 550) {
                autoHidden_ = true;
                leaveTick_ = 0;
                magTarget_ = 0.f;
                hover_ = -1;
                ShowWindow(hwnd_, SW_HIDE);
            }
        } else {
            leaveTick_ = 0;
        }
    }
    if (!autoHidden_) {
        RECT wr = rc;
        if (!PtInRect(&wr, pt) && magTarget_ > 0.f) {
            magTarget_ = 0.f;
            hover_ = -1;
            wake();
        }
    }
}

LRESULT CALLBACK Dock::wndProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    Dock* self = nullptr;
    if (msg == WM_NCCREATE) {
        CREATESTRUCTW* cs = (CREATESTRUCTW*)lp;
        self = (Dock*)cs->lpCreateParams;
        SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)self);
        self->hwnd_ = h;
    } else {
        self = (Dock*)GetWindowLongPtrW(h, GWLP_USERDATA);
    }
    if (!self) return DefWindowProcW(h, msg, wp, lp);
    return self->handle(msg, wp, lp);
}

LRESULT Dock::handle(UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_TIMER:
            if (wp == 1) { tick(); return 0; }
            if (wp == 2) {
                pollFullscreen();
                if (!fsHidden_) pollAutoHide();
                // 兜底：非全屏 / 非自动隐藏状态下被外部最小化或隐藏（Win+D、外壳异常）时自动恢复
                if (enabled() && !fsHidden_ && !autoHidden_ && hwnd_ && !IsWindowVisible(hwnd_)) {
                    ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
                    applyWindowMode();
                    dirty_ = true;
                    wake();
                }
                // 运行指示点由常驻计时器每 2 秒刷新，不依赖悬停动画计时器
                if (IsWindowVisible(hwnd_) && GetTickCount64() - runPollMs_ > 2000) {
                    refreshRunning();
                    paint();
                }
                return 0;
            }
            break;
        case WM_MOUSEMOVE: {
            POINT pt{(int)(short)(lp & 0xFFFF), (int)(short)((lp >> 16) & 0xFFFF)};
            ClientToScreen(hwnd_, &pt);
            if (pressed_) {
                int dx = pt.x - pressScreen_.x, dy = pt.y - pressScreen_.y;
                if (!dragging_ && dx * dx + dy * dy > 36) {
                    dragging_ = true;
                    dragIdx_ = pressIdx_;
                    dragOut_ = false;
                    magTarget_ = 0.f;
                    hover_ = -1;
                    ghost_.create();
                    if (dragIdx_ >= 0 && dragIdx_ < (int)items_.size())
                        ghost_.setContent(items_[dragIdx_].ico, items_[dragIdx_].name);
                    SetCursor(LoadCursorW(nullptr, IDC_SIZEALL));
                }
                if (dragging_) {
                    RECT rc;
                    GetWindowRect(hwnd_, &rc);
                    const int ex = (int)lround(26.f * dpi_), ey = (int)lround(34.f * dpi_);
                    const bool out = pt.x < rc.left - ex || pt.x > rc.right + ex ||
                                     pt.y < rc.top - ey || pt.y > rc.bottom + ey;
                    dragOut_ = out;
                    ghost_.place(pt, out, dpi_);
                    float axis = vertical_ ? (float)((pt.y - rc.top) / dpi_)
                                           : (float)((pt.x - rc.left) / dpi_);
                    const int n = (int)items_.size();
                    auto pos = [&](int i) { return vertical_ ? animY_[i] : animX_[i]; };
                    bool moved = false;
                    if (!out) {
                        if (dragIdx_ + 1 < n && axis > pos(dragIdx_ + 1)) {
                            std::swap(items_[dragIdx_], items_[dragIdx_ + 1]);
                            ++dragIdx_;
                            moved = true;
                            ghost_.setContent(items_[dragIdx_].ico, items_[dragIdx_].name);
                        } else if (dragIdx_ - 1 >= 0 && axis < pos(dragIdx_ - 1)) {
                            std::swap(items_[dragIdx_], items_[dragIdx_ - 1]);
                            --dragIdx_;
                            moved = true;
                            ghost_.setContent(items_[dragIdx_].ico, items_[dragIdx_].name);
                        }
                    }
                    if (moved) {
                        layoutBases();
                        position();
                        wake();
                    }
                    wake();
                }
                return 0;
            }
            if (!cursorTracked_) {
                TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd_, 0};
                TrackMouseEvent(&tme);
                cursorTracked_ = true;
            }
            moveCursorTo(pt);
            return 0;
        }
        case WM_LBUTTONDOWN: {
            POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            ClientToScreen(hwnd_, &pt);
            int idx = hitIcon(pt);
            if (idx >= 0) {
                pressed_ = true;
                dragging_ = false;
                pressIdx_ = dragIdx_ = idx;
                pressScreen_ = pt;
                SetCapture(hwnd_);
            }
            return 0;
        }
        case WM_CAPTURECHANGED:
            pressed_ = false;
            dragging_ = false;
            dragOut_ = false;
            ghost_.hide();
            return 0;
        case WM_MOUSELEAVE:
            cursorTracked_ = false;
            // 不立刻收放：窗口重排/置顶时 Windows 会发“假”离开事件，交给 tick 用光标位置校验
            wake();
            return 0;
        case WM_LBUTTONUP: {
            if (pressed_ || dragging_) {
                const bool wasDrag = dragging_;
                const bool wasOut = dragOut_;
                pressed_ = false;
                dragging_ = false;
                dragOut_ = false;
                ghost_.hide();
                if (GetCapture() == hwnd_) ReleaseCapture();
                if (wasDrag) {
                    if (wasOut) {
                        removeItem(dragIdx_);
                    } else {
                        commitOrder();
                    }
                    SetCursor(LoadCursorW(nullptr, IDC_ARROW));
                    wake();
                } else {
                    launch(pressIdx_);
                }
                pressIdx_ = dragIdx_ = -1;
                return 0;
            }
            POINT pt{(int)(short)(wp & 0xFFFF), (int)(short)((wp >> 16) & 0xFFFF)};
            ClientToScreen(hwnd_, &pt);
            int idx = hitIcon(pt);
            launch(idx);
            return 0;
        }
        case WM_DROPFILES: {
            HDROP hd = (HDROP)wp;
            UINT cnt = DragQueryFileW(hd, 0xFFFFFFFF, nullptr, 0);
            std::vector<std::wstring> paths;
            paths.reserve(cnt);
            for (UINT i = 0; i < cnt; ++i) {
                UINT len = DragQueryFileW(hd, i, nullptr, 0);
                if (!len) continue;
                std::wstring p(len + 1, L'\0');
                DragQueryFileW(hd, i, p.data(), len + 1);
                p.resize(len);
                paths.push_back(p);
            }
            POINT dp{};
            bool hasPt = DragQueryPoint(hd, &dp) != FALSE;
            DragFinish(hd);
            float scale = dpi_ > 0.f ? dpi_ : 1.f;
            float axis = hasPt ? (vertical_ ? dp.y / scale : dp.x / scale)
                               : (vertical_ ? h_ / 2.f : w_ / 2.f);
            dropPaths(paths, axis);
            return 0;
        }
        case WM_RBUTTONUP: {
            POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            ClientToScreen(hwnd_, &pt);
            showMenu(pt);
            return 0;
        }
        case WM_DPICHANGED:
            dirty_ = true;
            reload();
            return 0;
        case WM_WINDOWPOSCHANGED:
            dirty_ = true;
            return 0;
        case WM_ERASEBKGND:
            return 1;
        case WM_DESTROY:
            return 0;
        default: break;
    }
    return DefWindowProcW(hwnd_, msg, wp, lp);
}





