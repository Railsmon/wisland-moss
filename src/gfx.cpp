#include "gfx.h"

#include <d2d1helper.h>

#include <cmath>
#include <cstring>
#include <mutex>

#pragma comment(lib, "d2d1.lib")
#pragma comment(lib, "dwrite.lib")
#pragma comment(lib, "windowscodecs.lib")



namespace {

std::wstring lowerW(std::wstring s) {
    for (auto& c : s) c = (wchar_t)towlower(c);
    return s;
}

// 对齐原版 theme.py _pick_installed_font：按注册表 Fonts 键检测候选字体是否已安装
std::wstring pickInstalledFont(const std::vector<std::wstring>& candidates, const std::wstring& fallback) {
    std::vector<std::wstring> installed;
    HKEY roots[2] = {HKEY_LOCAL_MACHINE, HKEY_CURRENT_USER};
    for (HKEY root : roots) {
        HKEY k = nullptr;
        if (RegOpenKeyExW(root, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\Fonts", 0, KEY_READ, &k) != ERROR_SUCCESS)
            continue;
        wchar_t name[512];
        for (DWORD i = 0;; ++i) {
            DWORD n = 512;
            if (RegEnumValueW(k, i, name, &n, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) break;
            installed.push_back(lowerW(name));
        }
        RegCloseKey(k);
    }
    for (const auto& cand : candidates) {
        std::wstring key = lowerW(cand);
        bool any = false;
        for (const auto& n : installed) {
            if (n.find(key) != std::wstring::npos) { any = true; break; }
        }
        if (any) return cand;
    }
    return fallback;
}

// 进程级共享的 Direct2D / DirectWrite / WIC 工厂：各窗口的 Gfx 复用同一套工厂，
// 避免 Island / Dock / Settings / Overlay 各建一份工厂带来的十几 MB 重复开销。
struct SharedFactories {
    ID2D1Factory* d2d = nullptr;
    IDWriteFactory* dw = nullptr;
    IWICImagingFactory* wic = nullptr;
    bool ok = false;
};

SharedFactories& sharedFactories() {
    static SharedFactories s;
    static std::once_flag once;
    std::call_once(once, [] {
        HRESULT hr = D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, &s.d2d);
        if (FAILED(hr) || !s.d2d) return;
        hr = DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                 reinterpret_cast<IUnknown**>(&s.dw));
        if (FAILED(hr) || !s.dw) return;
        hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&s.wic));
        if (FAILED(hr) || !s.wic) return;
        s.ok = true;
    });
    return s;
}

}  // namespace

bool Gfx::init() {
    auto& sf = sharedFactories();
    if (!sf.ok) return false;
    d2d = sf.d2d;
    dw = sf.dw;
    wic = sf.wic;
    uiFamily_ = pickInstalledFont({L"HarmonyOS Sans SC", L"HarmonyOS Sans", L"MiSans", L"Microsoft YaHei UI", L"Segoe UI"},
                                  L"Microsoft YaHei UI");
    iconFamily_ = pickInstalledFont({L"Segoe Fluent Icons", L"Segoe MDL2 Assets"}, L"Segoe MDL2 Assets");
    D2D1_STROKE_STYLE_PROPERTIES sp{};
    sp.startCap = D2D1_CAP_STYLE_ROUND;
    sp.endCap = D2D1_CAP_STYLE_ROUND;
    sp.dashCap = D2D1_CAP_STYLE_ROUND;
    sp.lineJoin = D2D1_LINE_JOIN_ROUND;
    d2d->CreateStrokeStyle(sp, nullptr, 0, &rs_);
    return true;
}

void Gfx::setFamily(const std::wstring& f) {
    if (f.empty() || f == uiFamily_) return;
    uiFamily_ = f;
    for (auto& kv : formats_)
        if (kv.second) kv.second->Release();
    formats_.clear();
}

void Gfx::shutdown() {
    if (rs_) { rs_->Release(); rs_ = nullptr; }
    if (layer_) { layer_->Release(); layer_ = nullptr; }
    if (geoLayer_) { geoLayer_->Release(); geoLayer_ = nullptr; }
    for (auto& kv : brushes_) if (kv.second) kv.second->Release();
    brushes_.clear();
    for (auto& kv : formats_) if (kv.second) kv.second->Release();
    formats_.clear();
    if (rt) { rt->Release(); rt = nullptr; }
    if (target) { target->Release(); target = nullptr; }
    // d2d/dw/wic 是进程级共享工厂，不在这里释放
    d2d = nullptr;
    dw = nullptr;
    wic = nullptr;
}

bool Gfx::beginFrame(int width, int height, float dpiScale) {
    if (width <= 0 || height <= 0) return false;
    if (width != w || height != h || !rt) {
        if (layer_) { layer_->Release(); layer_ = nullptr; }
        if (geoLayer_) { geoLayer_->Release(); geoLayer_ = nullptr; }
        if (rt) { rt->Release(); rt = nullptr; }
        if (target) { target->Release(); target = nullptr; }
        for (auto& kv : brushes_) if (kv.second) kv.second->Release();
        brushes_.clear();  // 依赖 rt，重建
        if (FAILED(wic->CreateBitmap((UINT)width, (UINT)height, GUID_WICPixelFormat32bppPBGRA,
                                     WICBitmapCacheOnLoad, &target))) {
            return false;
        }
        D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
            D2D1_RENDER_TARGET_TYPE_DEFAULT,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
            96.0f * dpiScale, 96.0f * dpiScale);
        if (FAILED(d2d->CreateWicBitmapRenderTarget(target, props, &rt))) return false;
        rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
        w = width;
        h = height;
    }
    this->dpi = dpiScale;
    // 帧间清理：动画渐变会累积大量一次性纯色画刷，超过上限在帧首统一释放，避免缓存无限增长
    if (brushes_.size() > 1024) {
        for (auto& kv : brushes_)
            if (kv.second) kv.second->Release();
        brushes_.clear();
    }
    rt->BeginDraw();
    rt->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
    rt->SetTransform(D2D1::Matrix3x2F::Identity());
    return true;
}

void Gfx::endFrame() {
    if (rt) rt->EndDraw();
}

bool Gfx::snapshotPixels(std::vector<uint8_t>& out) {
    if (!rt || !target) return false;
    rt->EndDraw();
    WICRect rc{0, 0, w, h};
    IWICBitmapLock* lock = nullptr;
    bool ok = false;
    if (SUCCEEDED(target->Lock(&rc, WICBitmapLockRead, &lock)) && lock) {
        UINT s = 0;
        BYTE* data = nullptr;
        UINT cb = 0;
        ok = SUCCEEDED(lock->GetStride(&s)) && SUCCEEDED(lock->GetDataPointer(&cb, &data));
        if (ok) {
            out.resize((size_t)w * h * 4);
            for (int y = 0; y < h; ++y)
                memcpy(out.data() + (size_t)y * w * 4, data + (size_t)y * s, (size_t)w * 4);
        }
        lock->Release();
    }
    rt->BeginDraw();
    rt->SetTransform(D2D1::Matrix3x2F::Identity());
    rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    return ok;
}

bool Gfx::readPixels(std::vector<uint8_t>& out, int& stride) {
    if (!target) return false;
    WICRect rc{0, 0, w, h};
    IWICBitmapLock* lock = nullptr;
    if (FAILED(target->Lock(&rc, WICBitmapLockRead, &lock))) return false;
    UINT s = 0;
    BYTE* data = nullptr;
    UINT cb = 0;
    bool ok = SUCCEEDED(lock->GetStride(&s)) && SUCCEEDED(lock->GetDataPointer(&cb, &data));
    if (ok) {
        stride = (int)s;
        out.assign(data, data + (size_t)s * h);
    }
    lock->Release();
    return ok;
}

bool Gfx::copyTo(void* dst, int dstStride) const {
    if (!target) return false;
    WICRect rc{0, 0, w, h};
    IWICBitmapLock* lock = nullptr;
    if (FAILED(target->Lock(&rc, WICBitmapLockRead, &lock))) return false;
    UINT s = 0;
    BYTE* data = nullptr;
    UINT cb = 0;
    bool ok = SUCCEEDED(lock->GetStride(&s)) && SUCCEEDED(lock->GetDataPointer(&cb, &data));
    if (ok) {
        if (s == (UINT)dstStride) {
            memcpy(dst, data, (size_t)dstStride * h);
        } else {
            size_t row = (std::min)((size_t)s, (size_t)dstStride);
            for (int y = 0; y < h; ++y)
                memcpy((uint8_t*)dst + (size_t)y * dstStride, data + (size_t)y * s, row);
        }
    }
    lock->Release();
    return ok;
}

ID2D1SolidColorBrush* Gfx::brush(Color c) {
    unsigned key = ((unsigned)(clampf(c.r, 0, 1) * 255) << 24) | ((unsigned)(clampf(c.g, 0, 1) * 255) << 16) |
                   ((unsigned)(clampf(c.b, 0, 1) * 255) << 8) | (unsigned)(clampf(c.a, 0, 1) * 255);
    auto it = brushes_.find(key);
    if (it != brushes_.end() && it->second) return it->second;
    ID2D1SolidColorBrush* b = nullptr;
    if (!rt) return nullptr;
    rt->CreateSolidColorBrush(D2D1::ColorF(c.r, c.g, c.b, c.a), &b);
    brushes_[key] = b;
    return b;
}

IDWriteTextFormat* Gfx::format(float px, int weight, int align, int valign, bool wrap) const {
    unsigned long long key = ((unsigned long long)(px * 10) << 32) | ((unsigned)weight << 24) |
                             ((unsigned)align << 16) | ((unsigned)valign << 8) | (wrap ? 1 : 0);
    auto it = formats_.find(key);
    if (it != formats_.end() && it->second) return it->second;
    IDWriteTextFormat* f = nullptr;
    if (FAILED(dw->CreateTextFormat(uiFamily_.c_str(), nullptr,
                                    (DWRITE_FONT_WEIGHT)(weight <= 0 ? 400 : weight),
                                    DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                    px, L"zh-cn", &f))) {
        return nullptr;
    }
    f->SetTextAlignment(align == 1 ? DWRITE_TEXT_ALIGNMENT_CENTER
                                   : (align == 2 ? DWRITE_TEXT_ALIGNMENT_TRAILING : DWRITE_TEXT_ALIGNMENT_LEADING));
    f->SetParagraphAlignment(valign == 1 ? DWRITE_PARAGRAPH_ALIGNMENT_CENTER
                                         : (valign == 2 ? DWRITE_PARAGRAPH_ALIGNMENT_FAR
                                                        : DWRITE_PARAGRAPH_ALIGNMENT_NEAR));
    if (!wrap) f->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    formats_[key] = f;
    return f;
}

void Gfx::fillRounded(float x, float y, float w, float h, float r, Color c) {
    ID2D1SolidColorBrush* b = brush(c);
    if (!b) return;
    r = (std::min)(r, (std::min)(w, h) / 2.0f);
    rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(x, y, x + w, y + h), r, r), b);
}

void Gfx::strokeRounded(float x, float y, float w, float h, float r, float sw, Color c) {
    ID2D1SolidColorBrush* b = brush(c);
    if (!b) return;
    r = (std::min)(r, (std::min)(w, h) / 2.0f);
    rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(x, y, x + w, y + h), r, r), b, sw);
}

void Gfx::fillRect(float x, float y, float w, float h, Color c) {
    ID2D1SolidColorBrush* b = brush(c);
    if (!b) return;
    rt->FillRectangle(D2D1::RectF(x, y, x + w, y + h), b);
}

void Gfx::fillEllipse(float cx, float cy, float rx, float ry, Color c) {
    if (!rt) return;
    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), rx, ry), brush(c));
}

void Gfx::fillCircle(float cx, float cy, float r, Color c) {
    ID2D1SolidColorBrush* b = brush(c);
    if (!b) return;
    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r), b);
}

void Gfx::strokeCircle(float cx, float cy, float r, float sw, Color c) {
    ID2D1SolidColorBrush* b = brush(c);
    if (!b) return;
    rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r), b, sw);
}

void Gfx::ring(float cx, float cy, float r, float sw, float pct, Color c) {
    ID2D1SolidColorBrush* b = brush(c);
    if (!b || r <= 0) return;
    pct = clampf(pct, 0.0f, 1.0f);
    if (pct <= 0.001f) return;
    if (pct >= 0.999f) {
        rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r), b, sw);
        return;
    }
    ID2D1PathGeometry* geo = nullptr;
    ID2D1GeometrySink* sink = nullptr;
    if (FAILED(d2d->CreatePathGeometry(&geo))) return;
    if (FAILED(geo->Open(&sink))) { geo->Release(); return; }
    const float kPi = 3.14159265358979f;
    float start = -kPi / 2.0f;
    float end = start + pct * 2 * kPi;
    D2D1_POINT_2F p0 = D2D1::Point2F(cx + r * std::cos(start), cy + r * std::sin(start));
    D2D1_POINT_2F p1 = D2D1::Point2F(cx + r * std::cos(end), cy + r * std::sin(end));
    sink->BeginFigure(p0, D2D1_FIGURE_BEGIN_HOLLOW);
    D2D1_ARC_SEGMENT arc;
    arc.point = p1;
    arc.size = D2D1::SizeF(r, r);
    arc.rotationAngle = 0;
    arc.sweepDirection = D2D1_SWEEP_DIRECTION_CLOCKWISE;
    arc.arcSize = pct > 0.5f ? D2D1_ARC_SIZE_LARGE : D2D1_ARC_SIZE_SMALL;
    sink->AddArc(arc);
    sink->EndFigure(D2D1_FIGURE_END_OPEN);
    sink->Close();
    rt->DrawGeometry(geo, b, sw);
    sink->Release();
    geo->Release();
}

void Gfx::polyline(const std::vector<D2D1_POINT_2F>& pts, float sw, Color c) {
    if (pts.size() < 2) return;
    ID2D1SolidColorBrush* b = brush(c);
    if (!b) return;
    for (size_t i = 1; i < pts.size(); ++i) {
        rt->DrawLine(pts[i - 1], pts[i], b, sw);
    }
}

void Gfx::text(const std::wstring& s, float x, float y, float w, float h, float px, int weight,
               Color c, int align, int valign, bool wrap) {
    IDWriteTextFormat* f = format(px, weight, align, valign, wrap);
    ID2D1SolidColorBrush* b = brush(c);
    if (!f || !b) return;
    rt->DrawText(s.c_str(), (UINT32)s.size(), f, D2D1::RectF(x, y, x + w, y + h), b,
                 wrap ? D2D1_DRAW_TEXT_OPTIONS_CLIP : D2D1_DRAW_TEXT_OPTIONS_NONE);
}

void Gfx::icon(const std::wstring& glyph, float cx, float cy, float px, Color c) {
    iconIn(iconFamily_, glyph, cx, cy, px, c);
}

void Gfx::iconIn(const std::wstring& family, const std::wstring& glyph, float cx, float cy, float px, Color c) {
    if (!rt || !dw || glyph.empty()) return;
    unsigned long long key = 0xE000000000000000ULL | ((unsigned long long)(px * 10) << 32) |
                             (std::hash<std::wstring>{}(family) & 0xFFFFFFFFULL);
    IDWriteTextFormat* f = nullptr;
    auto it = formats_.find(key);
    if (it != formats_.end() && it->second) {
        f = it->second;
    } else {
        if (FAILED(dw->CreateTextFormat(family.c_str(), nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                        DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, px, L"en-us", &f))) {
            return;
        }
        f->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        f->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        f->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        formats_[key] = f;
    }
    ID2D1SolidColorBrush* b = brush(c);
    if (!b) return;
    float half = px * 1.6f;
    rt->DrawText(glyph.c_str(), (UINT32)glyph.size(), f, D2D1::RectF(cx - half, cy - half, cx + half, cy + half), b,
                 D2D1_DRAW_TEXT_OPTIONS_NONE);
}

float Gfx::textWidth(const std::wstring& s, float px, int weight) const {
    IDWriteTextFormat* f = format(px, weight, 0, 0, false);
    if (!f || !dw) return 0;
    IDWriteTextLayout* layout = nullptr;
    if (FAILED(dw->CreateTextLayout(s.c_str(), (UINT32)s.size(), f, 10000, 1000, &layout))) return 0;
    DWRITE_TEXT_METRICS m{};
    layout->GetMetrics(&m);
    layout->Release();
    return m.widthIncludingTrailingWhitespace;
}



