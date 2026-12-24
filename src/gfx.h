#pragma once
#include <windows.h>
#include <d2d1.h>
#include <dwrite.h>
#include <wincodec.h>

#include <string>
#include <unordered_map>
#include <vector>

struct Color {
    float r = 0, g = 0, b = 0, a = 1;
};

inline float clampf(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }

// 0xRRGGBB + alpha
inline Color rgba(unsigned rgb, float a = 1.0f) {
    Color c;
    c.r = ((rgb >> 16) & 0xFF) / 255.0f;
    c.g = ((rgb >> 8) & 0xFF) / 255.0f;
    c.b = (rgb & 0xFF) / 255.0f;
    c.a = a;
    return c;
}

inline Color white(float a = 1.0f) { return rgba(0xFFFFFF, a); }

// 几何裁剪描述（用于把圆角矩形挖成月牙 / 眯眼等形状）
struct GeoCut {
    int kind = 0;               // 0 = 椭圆，1 = 矩形
    float cx = 0, cy = 0;       // 椭圆心 / 矩形中心
    float rx = 0, ry = 0;       // 椭圆半径 / 矩形半宽半高
    float angle = 0;            // 旋转角度（度）
    float px = 0, py = 0;       // 旋转支点（默认取中心）
    bool pivot = false;
};

struct Gfx {
    ID2D1Factory* d2d = nullptr;
    IDWriteFactory* dw = nullptr;
    IWICImagingFactory* wic = nullptr;
    ID2D1RenderTarget* rt = nullptr;
    IWICBitmap* target = nullptr;

    int w = 0, h = 0;
    float dpi = 1.0f;          // 逻辑 → 物理的缩放
    std::vector<uint8_t> pixels;  // 预留：外部分层窗口合成用

    bool init();
    void shutdown();
    // 切换界面字体族（悬浮字幕可配置字体）；改变时清空文字格式缓存
    void setFamily(const std::wstring& f);

    bool beginFrame(int width, int height, float dpiScale);
    void endFrame();
    bool readPixels(std::vector<uint8_t>& out, int& stride);
    // 直接拷到外部缓冲（分层窗口 DIB），省去中间 vector 的分配与两次整窗拷贝
    bool copyTo(void* dst, int dstStride) const;

    // ---- 绘制 ----
    void fillRounded(float x, float y, float w, float h, float r, Color c);
    // 圆角矩形内的纵向渐变填充 / 描边（玻璃光泽与描边）
    void fillRoundedGrad(float x, float y, float w, float h, float r, Color top, Color bottom);
    void fillRoundedGrad3(float x, float y, float w, float h, float r, Color top, float midPos, Color mid, Color bottom);
    // 圆角矩形内的横向渐变填充（沿 gx0→gx1 取色，可让填充宽度变化时渐变仍按整条轨道分布）
    void fillRoundedHGrad(float x, float y, float w, float h, float r, Color left, Color right, float gx0, float gx1);
    // 圆角矩形内任意方向线性渐变（对齐原版 pill_brush 的左上→右下渐变）
    void fillRoundedLinGrad(float x, float y, float w, float h, float r, float x0, float y0, float x1, float y1,
                            Color c0, Color c1);
    // 矩形横向线性渐变（gx0→gx1），用于进度条等按轨道范围取色的填充
    void fillRectHGrad(float x, float y, float w, float h, float gx0, float gx1, Color left, Color right);
    void fillRectHGrad3(float x, float y, float w, float h, float gx0, float gx1, Color left, float midPos,
                        Color mid, Color right);
    void strokeRoundedGrad(float x, float y, float w, float h, float r, float sw, Color top, Color bottom);
    void strokeRounded(float x, float y, float w, float h, float r, float sw, Color c);
    void fillRect(float x, float y, float w, float h, Color c);
    void fillCircle(float cx, float cy, float r, Color c);
    void fillEllipse(float cx, float cy, float rx, float ry, Color c);
    // 径向渐变柔光（中心 inner → 半径 gr 处 outer），裁剪在 rx/ry 的椭圆内；gdx/gdy 为渐变中心相对椭圆中心的偏移
    void fillGlow(float cx, float cy, float rx, float ry, float gr, Color inner, Color outer, float gdx = 0, float gdy = 0);
    void strokeCircle(float cx, float cy, float r, float sw, Color c);
    void ring(float cx, float cy, float r, float sw, float pct, Color c);
    void polyline(const std::vector<D2D1_POINT_2F>& pts, float sw, Color c);
    void strokePath(const std::vector<D2D1_POINT_2F>& pts, float sw, Color c, bool closed = false);
    void fillQuadClosed(D2D1_POINT_2F p0, D2D1_POINT_2F pc, D2D1_POINT_2F p1, Color c);
    void fillPolygon(const std::vector<D2D1_POINT_2F>& pts, Color c);
    // 多边形纵向渐变填充（折线面积图：顶部 alpha 渐隐到底部 0）
    void fillPolygonGrad(const std::vector<D2D1_POINT_2F>& pts, float y0, float y1, Color top, Color bottom);
    void fillHeart(float cx, float cy, float size, Color c);
    void fillSparkle(float cx, float cy, float r, Color c);
    void fillRoundedMinus(float x, float y, float w, float h, float rad,
                          const std::vector<GeoCut>& cuts, Color c);
    void xform(const D2D1_MATRIX_3X2_F& m);
    void xformReset();

    // ---- 任意路径（液态形状）填充 / 描边 ----
    void fillGeo(ID2D1Geometry* g, Color c, float opacity = 1.0f);
    // 纵向线性渐变（y0 顶部 → y1 底部；midPos<0 表示两段渐变）
    void fillGeoGrad(ID2D1Geometry* g, float y0, float y1, Color top, float midPos, Color mid, Color bottom,
                     float opacity = 1.0f);
    // 任意两点线性渐变填充（玻璃色调 tint → tint2 对角渐变）
    void fillGeoLinGrad(ID2D1Geometry* g, float x0, float y0, float x1, float y1, Color c0, Color c1,
                        float opacity = 1.0f);
    // 位图刷子填充（毛玻璃底图铺进形状），把位图缩放到 (x0,y0)-(x1,y1)
    void fillGeoBitmap(ID2D1Geometry* g, ID2D1Bitmap* bmp, float x0, float y0, float x1, float y1, float opacity = 1.0f);
    void strokeGeo(ID2D1Geometry* g, float sw, Color c, float opacity = 1.0f);
    void strokeGeoGrad(ID2D1Geometry* g, float y0, float y1, Color top, Color bottom, float sw, float opacity = 1.0f);
    void strokeGeoRadial(ID2D1Geometry* g, float cx, float cy, float radius, Color inner, Color outer, float sw);
    void pushGeoClip(ID2D1Geometry* g);
    void popGeoClip();

    // 矩形裁剪（滚动区）
    void pushClip(float x, float y, float w, float h);
    void popClip();
    // 圆角裁剪（毛玻璃底图贴进岛形状）
    void pushRoundedClip(float x, float y, float w, float h, float r);
    void popRoundedClip();
    // 帧中快照当前 WIC 后缓冲（用于烘焙静态玻璃/阴影层），完成后继续当前帧绘制
    bool snapshotPixels(std::vector<uint8_t>& out);
    // 预乘 alpha 像素 → 位图（缓存烘焙层叠回帧内）
    ID2D1Bitmap* bitmapFromPremulPixels(const uint8_t* px, int w, int h);
    // 原始 BGRA 像素 → 位图（背景模糊图）
    ID2D1Bitmap* bitmapFromPixels(const uint8_t* px, int w, int h);
    // 从磁盘图片（PNG/JPG/BMP/ICO 经 WIC 解码）创建位图（自定义导航图标用），失败返回 nullptr
    ID2D1Bitmap* bitmapFromFile(const std::wstring& path);
    // 读取图片并按原版 nav.py 的 SourceIn 方式着色：保留原图 alpha 轮廓，RGB 替换为 tint（0xRRGGBB）
    ID2D1Bitmap* bitmapFromFileTinted(const std::wstring& path, unsigned rgb);

    // 文字：align 0=左 1=中 2=右；valign 0=上 1=中 2=下；wrap=自动换行
    void text(const std::wstring& s, float x, float y, float w, float h, float px, int weight,
              Color c, int align = 0, int valign = 0, bool wrap = false);
    float textWidth(const std::wstring& s, float px, int weight) const;
    // Segoe Fluent Icons / Segoe MDL2 Assets 图标字形（与原版 ui/theme.py G.* 码位一致），以 (cx,cy) 为中心
    void icon(const std::wstring& glyph, float cx, float cy, float px, Color c);
    // 指定字体族的图标字形（原版 weather_glyph 使用 Segoe UI Symbol 等非图标字体）
    void iconIn(const std::wstring& family, const std::wstring& glyph, float cx, float cy, float px, Color c);

    // ---- 图标（Dock 用）----
    ID2D1Bitmap* iconBitmap(HICON ico, int size);
    void drawBitmap(ID2D1Bitmap* bmp, float x, float y, float w, float h, float opacity = 1.0f);

private:
    ID2D1SolidColorBrush* brush(Color c);
    IDWriteTextFormat* format(float px, int weight, int align, int valign, bool wrap) const;

    ID2D1StrokeStyle* rs_ = nullptr;
    ID2D1Layer* layer_ = nullptr;
    // 字体族：与原版 theme.py 相同的候选顺序（注册表检测已安装字体）
    std::wstring uiFamily_ = L"Microsoft YaHei UI";
    std::wstring iconFamily_ = L"Segoe MDL2 Assets";
    ID2D1Layer* geoLayer_ = nullptr;
    std::unordered_map<unsigned, ID2D1SolidColorBrush*> brushes_;
    mutable std::unordered_map<unsigned long long, IDWriteTextFormat*> formats_;
};


