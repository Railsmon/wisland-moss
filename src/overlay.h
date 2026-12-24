#pragma once
#include <windows.h>

#include <functional>
#include <string>
#include <vector>

#include "gfx.h"

struct Config;

// 实时字幕悬浮窗（置顶字幕）：对齐原版 ui/subtitle_overlay.py
// 独立无边框置顶透明分层窗口，居中显示日语原文 + 中文译文；可拖动并记忆位置，锁定后鼠标穿透。
class SubtitleOverlay {
public:
    std::function<void()> onOpenSettings;

    SubtitleOverlay() = default;
    ~SubtitleOverlay();

    bool create(Config* cfg);
    void destroy();
    bool created() const { return hwnd_ != nullptr; }

    void setRunning(bool on);
    void setJp(const std::wstring& jp, bool clearZh = false);
    void setZh(const std::wstring& zh);
    void clear();

    void applyCfg();      // 重读配置并立即套用（运行中立刻生效）
    void refreshNow();    // live 重载后同步一次
    void preview();       // 设置页调整样式时用示例字幕实时预览
    void resetPosition(); // 恢复默认底部居中

private:
    struct OvLine {
        std::wstring text;
        float px = 30.0f;
        int weight = 600;
        float w = 0.0f;
        float lh = 0.0f;
        float gapBefore = 0.0f;
        bool main = false;
    };

    static LRESULT CALLBACK proc(HWND, UINT, WPARAM, LPARAM);
    LRESULT handle(UINT msg, WPARAM wp, LPARAM lp);

    void readCfg();
    float dpiScale() const;
    void loadAnchorFromCfg();
    void defaultAnchor(float& cx, float& by) const;
    void buildLines(const std::wstring& text, float px, int weight, bool main, float maxW, bool smart,
                    std::vector<std::wstring>& out) const;
    void relayout();
    void paint();
    void sync();
    void applyClickThrough();
    void moveTo(float xLogical, float yLogical, bool save);
    void showMenu(POINT screenPt);
    void setEnabled(bool on);
    void toggleClickThrough();
    bool shouldShow() const;

    Config* cfg_ = nullptr;
    HWND hwnd_ = nullptr;
    Gfx gfx_;
    bool gfxReady_ = false;

    // 配置快照
    bool enabled_ = true;
    std::wstring fontFamily_ = L"Microsoft YaHei UI";
    int fontSize_ = 30;
    unsigned fillRgb_ = 0xFFFFFF;
    unsigned outlineRgb_ = 0x000000;
    int outlineWidth_ = 3;
    bool showJp_ = true;
    bool smartSplit_ = true;
    bool clickThrough_ = false;

    // 运行状态
    bool running_ = false;
    bool previewOn_ = false;
    std::wstring jp_, zh_;
    std::wstring pvJp_ = L"ちょっと待って、これは一体どういうことですか？最初から最後まで、ちゃんと確認しよう。";
    std::wstring pvZh_ = L"等一下，这到底是怎么回事？我们得把整件事从头到尾仔细检查一遍，不能再这样糊里糊涂地下去了。";

    // 版面（逻辑像素，相对窗口）
    std::vector<OvLine> lines_;
    float padX_ = 24.0f, padY_ = 10.0f;
    float wLogical_ = 200.0f, hLogical_ = 70.0f;
    float winX_ = 0.0f, winY_ = 0.0f;  // 逻辑像素窗口左上角

    // 位置锚点（逻辑像素）：中心 X / 底边 Y
    bool hasAnchor_ = false;
    float anchorCx_ = 0.0f, anchorBy_ = 0.0f;

    // 拖动
    bool dragging_ = false;
    float dragOffX_ = 0.0f, dragOffY_ = 0.0f;
    bool shown_ = false;
};