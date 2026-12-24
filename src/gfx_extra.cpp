// 几何形状补充（表情需要的月牙 / 爱心 / 星星 / 开口曲线）
#include "gfx.h"

#include <d2d1helper.h>

#include <algorithm>
#include <cmath>
#include <cstring>

void Gfx::xform(const D2D1_MATRIX_3X2_F& m) {
    if (rt) rt->SetTransform(&m);
}

void Gfx::xformReset() {
    if (rt) rt->SetTransform(D2D1::Matrix3x2F::Identity());
}

void Gfx::strokePath(const std::vector<D2D1_POINT_2F>& pts, float sw, Color c, bool closed) {
    if (!rt || pts.size() < 2) return;
    ID2D1SolidColorBrush* b = brush(c);
    if (!b) return;
    ID2D1PathGeometry* geo = nullptr;
    ID2D1GeometrySink* sink = nullptr;
    if (FAILED(d2d->CreatePathGeometry(&geo))) return;
    if (FAILED(geo->Open(&sink))) { geo->Release(); return; }
    sink->BeginFigure(pts[0], D2D1_FIGURE_BEGIN_HOLLOW);
    sink->AddLines(pts.data() + 1, (UINT32)pts.size() - 1);
    sink->EndFigure(closed ? D2D1_FIGURE_END_CLOSED : D2D1_FIGURE_END_OPEN);
    sink->Close();
    rt->DrawGeometry(geo, b, sw, rs_);
    sink->Release();
    geo->Release();
}

void Gfx::fillPolygon(const std::vector<D2D1_POINT_2F>& pts, Color c) {
    if (!rt || pts.size() < 3) return;
    ID2D1SolidColorBrush* b = brush(c);
    if (!b) return;
    ID2D1PathGeometry* geo = nullptr;
    ID2D1GeometrySink* sink = nullptr;
    if (FAILED(d2d->CreatePathGeometry(&geo))) return;
    if (FAILED(geo->Open(&sink))) { geo->Release(); return; }
    sink->BeginFigure(pts[0], D2D1_FIGURE_BEGIN_FILLED);
    sink->AddLines(pts.data() + 1, (UINT32)pts.size() - 1);
    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    sink->Close();
    rt->FillGeometry(geo, b);
    sink->Release();
    geo->Release();
}

void Gfx::fillPolygonGrad(const std::vector<D2D1_POINT_2F>& pts, float y0, float y1, Color top, Color bottom) {
    if (!rt || pts.size() < 3) return;
    ID2D1PathGeometry* geo = nullptr;
    ID2D1GeometrySink* sink = nullptr;
    if (FAILED(d2d->CreatePathGeometry(&geo))) return;
    if (FAILED(geo->Open(&sink))) { geo->Release(); return; }
    sink->BeginFigure(pts[0], D2D1_FIGURE_BEGIN_FILLED);
    sink->AddLines(pts.data() + 1, (UINT32)pts.size() - 1);
    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    sink->Close();
    fillGeoGrad(geo, y0, y1, top, -1.0f, top, bottom);
    sink->Release();
    geo->Release();
}

void Gfx::fillQuadClosed(D2D1_POINT_2F p0, D2D1_POINT_2F pc, D2D1_POINT_2F p1, Color c) {
    if (!rt) return;
    ID2D1SolidColorBrush* b = brush(c);
    if (!b) return;
    ID2D1PathGeometry* geo = nullptr;
    ID2D1GeometrySink* sink = nullptr;
    if (FAILED(d2d->CreatePathGeometry(&geo))) return;
    if (FAILED(geo->Open(&sink))) { geo->Release(); return; }
    sink->BeginFigure(p0, D2D1_FIGURE_BEGIN_FILLED);
    D2D1_QUADRATIC_BEZIER_SEGMENT seg{pc, p1};
    sink->AddQuadraticBezier(seg);
    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    sink->Close();
    rt->FillGeometry(geo, b);
    sink->Release();
    geo->Release();
}

void Gfx::fillHeart(float cx, float cy, float size, Color c) {
    if (!rt) return;
    ID2D1SolidColorBrush* b = brush(c);
    if (!b) return;
    float w = size;
    ID2D1PathGeometry* geo = nullptr;
    ID2D1GeometrySink* sink = nullptr;
    if (FAILED(d2d->CreatePathGeometry(&geo))) return;
    if (FAILED(geo->Open(&sink))) { geo->Release(); return; }
    sink->BeginFigure(D2D1::Point2F(cx, cy + w * 0.42f), D2D1_FIGURE_BEGIN_FILLED);
    D2D1_BEZIER_SEGMENT b1{D2D1::Point2F(cx - w * 0.9f, cy - w * 0.05f),
                          D2D1::Point2F(cx - w * 0.45f, cy - w * 0.75f),
                          D2D1::Point2F(cx, cy - w * 0.28f)};
    sink->AddBezier(b1);
    D2D1_BEZIER_SEGMENT b2{D2D1::Point2F(cx + w * 0.45f, cy - w * 0.75f),
                          D2D1::Point2F(cx + w * 0.9f, cy - w * 0.05f),
                          D2D1::Point2F(cx, cy + w * 0.42f)};
    sink->AddBezier(b2);
    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    sink->Close();
    rt->FillGeometry(geo, b);
    sink->Release();
    geo->Release();
}

void Gfx::fillSparkle(float cx, float cy, float r, Color c) {
    if (!rt) return;
    ID2D1SolidColorBrush* b = brush(c);
    if (!b) return;
    ID2D1PathGeometry* geo = nullptr;
    ID2D1GeometrySink* sink = nullptr;
    if (FAILED(d2d->CreatePathGeometry(&geo))) return;
    if (FAILED(geo->Open(&sink))) { geo->Release(); return; }
    D2D1_POINT_2F mid = D2D1::Point2F(cx, cy);
    sink->BeginFigure(D2D1::Point2F(cx, cy - r), D2D1_FIGURE_BEGIN_FILLED);
    D2D1_QUADRATIC_BEZIER_SEGMENT q1{mid, D2D1::Point2F(cx + r, cy)};
    sink->AddQuadraticBezier(q1);
    D2D1_QUADRATIC_BEZIER_SEGMENT q2{mid, D2D1::Point2F(cx, cy + r)};
    sink->AddQuadraticBezier(q2);
    D2D1_QUADRATIC_BEZIER_SEGMENT q3{mid, D2D1::Point2F(cx - r, cy)};
    sink->AddQuadraticBezier(q3);
    D2D1_QUADRATIC_BEZIER_SEGMENT q4{mid, D2D1::Point2F(cx, cy - r)};
    sink->AddQuadraticBezier(q4);
    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    sink->Close();
    rt->FillGeometry(geo, b);
    sink->Release();
    geo->Release();
}

// 圆角矩形的线性渐变（上 → 下）
static ID2D1LinearGradientBrush* linBrush(ID2D1RenderTarget* rt, float x, float y, float w, float h,
                                         Color c1, Color c2) {
    if (!rt) return nullptr;
    D2D1_GRADIENT_STOP stops[2];
    stops[0].position = 0.0f;
    stops[0].color = D2D1::ColorF(c1.r, c1.g, c1.b, c1.a);
    stops[1].position = 1.0f;
    stops[1].color = D2D1::ColorF(c2.r, c2.g, c2.b, c2.a);
    ID2D1GradientStopCollection* col = nullptr;
    if (FAILED(rt->CreateGradientStopCollection(stops, 2, D2D1_GAMMA_2_2, D2D1_EXTEND_MODE_CLAMP, &col))) return nullptr;
    ID2D1LinearGradientBrush* br = nullptr;
    D2D1_LINEAR_GRADIENT_BRUSH_PROPERTIES props;
    props.startPoint = D2D1::Point2F(x, y);
    props.endPoint = D2D1::Point2F(x, y + h);
    HRESULT hr = rt->CreateLinearGradientBrush(props, col, &br);
    col->Release();
    if (FAILED(hr)) return nullptr;
    return br;
}

void Gfx::fillRoundedGrad(float x, float y, float w, float h, float r, Color top, Color bottom) {
    if (!rt || w <= 0 || h <= 0) return;
    r = (std::min)(r, (std::min)(w, h) / 2.0f);
    ID2D1RoundedRectangleGeometry* geo = nullptr;
    if (FAILED(d2d->CreateRoundedRectangleGeometry(
            D2D1::RoundedRect(D2D1::RectF(x, y, x + w, y + h), r, r), &geo))) {
        return;
    }
    ID2D1LinearGradientBrush* br = linBrush(rt, x, y, w, h, top, bottom);
    if (br) {
        rt->FillGeometry(geo, br);
        br->Release();
    }
    geo->Release();
}

void Gfx::fillRoundedHGrad(float x, float y, float w, float h, float r, Color left, Color right, float gx0,
                           float gx1) {
    if (!rt || w <= 0 || h <= 0) return;
    if (gx1 <= gx0) gx1 = gx0 + 1.0f;
    r = (std::min)(r, (std::min)(w, h) / 2.0f);
    ID2D1RoundedRectangleGeometry* geo = nullptr;
    if (FAILED(d2d->CreateRoundedRectangleGeometry(
            D2D1::RoundedRect(D2D1::RectF(x, y, x + w, y + h), r, r), &geo))) {
        return;
    }
    D2D1_GRADIENT_STOP stops[2] = {{0.f, D2D1::ColorF(left.r, left.g, left.b, left.a)},
                                   {1.f, D2D1::ColorF(right.r, right.g, right.b, right.a)}};
    ID2D1GradientStopCollection* col = nullptr;
    ID2D1LinearGradientBrush* br = nullptr;
    if (SUCCEEDED(rt->CreateGradientStopCollection(stops, 2, &col)) && col) {
        D2D1_LINEAR_GRADIENT_BRUSH_PROPERTIES gp{};
        gp.startPoint = D2D1::Point2F(gx0, y);
        gp.endPoint = D2D1::Point2F(gx1, y);
        if (SUCCEEDED(rt->CreateLinearGradientBrush(gp, col, &br)) && br) {
            rt->FillGeometry(geo, br);
            br->Release();
        }
        col->Release();
    }
    geo->Release();
}

void Gfx::fillRoundedLinGrad(float x, float y, float w, float h, float r, float x0, float y0, float x1, float y1,
                             Color c0, Color c1) {
    if (!rt || w <= 0 || h <= 0) return;
    r = (std::min)(r, (std::min)(w, h) / 2.0f);
    ID2D1RoundedRectangleGeometry* geo = nullptr;
    if (FAILED(d2d->CreateRoundedRectangleGeometry(
            D2D1::RoundedRect(D2D1::RectF(x, y, x + w, y + h), r, r), &geo))) {
        return;
    }
    D2D1_GRADIENT_STOP stops[2] = {{0.f, D2D1::ColorF(c0.r, c0.g, c0.b, c0.a)},
                                   {1.f, D2D1::ColorF(c1.r, c1.g, c1.b, c1.a)}};
    ID2D1GradientStopCollection* col = nullptr;
    ID2D1LinearGradientBrush* br = nullptr;
    if (SUCCEEDED(rt->CreateGradientStopCollection(stops, 2, &col)) && col) {
        D2D1_LINEAR_GRADIENT_BRUSH_PROPERTIES gp{};
        gp.startPoint = D2D1::Point2F(x0, y0);
        gp.endPoint = D2D1::Point2F(x1, y1);
        if (SUCCEEDED(rt->CreateLinearGradientBrush(gp, col, &br)) && br) {
            rt->FillGeometry(geo, br);
            br->Release();
        }
        col->Release();
    }
    geo->Release();
}

void Gfx::fillRectHGrad(float x, float y, float w, float h, float gx0, float gx1, Color left, Color right) {
    if (!rt || w <= 0 || h <= 0) return;
    if (gx1 <= gx0) gx1 = gx0 + 1.0f;
    D2D1_GRADIENT_STOP stops[2] = {{0.f, D2D1::ColorF(left.r, left.g, left.b, left.a)},
                                   {1.f, D2D1::ColorF(right.r, right.g, right.b, right.a)}};
    ID2D1GradientStopCollection* col = nullptr;
    ID2D1LinearGradientBrush* br = nullptr;
    if (SUCCEEDED(rt->CreateGradientStopCollection(stops, 2, &col)) && col) {
        D2D1_LINEAR_GRADIENT_BRUSH_PROPERTIES gp{};
        gp.startPoint = D2D1::Point2F(gx0, y);
        gp.endPoint = D2D1::Point2F(gx1, y);
        if (SUCCEEDED(rt->CreateLinearGradientBrush(gp, col, &br)) && br) {
            rt->FillRectangle(D2D1::RectF(x, y, x + w, y + h), br);
            br->Release();
        }
        col->Release();
    }
}

void Gfx::fillRectHGrad3(float x, float y, float w, float h, float gx0, float gx1, Color left, float midPos,
                         Color mid, Color right) {
    if (!rt || w <= 0 || h <= 0) return;
    if (gx1 <= gx0) gx1 = gx0 + 1.0f;
    D2D1_GRADIENT_STOP stops[3] = {{0.f, D2D1::ColorF(left.r, left.g, left.b, left.a)},
                                   {midPos, D2D1::ColorF(mid.r, mid.g, mid.b, mid.a)},
                                   {1.f, D2D1::ColorF(right.r, right.g, right.b, right.a)}};
    ID2D1GradientStopCollection* col = nullptr;
    ID2D1LinearGradientBrush* br = nullptr;
    if (SUCCEEDED(rt->CreateGradientStopCollection(stops, 3, &col)) && col) {
        D2D1_LINEAR_GRADIENT_BRUSH_PROPERTIES gp{};
        gp.startPoint = D2D1::Point2F(gx0, y);
        gp.endPoint = D2D1::Point2F(gx1, y);
        if (SUCCEEDED(rt->CreateLinearGradientBrush(gp, col, &br)) && br) {
            rt->FillRectangle(D2D1::RectF(x, y, x + w, y + h), br);
            br->Release();
        }
        col->Release();
    }
}

void Gfx::fillRoundedGrad3(float x, float y, float w, float h, float r, Color top, float midPos,
                           Color mid, Color bottom) {
    if (!rt || w <= 0 || h <= 0) return;
    r = (std::min)(r, (std::min)(w, h) / 2.0f);
    ID2D1RoundedRectangleGeometry* geo = nullptr;
    if (FAILED(d2d->CreateRoundedRectangleGeometry(
            D2D1::RoundedRect(D2D1::RectF(x, y, x + w, y + h), r, r), &geo))) {
        return;
    }
    D2D1_GRADIENT_STOP stops[3] = {{0.f, D2D1::ColorF(top.r, top.g, top.b, top.a)},
                                   {midPos, D2D1::ColorF(mid.r, mid.g, mid.b, mid.a)},
                                   {1.f, D2D1::ColorF(bottom.r, bottom.g, bottom.b, bottom.a)}};
    ID2D1GradientStopCollection* col = nullptr;
    ID2D1LinearGradientBrush* br = nullptr;
    if (SUCCEEDED(rt->CreateGradientStopCollection(stops, 3, &col)) && col) {
        D2D1_LINEAR_GRADIENT_BRUSH_PROPERTIES gp{};
        gp.startPoint = D2D1::Point2F(x, y);
        gp.endPoint = D2D1::Point2F(x, y + h);
        if (SUCCEEDED(rt->CreateLinearGradientBrush(gp, col, &br)) && br) {
            rt->FillGeometry(geo, br);
            br->Release();
        }
        col->Release();
    }
    geo->Release();
}

void Gfx::strokeRoundedGrad(float x, float y, float w, float h, float r, float sw, Color top, Color bottom) {
    if (!rt || w <= 0 || h <= 0) return;
    r = (std::min)(r, (std::min)(w, h) / 2.0f);
    ID2D1RoundedRectangleGeometry* geo = nullptr;
    if (FAILED(d2d->CreateRoundedRectangleGeometry(
            D2D1::RoundedRect(D2D1::RectF(x, y, x + w, y + h), r, r), &geo))) {
        return;
    }
    ID2D1LinearGradientBrush* br = linBrush(rt, x, y, w, h, top, bottom);
    if (br) {
        rt->DrawGeometry(geo, br, sw, rs_);
        br->Release();
    }
    geo->Release();
}

void Gfx::fillGlow(float cx, float cy, float rx, float ry, float gr, Color inner, Color outer, float gdx, float gdy) {
    if (!rt || rx <= 0 || ry <= 0) return;
    if (gr <= 0) gr = (std::max)(rx, ry);
    D2D1_GRADIENT_STOP stops[2];
    stops[0].position = 0.0f;
    stops[0].color = D2D1::ColorF(inner.r, inner.g, inner.b, inner.a);
    stops[1].position = 1.0f;
    stops[1].color = D2D1::ColorF(outer.r, outer.g, outer.b, outer.a);
    ID2D1GradientStopCollection* col = nullptr;
    if (FAILED(rt->CreateGradientStopCollection(stops, 2, D2D1_GAMMA_2_2, D2D1_EXTEND_MODE_CLAMP, &col))) return;
    ID2D1RadialGradientBrush* br = nullptr;
    D2D1_RADIAL_GRADIENT_BRUSH_PROPERTIES props;
    props.center = D2D1::Point2F(cx + gdx, cy + gdy);
    props.gradientOriginOffset = D2D1::Point2F(0, 0);
    props.radiusX = gr;
    props.radiusY = gr;
    if (SUCCEEDED(rt->CreateRadialGradientBrush(props, col, &br))) {
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), rx, ry), br);
        br->Release();
    }
    col->Release();
}

void Gfx::fillRoundedMinus(float x, float y, float w, float h, float rad,
                           const std::vector<GeoCut>& cuts, Color c) {
    if (!rt || w <= 0 || h <= 0) return;
    ID2D1SolidColorBrush* br = brush(c);
    if (!br) return;
    rad = (std::min)(rad, (std::min)(w, h) / 2.0f);

    ID2D1RoundedRectangleGeometry* base = nullptr;
    if (FAILED(d2d->CreateRoundedRectangleGeometry(
                   D2D1::RoundedRect(D2D1::RectF(x, y, x + w, y + h), rad, rad), &base))) {
        return;
    }
    ID2D1Geometry* cur = base;
    for (const GeoCut& cut : cuts) {
        ID2D1Geometry* cutGeo = nullptr;
        if (cut.kind == 0) {
            ID2D1EllipseGeometry* e = nullptr;
            if (FAILED(d2d->CreateEllipseGeometry(
                    D2D1::Ellipse(D2D1::Point2F(cut.cx, cut.cy), cut.rx, (std::max)(0.1f, cut.ry)), &e))) {
                continue;
            }
            cutGeo = e;
        } else {
            ID2D1RectangleGeometry* r = nullptr;
            if (FAILED(d2d->CreateRectangleGeometry(
                    D2D1::RectF(cut.cx - cut.rx, cut.cy - cut.ry, cut.cx + cut.rx, cut.cy + cut.ry), &r))) {
                continue;
            }
            cutGeo = r;
        }
        D2D1_MATRIX_3X2_F rot = D2D1::Matrix3x2F::Identity();
        if (std::fabs(cut.angle) > 0.001f) {
            D2D1_POINT_2F pivot = cut.pivot ? D2D1::Point2F(cut.px, cut.py) : D2D1::Point2F(cut.cx, cut.cy);
            rot = D2D1::Matrix3x2F::Rotation(cut.angle, pivot);
        }
        ID2D1PathGeometry* out = nullptr;
        ID2D1GeometrySink* sink = nullptr;
        if (SUCCEEDED(d2d->CreatePathGeometry(&out)) && SUCCEEDED(out->Open(&sink))) {
            if (SUCCEEDED(cur->CombineWithGeometry(cutGeo, D2D1_COMBINE_MODE_EXCLUDE, &rot, sink))) {
                sink->Close();
                sink->Release();
                cur->Release();
                cur = out;
            } else {
                sink->Release();
                out->Release();
            }
        } else {
            if (out) out->Release();
        }
        cutGeo->Release();
    }
    rt->FillGeometry(cur, br);
    cur->Release();
}

void Gfx::pushClip(float x, float y, float w, float h) {
    if (!rt) return;
    rt->PushAxisAlignedClip(D2D1::RectF(x, y, x + (std::max)(0.0f, w), y + (std::max)(0.0f, h)),
                            D2D1_ANTIALIAS_MODE_ALIASED);
}

void Gfx::popClip() {
    if (rt) rt->PopAxisAlignedClip();
}

// ---- 圆角裁剪：把毛玻璃底图裁进岛的形状 ----
void Gfx::pushRoundedClip(float x, float y, float w, float h, float r) {
    if (!rt || !d2d) return;
    ID2D1RoundedRectangleGeometry* geo = nullptr;
    D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(D2D1::RectF(x, y, x + w, y + h), r, r);
    if (FAILED(d2d->CreateRoundedRectangleGeometry(rr, &geo)) || !geo) return;
    if (!layer_) rt->CreateLayer(&layer_);
    D2D1_LAYER_PARAMETERS lp = D2D1::LayerParameters(
        D2D1::InfiniteRect(), geo, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    rt->PushLayer(lp, layer_);
    geo->Release();
}

void Gfx::popRoundedClip() {
    if (rt) rt->PopLayer();
}

ID2D1Bitmap* Gfx::bitmapFromPixels(const uint8_t* px, int w, int h) {
    if (!rt || !px || w <= 0 || h <= 0) return nullptr;
    D2D1_BITMAP_PROPERTIES bp = D2D1::BitmapProperties(
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), 96.0f, 96.0f);
    ID2D1Bitmap* bmp = nullptr;
    rt->CreateBitmap(D2D1::SizeU((UINT32)w, (UINT32)h), px, (UINT32)w * 4, bp, &bmp);
    return bmp;
}

ID2D1Bitmap* Gfx::bitmapFromPremulPixels(const uint8_t* px, int w, int h) {
    if (!rt || !px || w <= 0 || h <= 0) return nullptr;
    D2D1_BITMAP_PROPERTIES bp = D2D1::BitmapProperties(
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.0f, 96.0f);
    ID2D1Bitmap* bmp = nullptr;
    rt->CreateBitmap(D2D1::SizeU((UINT32)w, (UINT32)h), px, (UINT32)w * 4, bp, &bmp);
    return bmp;
}

ID2D1Bitmap* Gfx::bitmapFromFile(const std::wstring& path) {
    if (!wic || !rt || path.empty()) return nullptr;
    IWICBitmapDecoder* dec = nullptr;
    if (FAILED(wic->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnLoad,
                                             &dec)) || !dec)
        return nullptr;
    IWICBitmapFrameDecode* frame = nullptr;
    ID2D1Bitmap* out = nullptr;
    if (SUCCEEDED(dec->GetFrame(0, &frame)) && frame) {
        IWICFormatConverter* conv = nullptr;
        if (SUCCEEDED(wic->CreateFormatConverter(&conv)) && conv) {
            if (SUCCEEDED(conv->Initialize(frame, GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr,
                                           0.0, WICBitmapPaletteTypeCustom))) {
                rt->CreateBitmapFromWicBitmap(conv, nullptr, &out);
            }
            conv->Release();
        }
        frame->Release();
    }
    dec->Release();
    return out;
}

ID2D1Bitmap* Gfx::bitmapFromFileTinted(const std::wstring& path, unsigned rgb) {
    if (!wic || !rt || path.empty()) return nullptr;
    IWICBitmapDecoder* dec = nullptr;
    if (FAILED(wic->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnLoad,
                                             &dec)) || !dec)
        return nullptr;
    IWICBitmapFrameDecode* frame = nullptr;
    ID2D1Bitmap* out = nullptr;
    if (SUCCEEDED(dec->GetFrame(0, &frame)) && frame) {
        IWICFormatConverter* conv = nullptr;
        if (SUCCEEDED(wic->CreateFormatConverter(&conv)) && conv) {
            if (SUCCEEDED(conv->Initialize(frame, GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr,
                                           0.0, WICBitmapPaletteTypeCustom))) {
                UINT w = 0, h = 0;
                conv->GetSize(&w, &h);
                if (w > 0 && h > 0 && w <= 4096 && h <= 4096) {
                    const UINT stride = w * 4;
                    std::vector<uint8_t> px((size_t)stride * h);
                    if (SUCCEEDED(conv->CopyPixels(nullptr, stride, (UINT)px.size(), px.data()))) {
                        const float tr = ((rgb >> 16) & 0xFF) / 255.0f;
                        const float tg = ((rgb >> 8) & 0xFF) / 255.0f;
                        const float tb = (rgb & 0xFF) / 255.0f;
                        for (size_t i = 0; i + 3 < px.size(); i += 4) {
                            const unsigned a = px[i + 3];
                            const float af = (float)a / 255.0f;
                            px[i] = (uint8_t)(tb * af * 255.0f + 0.5f);
                            px[i + 1] = (uint8_t)(tg * af * 255.0f + 0.5f);
                            px[i + 2] = (uint8_t)(tr * af * 255.0f + 0.5f);
                            px[i + 3] = (uint8_t)a;
                        }
                        IWICBitmap* src = nullptr;
                        if (SUCCEEDED(wic->CreateBitmapFromMemory(w, h, GUID_WICPixelFormat32bppPBGRA, stride,
                                                                  (UINT)px.size(), px.data(), &src)) && src) {
                            rt->CreateBitmapFromWicBitmap(src, nullptr, &out);
                            src->Release();
                        }
                    }
                }
            }
            conv->Release();
        }
        frame->Release();
    }
    dec->Release();
    return out;
}


// ---- 图标位图：HICON → 32bppBGRA → PBGRA → D2D ----
ID2D1Bitmap* Gfx::iconBitmap(HICON ico, int size) {
    if (!ico || !wic || !rt || size <= 0) return nullptr;
    // 32bpp 图标（含我们自己从 png 造的）直接读源像素，保留 alpha；
    // DrawIconEx 走 GDI 会把透明区涂黑。
    ICONINFO ii{};
    if (GetIconInfo(ico, &ii)) {
        BITMAP bm{};
        if (ii.hbmColor && GetObject(ii.hbmColor, sizeof(bm), &bm) && bm.bmBits &&
            bm.bmBitsPixel == 32 && bm.bmWidth > 0 && bm.bmHeight > 0 &&
            bm.bmWidth <= 1024 && bm.bmHeight <= 1024) {
            const UINT w = (UINT)bm.bmWidth, h = (UINT)bm.bmHeight;
            IWICBitmap* src = nullptr;
            if (SUCCEEDED(wic->CreateBitmapFromMemory(w, h, GUID_WICPixelFormat32bppPBGRA, w * 4,
                                                      w * h * 4, (BYTE*)bm.bmBits, &src))) {
                IWICBitmapScaler* sc = nullptr;
                ID2D1Bitmap* out = nullptr;
                if (SUCCEEDED(wic->CreateBitmapScaler(&sc)) &&
                    SUCCEEDED(sc->Initialize(src, (UINT)size, (UINT)size,
                                             WICBitmapInterpolationModeFant))) {
                    rt->CreateBitmapFromWicBitmap(sc, nullptr, &out);
                }
                if (sc) sc->Release();
                src->Release();
                if (ii.hbmColor) DeleteObject(ii.hbmColor);
                if (ii.hbmMask) DeleteObject(ii.hbmMask);
                if (out) return out;
            }
        }
        if (ii.hbmColor) DeleteObject(ii.hbmColor);
        if (ii.hbmMask) DeleteObject(ii.hbmMask);
    }
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = size;
    bi.bmiHeader.biHeight = -size;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HDC dc = ::GetDC(nullptr);
    HBITMAP dib = ::CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    ::ReleaseDC(nullptr, dc);
    if (!dib || !bits) return nullptr;
    std::memset(bits, 0, (size_t)size * size * 4);
    HDC mdc = ::CreateCompatibleDC(nullptr);
    HGDIOBJ old = ::SelectObject(mdc, dib);
    ::DrawIconEx(mdc, 0, 0, ico, size, size, 0, nullptr, DI_NORMAL);
    ::SelectObject(mdc, old);
    ::DeleteDC(mdc);

    ID2D1Bitmap* out = nullptr;
    IWICBitmap* wb = nullptr;
    IWICFormatConverter* conv = nullptr;
    if (SUCCEEDED(wic->CreateBitmapFromHBITMAP(dib, nullptr, WICBitmapUseAlpha, &wb))) {
        if (SUCCEEDED(wic->CreateFormatConverter(&conv)) &&
            SUCCEEDED(conv->Initialize(wb, GUID_WICPixelFormat32bppPBGRA,
                                       WICBitmapDitherTypeNone, nullptr, 0.0,
                                       WICBitmapPaletteTypeCustom))) {
            rt->CreateBitmapFromWicBitmap(conv, nullptr, &out);
        }
    }
    if (conv) conv->Release();
    if (wb) wb->Release();
    ::DeleteObject(dib);
    return out;
}

void Gfx::drawBitmap(ID2D1Bitmap* bmp, float x, float y, float w, float h, float opacity) {
    if (!rt || !bmp) return;
    D2D1_RECT_F dst = D2D1::RectF(x, y, x + w, y + h);
    rt->DrawBitmap(bmp, dst, opacity, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR, nullptr);
}

// ============================ 任意路径（液态形状） ============================
void Gfx::fillGeo(ID2D1Geometry* g, Color c, float opacity) {
    if (!rt || !g) return;
    c.a = clampf(c.a * opacity, 0.0f, 1.0f);
    ID2D1SolidColorBrush* b = brush(c);
    if (b) rt->FillGeometry(g, b);
}

void Gfx::fillGeoGrad(ID2D1Geometry* g, float y0, float y1, Color top, float midPos, Color mid, Color bottom,
                      float opacity) {
    if (!rt || !g || y1 <= y0) return;
    D2D1_GRADIENT_STOP stops[3];
    auto mk = [&](Color c) { return D2D1::ColorF(c.r, c.g, c.b, clampf(c.a * opacity, 0.0f, 1.0f)); };
    UINT32 n = 2;
    stops[0].position = 0.0f;
    stops[0].color = mk(top);
    if (midPos >= 0.0f) {
        stops[1].position = clampf(midPos, 0.0f, 1.0f);
        stops[1].color = mk(mid);
        stops[2].position = 1.0f;
        stops[2].color = mk(bottom);
        n = 3;
    } else {
        stops[1].position = 1.0f;
        stops[1].color = mk(bottom);
    }
    ID2D1GradientStopCollection* col = nullptr;
    if (FAILED(rt->CreateGradientStopCollection(stops, n, D2D1_GAMMA_2_2, D2D1_EXTEND_MODE_CLAMP, &col))) return;
    ID2D1LinearGradientBrush* br = nullptr;
    D2D1_LINEAR_GRADIENT_BRUSH_PROPERTIES props;
    props.startPoint = D2D1::Point2F(0.0f, y0);
    props.endPoint = D2D1::Point2F(0.0f, y1);
    if (SUCCEEDED(rt->CreateLinearGradientBrush(props, col, &br))) {
        rt->FillGeometry(g, br);
        br->Release();
    }
    col->Release();
}

void Gfx::fillGeoLinGrad(ID2D1Geometry* g, float x0, float y0, float x1, float y1, Color c0, Color c1,
                         float opacity) {
    if (!rt || !g) return;
    if (std::fabs(x1 - x0) < 0.001f && std::fabs(y1 - y0) < 0.001f) {
        c0.a *= opacity;
        fillGeo(g, c0, 1.0f);
        return;
    }
    D2D1_GRADIENT_STOP stops[2];
    stops[0].position = 0.0f;
    stops[0].color = D2D1::ColorF(c0.r, c0.g, c0.b, clampf(c0.a * opacity, 0.0f, 1.0f));
    stops[1].position = 1.0f;
    stops[1].color = D2D1::ColorF(c1.r, c1.g, c1.b, clampf(c1.a * opacity, 0.0f, 1.0f));
    ID2D1GradientStopCollection* col = nullptr;
    if (FAILED(rt->CreateGradientStopCollection(stops, 2, D2D1_GAMMA_2_2, D2D1_EXTEND_MODE_CLAMP, &col))) return;
    ID2D1LinearGradientBrush* br = nullptr;
    D2D1_LINEAR_GRADIENT_BRUSH_PROPERTIES props;
    props.startPoint = D2D1::Point2F(x0, y0);
    props.endPoint = D2D1::Point2F(x1, y1);
    if (SUCCEEDED(rt->CreateLinearGradientBrush(props, col, &br))) {
        rt->FillGeometry(g, br);
        br->Release();
    }
    col->Release();
}

void Gfx::fillGeoBitmap(ID2D1Geometry* g, ID2D1Bitmap* bmp, float x0, float y0, float x1, float y1, float opacity) {
    if (!rt || !g || !bmp) return;
    D2D1_SIZE_F sz = bmp->GetSize();
    if (sz.width <= 0 || sz.height <= 0) return;
    D2D1_BITMAP_BRUSH_PROPERTIES bp = D2D1::BitmapBrushProperties(
        D2D1_EXTEND_MODE_CLAMP, D2D1_EXTEND_MODE_CLAMP, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
    ID2D1BitmapBrush* br = nullptr;
    if (FAILED(rt->CreateBitmapBrush(bmp, bp, D2D1::BrushProperties(), &br)) || !br) return;
    br->SetTransform(D2D1::Matrix3x2F::Scale((x1 - x0) / sz.width, (y1 - y0) / sz.height) *
                     D2D1::Matrix3x2F::Translation(x0, y0));
    br->SetOpacity(clampf(opacity, 0.0f, 1.0f));
    rt->FillGeometry(g, br);
    br->Release();
}

void Gfx::strokeGeo(ID2D1Geometry* g, float sw, Color c, float opacity) {
    if (!rt || !g) return;
    c.a = clampf(c.a * opacity, 0.0f, 1.0f);
    ID2D1SolidColorBrush* b = brush(c);
    if (b) rt->DrawGeometry(g, b, sw, rs_);
}

void Gfx::strokeGeoGrad(ID2D1Geometry* g, float y0, float y1, Color top, Color bottom, float sw, float opacity) {
    if (!rt || !g || y1 <= y0) return;
    D2D1_GRADIENT_STOP stops[2];
    stops[0].position = 0.0f;
    stops[0].color = D2D1::ColorF(top.r, top.g, top.b, clampf(top.a * opacity, 0.0f, 1.0f));
    stops[1].position = 1.0f;
    stops[1].color = D2D1::ColorF(bottom.r, bottom.g, bottom.b, clampf(bottom.a * opacity, 0.0f, 1.0f));
    ID2D1GradientStopCollection* col = nullptr;
    if (FAILED(rt->CreateGradientStopCollection(stops, 2, D2D1_GAMMA_2_2, D2D1_EXTEND_MODE_CLAMP, &col))) return;
    ID2D1LinearGradientBrush* br = nullptr;
    D2D1_LINEAR_GRADIENT_BRUSH_PROPERTIES props;
    props.startPoint = D2D1::Point2F(0.0f, y0);
    props.endPoint = D2D1::Point2F(0.0f, y1);
    if (SUCCEEDED(rt->CreateLinearGradientBrush(props, col, &br))) {
        rt->DrawGeometry(g, br, sw, rs_);
        br->Release();
    }
    col->Release();
}

void Gfx::strokeGeoRadial(ID2D1Geometry* g, float cx, float cy, float radius, Color inner, Color outer, float sw) {
    if (!rt || !g || radius <= 0.0f) return;
    D2D1_GRADIENT_STOP stops[2];
    stops[0].position = 0.0f;
    stops[0].color = D2D1::ColorF(inner.r, inner.g, inner.b, clampf(inner.a, 0.0f, 1.0f));
    stops[1].position = 1.0f;
    stops[1].color = D2D1::ColorF(outer.r, outer.g, outer.b, clampf(outer.a, 0.0f, 1.0f));
    ID2D1GradientStopCollection* col = nullptr;
    if (FAILED(rt->CreateGradientStopCollection(stops, 2, D2D1_GAMMA_2_2, D2D1_EXTEND_MODE_CLAMP, &col))) return;
    ID2D1RadialGradientBrush* br = nullptr;
    D2D1_RADIAL_GRADIENT_BRUSH_PROPERTIES props;
    props.center = D2D1::Point2F(cx, cy);
    props.gradientOriginOffset = D2D1::Point2F(0.0f, 0.0f);
    props.radiusX = radius;
    props.radiusY = radius;
    if (SUCCEEDED(rt->CreateRadialGradientBrush(props, col, &br))) {
        rt->DrawGeometry(g, br, sw, rs_);
        br->Release();
    }
    col->Release();
}

void Gfx::pushGeoClip(ID2D1Geometry* g) {
    if (!rt || !g) return;
    if (!geoLayer_) rt->CreateLayer(&geoLayer_);
    if (!geoLayer_) return;
    D2D1_LAYER_PARAMETERS lp = D2D1::LayerParameters(D2D1::InfiniteRect(), g, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    rt->PushLayer(lp, geoLayer_);
}

void Gfx::popGeoClip() {
    if (rt) rt->PopLayer();
}
