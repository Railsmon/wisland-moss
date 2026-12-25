#pragma once
#include <windows.h>

#include <functional>
#include <string>
#include <vector>

#include "gfx.h"

struct StyledMenuItem {
    std::wstring text;
    bool disabled = false;
    bool separator = false;
    std::function<void()> action;
    std::vector<StyledMenuItem> submenu;  // 非空 = 子菜单（对齐 QMenu.addMenu）
};

// 对齐原版 ui/pages/system.py styled_menu() + theme.menu_qss() 的自绘弹出菜单：
// 圆角 14、内边距 6、条目高 30、圆角 9 的悬停底、固定勾选列、13px 字体，
// 独立分层窗口，显示在原版 btn.mapToGlobal(0, height+4) 的位置。
class StyledMenu {
public:
    static StyledMenu& instance();

    bool open(HWND owner, std::vector<StyledMenuItem> items, int screenX, int screenY);
    void close();
    bool isOpen() const;

private:
    StyledMenu();
    StyledMenu(const StyledMenu&) = delete;
    StyledMenu& operator=(const StyledMenu&) = delete;

    static LRESULT CALLBACK wndProc(HWND h, UINT msg, WPARAM wp, LPARAM lp);
    LRESULT handle(UINT msg, WPARAM wp, LPARAM lp);
    void ensureWindow(HWND owner);
    void ensureGfx();
    void computeLayout();
    void render();
    int hitItem(float xDip, float yDip) const;
    int hitMain(float xDip, float yDip) const;
    int hitSub(float xDip, float yDip) const;
    float mainX() const;
    float subX() const;
    void prepareMain();
    void openSub(int idx);
    void closeSub();
    void layoutWindow();

    HWND hwnd_ = nullptr;
    HWND owner_ = nullptr;
    Gfx gfx_;
    bool gfxInited_ = false;
    HDC memDC_ = nullptr;
    HBITMAP dib_ = nullptr;
    void* dibBits_ = nullptr;
    int dibW_ = 0, dibH_ = 0;
    int winW_ = 0, winH_ = 0;
    float scale_ = 1.0f;

    std::vector<StyledMenuItem> items_;
    std::vector<std::wstring> names_;
    std::vector<bool> checked_;
    std::vector<float> itemY_;
    std::vector<float> itemH_;
    float bodyW_ = 0, bodyH_ = 0;
    float contentH_ = 0;
    float scroll_ = 0;
    bool scrollable_ = false;
    int hover_ = -1;
    bool pressed_ = false;
    bool pressedSub_ = false;
    bool closing_ = false;
    float lastMouseX_ = 0, lastMouseY_ = 0;

    // ---- 子菜单（同一分层窗口内绘制第二块面板，捕获与命中都归本窗口） ----
    std::vector<StyledMenuItem> subItems_;
    std::vector<std::wstring> subNames_;
    std::vector<bool> subChecked_;
    std::vector<float> subYs_, subHs_;
    float subW_ = 0, subH_ = 0, subContentH_ = 0;
    int activeSub_ = -1;
    int hoverSub_ = -1;
    bool subLeft_ = false;
    int bodyScreenX_ = 0, bodyScreenY_ = 0;
    RECT work_{0, 0, 1920, 1080};
};

inline StyledMenu& styledMenu() { return StyledMenu::instance(); }

// 下拉菜单打开期间为 true：灵动岛毛玻璃采样应暂停，避免把位于岛体上方的菜单截进底图
bool styledMenuCaptureBlocked();