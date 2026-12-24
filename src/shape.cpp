// 液态形状几何（对齐原版 ui/shape.py）
#include "shape.h"

#include <d2d1helper.h>

#include <algorithm>

float smoothf(float t) {
    t = t < 0.0f ? 0.0f : (t > 1.0f ? 1.0f : t);
    return t * t * (3.0f - 2.0f * t);
}

static float lerpS(float a, float b, float t) { return a + (b - a) * t; }

Pt edgeMapPt(int edge, float line, float u, float v) {
    if (edge == EDGE_TOP) return Pt{u, line + v};
    if (edge == EDGE_BOTTOM) return Pt{u, line - v};
    if (edge == EDGE_LEFT) return Pt{line + v, u};
    return Pt{line - v, u};
}

void edgeCorners(int edge, bool out[4]) {
    // tl, tr, br, bl
    out[0] = out[1] = out[2] = out[3] = false;
    switch (edge) {
        case EDGE_TOP: out[0] = out[1] = true; break;
        case EDGE_BOTTOM: out[2] = out[3] = true; break;
        case EDGE_LEFT: out[0] = out[3] = true; break;
        case EDGE_RIGHT: out[1] = out[2] = true; break;
        default: break;
    }
}

static inline D2D1_POINT_2F P(float x, float y) { return D2D1::Point2F(x, y); }
static inline D2D1_POINT_2F P(Pt p) { return D2D1::Point2F(p.x, p.y); }

static void addCub(ID2D1GeometrySink* s, float c1x, float c1y, float c2x, float c2y, float px, float py) {
    s->AddBezier(D2D1::BezierSegment(P(c1x, c1y), P(c2x, c2y), P(px, py)));
}
static void addCub(ID2D1GeometrySink* s, Pt c1, Pt c2, Pt p) { addCub(s, c1.x, c1.y, c2.x, c2.y, p.x, p.y); }

ID2D1PathGeometry* makeBodyPath(ID2D1Factory* f, float x, float y, float w, float h, const float radii[4]) {
    if (!f || w <= 0 || h <= 0) return nullptr;
    float m = (std::min)(w, h) / 2.0f;
    float tl = std::clamp(radii[0], 0.0f, m), tr = std::clamp(radii[1], 0.0f, m);
    float br = std::clamp(radii[2], 0.0f, m), bl = std::clamp(radii[3], 0.0f, m);
    const float K = SHAPE_K;
    ID2D1PathGeometry* geo = nullptr;
    ID2D1GeometrySink* s = nullptr;
    if (FAILED(f->CreatePathGeometry(&geo))) return nullptr;
    if (FAILED(geo->Open(&s))) { geo->Release(); return nullptr; }
    s->SetFillMode(D2D1_FILL_MODE_WINDING);
    s->BeginFigure(P(x + tl, y), D2D1_FIGURE_BEGIN_FILLED);
    s->AddLine(P(x + w - tr, y));
    if (tr > 0.0f) addCub(s, x + w - tr + tr * K, y, x + w, y + tr - tr * K, x + w, y + tr);
    s->AddLine(P(x + w, y + h - br));
    if (br > 0.0f) addCub(s, x + w, y + h - br + br * K, x + w - br + br * K, y + h, x + w - br, y + h);
    s->AddLine(P(x + bl, y + h));
    if (bl > 0.0f) addCub(s, x + bl - bl * K, y + h, x, y + h - bl + bl * K, x, y + h - bl);
    s->AddLine(P(x, y + tl));
    if (tl > 0.0f) addCub(s, x, y + tl - tl * K, x + tl - tl * K, y, x + tl, y);
    s->EndFigure(D2D1_FIGURE_END_CLOSED);
    s->Close();
    s->Release();
    return geo;
}

ID2D1PathGeometry* makeAnchoredPath(ID2D1Factory* f, float x, float y, float w, float h, int edge, float fillet,
                                     float radius) {
    if (!f || w <= 0 || h <= 0) return nullptr;
    const float K = SHAPE_K;
    bool horiz = edge == EDGE_TOP || edge == EDGE_BOTTOM;
    float cx = x + w / 2.0f, cy = y + h / 2.0f;
    float c = horiz ? cx : cy;
    float half = (horiz ? w : h) / 2.0f;
    float depth = horiz ? h : w;
    float line;
    switch (edge) {
        case EDGE_TOP: line = y; break;
        case EDGE_BOTTOM: line = y + h; break;
        case EDGE_LEFT: line = x; break;
        default: line = x + w; break;
    }
    auto m = [&](float u, float v) { return edgeMapPt(edge, line, u, v); };
    float left = c - half, right = c + half;
    ID2D1PathGeometry* geo = nullptr;
    ID2D1GeometrySink* s = nullptr;
    if (FAILED(f->CreatePathGeometry(&geo))) return nullptr;
    if (FAILED(geo->Open(&s))) { geo->Release(); return nullptr; }
    s->SetFillMode(D2D1_FILL_MODE_WINDING);
    s->BeginFigure(P(m(left - fillet, -1.5f)), D2D1_FIGURE_BEGIN_FILLED);
    s->AddLine(P(m(right + fillet, -1.5f)));
    s->AddLine(P(m(right + fillet, 0.0f)));
    addCub(s, m(right + fillet * (1.0f - K), 0.0f), m(right, fillet * (1.0f - K)), m(right, fillet));
    s->AddLine(P(m(right, depth - radius)));
    addCub(s, m(right, depth - radius + radius * K), m(right - radius + radius * K, depth), m(right - radius, depth));
    s->AddLine(P(m(left + radius, depth)));
    addCub(s, m(left + radius - radius * K, depth), m(left, depth - radius + radius * K), m(left, depth - radius));
    s->AddLine(P(m(left, fillet)));
    addCub(s, m(left, fillet * (1.0f - K)), m(left - fillet * (1.0f - K), 0.0f), m(left - fillet, 0.0f));
    s->EndFigure(D2D1_FIGURE_END_CLOSED);
    s->Close();
    s->Release();
    return geo;
}

std::vector<Pt> bodyPoints(float x, float y, float w, float h, const float radii[4], float step) {
    float m = (std::min)(w, h) / 2.0f;
    float tl = std::clamp(radii[0], 0.0f, m), tr = std::clamp(radii[1], 0.0f, m);
    float br = std::clamp(radii[2], 0.0f, m), bl = std::clamp(radii[3], 0.0f, m);
    std::vector<Pt> pts;
    const float PI = 3.14159265358979f;
    auto line = [&](float x0, float y0, float x1, float y1) {
        int n = (std::max)(1, (int)(std::hypot(x1 - x0, y1 - y0) / step));
        for (int i = 0; i < n; ++i) {
            float t = (float)i / (float)n;
            pts.push_back(Pt{x0 + (x1 - x0) * t, y0 + (y1 - y0) * t});
        }
    };
    auto arc = [&](float cx, float cy, float r, float a0) {
        if (r <= 0.01f) { pts.push_back(Pt{cx, cy}); return; }
        int n = (std::max)(2, (int)(r * PI / 2.0f / step));
        for (int i = 0; i < n; ++i) {
            float a = a0 + (PI / 2.0f) * (float)i / (float)n;
            pts.push_back(Pt{cx + r * std::cos(a), cy + r * std::sin(a)});
        }
    };
    line(x + tl, y, x + w - tr, y);
    arc(x + w - tr, y + tr, tr, -PI / 2.0f);
    line(x + w, y + tr, x + w, y + h - br);
    arc(x + w - br, y + h - br, br, 0.0f);
    line(x + w - br, y + h, x + bl, y + h);
    arc(x + bl, y + h - bl, bl, PI / 2.0f);
    line(x, y + h - bl, x, y + tl);
    arc(x + tl, y + tl, tl, PI);
    return pts;
}

std::vector<Pt> deformPts(const std::vector<Pt>& pts, float cx, float cy, float vx, float vy, float halfExtent,
                          float wavePk, int waveEdge, double tt) {
    float speed = std::hypot(vx, vy);
    float amt = std::clamp(speed / 2600.0f, 0.0f, 1.0f);
    bool waveOn = wavePk > 0.0001f && waveEdge >= 0 && waveEdge <= 3;
    if (amt < 0.004f && !waveOn) return pts;
    float dx = 0.0f, dy = 0.0f;
    if (speed > 1e-3f) { dx = vx / speed; dy = vy / speed; }
    float lag = halfExtent * 0.6f * amt;
    float fx = 0.0f, fy = 0.0f;
    if (waveOn) {
        switch (waveEdge) {
            case EDGE_TOP: fx = 0; fy = 1; break;
            case EDGE_BOTTOM: fx = 0; fy = -1; break;
            case EDGE_LEFT: fx = 1; fy = 0; break;
            default: fx = -1; fy = 0; break;
        }
    }
    std::vector<Pt> out;
    out.reserve(pts.size());
    for (const Pt& p0 : pts) {
        float px = p0.x, py = p0.y;
        float rx = px - cx, ry = py - cy;
        float d = std::hypot(rx, ry);
        if (d == 0.0f) d = 1.0f;
        float nx = rx / d, ny = ry / d;
        if (amt >= 0.004f) {
            float s = nx * dx + ny * dy;
            float tf = (1.0f - s) * 0.5f;
            float along = rx * dx + ry * dy;
            float perpX = rx - along * dx, perpY = ry - along * dy;
            float squeeze = 1.0f - 0.38f * amt * std::pow(tf, 1.2f);
            float push = -lag * std::pow(tf, 1.6f) + lag * 0.12f * (1.0f - tf) * (1.0f - tf);
            px = cx + along * dx + perpX * squeeze + dx * push;
            py = cy + along * dy + perpY * squeeze + dy * push;
        }
        if (waveOn) {
            float wgt = (std::max)(0.0f, nx * fx + ny * fy);
            if (wgt >= 0.3f) {
                float u = (fx == 0.0f) ? px : py;
                float w = wavePk * 2.4f * wgt * wgt * (float)std::sin(u * 0.09f - (float)tt * 7.0f);
                px += nx * w;
                py += ny * w;
            }
        }
        out.push_back(Pt{px, py});
    }
    return out;
}

void pokePts(std::vector<Pt>& pts, float amp, int edge, float u0, float sig, float nearLine, float depth) {
    bool horiz = edge == EDGE_TOP || edge == EDGE_BOTTOM;
    float fax = 0.0f, fay = 0.0f;
    switch (edge) {
        case EDGE_TOP: fay = 1.0f; break;
        case EDGE_BOTTOM: fay = -1.0f; break;
        case EDGE_LEFT: fax = 1.0f; break;
        default: fax = -1.0f; break;
    }
    for (Pt& p : pts) {
        float v = std::fabs((horiz ? p.y : p.x) - nearLine);
        float wgt = std::clamp((v - depth * 0.3f) / (depth * 0.7f), 0.0f, 1.0f);
        if (wgt > 0.0f) {
            float d = ((horiz ? p.x : p.y) - u0) / sig;
            float g = std::exp(-0.5f * d * d);
            float disp = amp * wgt * wgt * (-g + 0.35f * (1.0f - g));
            p.x += fax * disp;
            p.y += fay * disp;
        }
    }
}

ID2D1PathGeometry* makePolyPath(ID2D1Factory* f, const std::vector<Pt>& pts) {
    if (!f) return nullptr;
    int n = (int)pts.size();
    if (n < 3) return nullptr;
    ID2D1PathGeometry* geo = nullptr;
    ID2D1GeometrySink* s = nullptr;
    if (FAILED(f->CreatePathGeometry(&geo))) return nullptr;
    if (FAILED(geo->Open(&s))) { geo->Release(); return nullptr; }
    s->SetFillMode(D2D1_FILL_MODE_WINDING);
    s->BeginFigure(P(pts[0]), D2D1_FIGURE_BEGIN_FILLED);
    for (int i = 0; i < n; ++i) {
        const Pt& p0 = pts[(i - 1 + n) % n];
        const Pt& p1 = pts[i];
        const Pt& p2 = pts[(i + 1) % n];
        const Pt& p3 = pts[(i + 2) % n];
        Pt c1{p1.x + (p2.x - p0.x) / 6.0f, p1.y + (p2.y - p0.y) / 6.0f};
        Pt c2{p2.x - (p3.x - p1.x) / 6.0f, p2.y - (p3.y - p1.y) / 6.0f};
        addCub(s, c1, c2, p2);
    }
    s->EndFigure(D2D1_FIGURE_END_CLOSED);
    s->Close();
    s->Release();
    return geo;
}

ID2D1PathGeometry* makeNeckPath(ID2D1Factory* f, int edge, float line, float c, float length, float gap, float t,
                                float strength, float fillet, float corner) {
    if (!f || strength <= 0.01f) return nullptr;
    const float K = SHAPE_K;
    auto m = [&](float u, float v) { return edgeMapPt(edge, line, u, v); };
    float half = length / 2.0f;
    float tc = std::clamp(t, 0.0f, 1.0f);
    float ts = std::sqrt(tc);
    float wz = lerpS(half, (std::max)(2.5f, (std::min)(7.0f, length * 0.035f)), ts);
    wz = lerpS(1.0f, wz, strength);
    float fe = lerpS(fillet, fillet * 0.75f, tc) * strength;
    float fb = fillet * smoothf(tc * 3.0f) * strength;
    float e = wz + fe;
    float b = (std::min)(wz + fb, (std::max)(wz, half - corner * 0.5f));
    float ov = (std::max)((std::min)(8.0f, corner + 3.0f), fillet * (1.0f - tc));
    float ym = (std::max)(gap * 0.5f, fe);
    float yb = gap + 0.5f;

    struct Seg { Pt c1, c2, p3; };
    struct Side { Seg segs[2]; int n = 0; Pt end; };
    auto side = [&](float sg) {
        Side out;
        out.segs[out.n++] = Seg{m(c + sg * (wz + (e - wz) * (1.0f - K)), 0.0f), m(c + sg * wz, ym * (1.0f - K)),
                                m(c + sg * wz, ym)};
        if (yb > ym + 0.5f) {
            out.segs[out.n++] = Seg{m(c + sg * wz, ym + (yb - ym) * K), m(c + sg * (b - (b - wz) * K), yb),
                                    m(c + sg * b, yb)};
            out.end = m(c + sg * b, gap + ov);
        } else {
            out.end = m(c + sg * wz, gap + ov);
        }
        return out;
    };
    Side rs = side(1.0f), ls = side(-1.0f);

    ID2D1PathGeometry* geo = nullptr;
    ID2D1GeometrySink* s = nullptr;
    if (FAILED(f->CreatePathGeometry(&geo))) return nullptr;
    if (FAILED(geo->Open(&s))) { geo->Release(); return nullptr; }
    s->SetFillMode(D2D1_FILL_MODE_WINDING);
    s->BeginFigure(P(m(c - e, -1.5f)), D2D1_FIGURE_BEGIN_FILLED);
    s->AddLine(P(m(c + e, -1.5f)));
    s->AddLine(P(m(c + e, 0.0f)));
    for (int i = 0; i < rs.n; ++i) addCub(s, rs.segs[i].c1, rs.segs[i].c2, rs.segs[i].p3);
    s->AddLine(P(rs.end));
    s->AddLine(P(ls.end));
    Pt ptsL[2];
    ptsL[0] = m(c - e, 0.0f);
    for (int i = 0; i < ls.n; ++i) ptsL[i + 1] = ls.segs[i].p3;
    s->AddLine(P(ls.segs[ls.n - 1].p3));
    for (int i = ls.n - 1; i >= 0; --i) addCub(s, ls.segs[i].c2, ls.segs[i].c1, ptsL[i]);
    s->EndFigure(D2D1_FIGURE_END_CLOSED);
    s->Close();
    s->Release();
    return geo;
}

ID2D1PathGeometry* makeDripPath(ID2D1Factory* f, int edge, float line, float c, float r) {
    if (!f || r <= 0.4f) return nullptr;
    const float K = SHAPE_K;
    auto m = [&](float u, float v) { return edgeMapPt(edge, line, u, v); };
    float fr = r * 0.8f;
    ID2D1PathGeometry* geo = nullptr;
    ID2D1GeometrySink* s = nullptr;
    if (FAILED(f->CreatePathGeometry(&geo))) return nullptr;
    if (FAILED(geo->Open(&s))) { geo->Release(); return nullptr; }
    s->SetFillMode(D2D1_FILL_MODE_WINDING);
    s->BeginFigure(P(m(c - r - fr, -1.5f)), D2D1_FIGURE_BEGIN_FILLED);
    s->AddLine(P(m(c + r + fr, -1.5f)));
    s->AddLine(P(m(c + r + fr, 0.0f)));
    addCub(s, m(c + r + fr * (1.0f - K), 0.0f), m(c + r, fr * (1.0f - K)), m(c + r, fr * 0.9f));
    addCub(s, m(c + r, fr + r * 0.9f), m(c - r, fr + r * 0.9f), m(c - r, fr * 0.9f));
    addCub(s, m(c - r, fr * (1.0f - K)), m(c - r - fr * (1.0f - K), 0.0f), m(c - r - fr, 0.0f));
    s->EndFigure(D2D1_FIGURE_END_CLOSED);
    s->Close();
    s->Release();
    return geo;
}

ID2D1PathGeometry* geoUnion(ID2D1Factory* f, ID2D1Geometry* a, ID2D1Geometry* b) {
    if (!f || !a || !b) return nullptr;
    ID2D1PathGeometry* out = nullptr;
    ID2D1GeometrySink* sink = nullptr;
    if (FAILED(f->CreatePathGeometry(&out))) return nullptr;
    if (FAILED(out->Open(&sink))) { out->Release(); return nullptr; }
    HRESULT hr = a->CombineWithGeometry(b, D2D1_COMBINE_MODE_UNION, nullptr, sink);
    sink->Close();
    sink->Release();
    if (FAILED(hr)) { out->Release(); return nullptr; }
    return out;
}