#pragma once
#include <windows.h>
#include <d2d1.h>

#include <functional>
#include <string>
#include <vector>

#include "config.h"
#include "dock_edit.h"
#include "gfx.h"
#include "hint_window.h"

// 桌面 Dock 栏（Win32 分层窗口 + Direct2D 离屏渲染）
struct DockItem {
    std::wstring name;
    std::wstring path;
    std::wstring exe;
    std::string sysKey;
    int launchIdx = -1;
    bool folder = false;
    HICON ico = nullptr;
    ID2D1Bitmap* bmp = nullptr;
    float bounceT = 0.f;
};

// 拖动时的跟随虚影：半透明图标跟着光标走，拖出 Dock 时显示「松手移除」
class DockGhost {
public:
    bool create();
    void destroy();
    void setContent(HICON ico, const std::wstring& name) {
        name_ = name;
        ico_ = ico;
        if (bmp_) { bmp_->Release(); bmp_ = nullptr; }
        dirty_ = true;
    }
    void place(POINT screenPt, bool removeMode, float dpi);
    void hide();
    HWND hwnd() const { return hwnd_; }

private:
    static LRESULT CALLBACK wndProc(HWND, UINT, WPARAM, LPARAM);
    void paint();

    HWND hwnd_ = nullptr;
    Gfx gfx_;
    ID2D1Bitmap* bmp_ = nullptr;
    HICON ico_ = nullptr;
    std::wstring name_;
    bool remove_ = false;
    bool shown_ = false;
    bool dirty_ = true;
    float dpi_ = 1.f;
    int px_ = 0, py_ = 0;
};

class Dock;

class DockDropTarget : public IDropTarget {
public:
    explicit DockDropTarget(Dock* dock) : dock_(dock) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override;
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&ref_); }
    ULONG STDMETHODCALLTYPE Release() override {
        LONG v = InterlockedDecrement(&ref_);
        if (v == 0) delete this;
        return (ULONG)v;
    }
    HRESULT STDMETHODCALLTYPE DragEnter(IDataObject* data, DWORD keys, POINTL pt, DWORD* effect) override;
    HRESULT STDMETHODCALLTYPE DragOver(DWORD keys, POINTL pt, DWORD* effect) override;
    HRESULT STDMETHODCALLTYPE DragLeave() override;
    HRESULT STDMETHODCALLTYPE Drop(IDataObject* data, DWORD keys, POINTL pt, DWORD* effect) override;

private:
    LONG ref_ = 1;
    Dock* dock_ = nullptr;
    bool ok_ = false;
};

class Dock {
public:
    bool create(Config* cfg);
    void destroy();
    void reload();
    void setOnSettings(std::function<void()> f) { onSettings_ = std::move(f); }
    void setOnOpenLaunch(std::function<void()> f) { onOpenLaunch_ = std::move(f); }
    void openLauncherEdit(int launchIdx);
    void setIslandExpanded(bool on);

    HWND hwnd() const { return hwnd_; }
    std::wstring diagSummary() const;

private:
    friend class DockDropTarget;
    static LRESULT CALLBACK wndProc(HWND, UINT, WPARAM, LPARAM);
    LRESULT handle(UINT msg, WPARAM wp, LPARAM lp);

    void buildItems();
    void layoutBases();
    void releaseItems();
    void applyWindowMode();
    void position();
    void computeWave();
    void paint();
    void wake();
    void tick();
    void moveCursorTo(POINT pt);
    RECT hitBand() const;
    int hitIcon(POINT pt) const;
    void launch(int idx);
    void showMenu(POINT screenPt);
    void pollAutoHide();
    void pollFullscreen();
    void setFullscreenHidden(bool hidden);
    void commitOrder();
    void removeItem(int idx);
    void refreshRunning();
    void dropPaths(const std::vector<std::wstring>& paths, float axis);
    void showTip(const std::wstring& text);
    void emptyRecycle();
    void dropEnter(const std::vector<std::wstring>& paths, float axis);
    void dropHover(float axis);
    void dropLeave();
    void dropCommit(const std::vector<std::wstring>& paths, float axis);
    int computeDropSlot(float axis) const;
    float dropAxisFromScreen(POINTL pt) const;
    bool isRunning(const std::wstring& exe) const;

    // 配置读取
    bool enabled() const { return !cfg_ || cfg_->root.boolOr("dock.enabled", false); }
    std::string edge() const {
        std::string e = cfg_ ? cfg_->root.strOr("dock.edge", "bottom") : "bottom";
        return (e == "left" || e == "right" || e == "top") ? e : "bottom";
    }
    bool vertical() const { return edge() == "left" || edge() == "right"; }
    std::string zMode() const {
        std::string z = cfg_ ? cfg_->root.strOr("dock.z_mode", "normal") : "normal";
        return (z == "top" || z == "bottom") ? z : "normal";
    }
    bool autoHide() const { return cfg_ && cfg_->root.boolOr("dock.auto_hide", false); }
    std::string bgStyle() const {
        std::string s = cfg_ ? cfg_->root.strOr("dock.bg_style", "glass") : "glass";
        return (s == "glass" || s == "solid" || s == "pill" || s == "shelf" || s == "none") ? s
                                                                                        : "glass";
    }
    float bgOpacity() const {
        double v = cfg_ ? cfg_->root.numOr("dock.bg_opacity", 72) : 72;
        return (float)(clampf((float)v / 100.f, 0.f, 1.f));
    }
    float cornerRadius() const {
        return (float)(cfg_ ? cfg_->root.numOr("dock.corner_radius", 16) : 16);
    }
    bool showBorder() const { return !cfg_ || cfg_->root.boolOr("dock.show_border", true); }
    float iconSize() const {
        return (float)(cfg_ ? cfg_->root.numOr("dock.icon_size", 46) : 46);
    }
    float iconGap() const { return (float)(cfg_ ? cfg_->root.numOr("dock.icon_gap", 14) : 14); }
    float maxScale() const { return (float)(cfg_ ? cfg_->root.numOr("dock.zoom_scale", 2.0) : 2.0); }
    float edgeMargin() const {
        return (float)(cfg_ ? cfg_->root.numOr("dock.edge_margin", 6) : 6);
    }
    double offset() const {
        double o = cfg_ ? cfg_->root.numOr("dock.offset", 0.5) : 0.5;
        return clampf((float)o, 0.f, 1.f);
    }
    bool showReflection() const {
        if (vertical()) return false;  // 原版：侧边 Dock 不做倒影
        return !cfg_ || cfg_->root.boolOr("dock.show_reflection", true);
    }
    bool showLabel() const { return !cfg_ || cfg_->root.boolOr("dock.hover_label", true); }
    bool showDot() const { return !cfg_ || cfg_->root.boolOr("dock.show_running_dot", true); }
    // 主题
    bool darkTheme() const;

    static constexpr float PAD = 12.f;
    static constexpr float REFLECT = 0.34f;
    static constexpr float LABEL_H = 30.f;

    Config* cfg_ = nullptr;
    HWND hwnd_ = nullptr;
    Gfx gfx_;
    std::vector<DockItem> items_;

    float baseX_[64]{}, baseY_[64]{}, scales_[64]{};
    float curX_[64]{}, curY_[64]{}, curW_[64]{};
    RECT shelf_{};
    bool vertical_ = false;
    float w_ = 0, h_ = 0, dpi_ = 1.f;

    float cursorAxis_ = -1.f;
    float smoothAxis_ = -1.f;
    float axisVel_ = 0.f;
    float mag_ = 0.f, magTarget_ = 0.f, magVel_ = 0.f;
    int hover_ = -1;
    bool inBand_ = false;
    bool cursorTracked_ = false;
    bool autoHidden_ = false;
    DWORD leaveTick_ = 0;
    // 全屏隐藏（跟随 island.hide_fullscreen，与岛同步去抖 120ms 探测 + 250ms 确认）
    bool fsHidden_ = false;
    int fsProbe_ = -1;
    ULONGLONG fsProbeSince_ = 0;
    ULONGLONG lastFsMs_ = 0;

    // 拖动重排
    bool pressed_ = false, dragging_ = false, dragOut_ = false;
    int pressIdx_ = -1, dragIdx_ = -1;
    POINT pressScreen_{};
    DockGhost ghost_;
    DockEdit edit_;
    HintWindow tip_;
    DockDropTarget* dropTarget_ = nullptr;
    bool dropActive_ = false;
    int dropSlot_ = -1;
    bool islandExpanded_ = false;
    bool menuOpen_ = false;
    std::vector<std::wstring> runningExes_;
    ULONGLONG runPollMs_ = 0;

    // 让位动画：图标从旧基准位平滑滑到新基准位
    float animX_[64]{}, animY_[64]{};
    bool animInit_ = false;

    bool painting_ = false;
    bool dirty_ = true;
    UINT_PTR animTimer_ = 0;
    UINT_PTR hideTimer_ = 0;

    std::function<void()> onSettings_;
    std::function<void()> onOpenLaunch_;
};

