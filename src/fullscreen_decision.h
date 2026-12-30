#pragma once
// 全屏前台判定的纯逻辑部分（不调用 Win32，便于自动化测试）。
#include <windows.h>

struct WislandFullscreenTraits {
    bool self = false;          // 前台窗口属于灵动moss 自身
    bool desktopOrShell = false; // 桌面/任务栏/Shell 顶层窗口
    bool visible = true;
    bool minimized = false;
    bool shellClass = false;     // Progman/WorkerW/Shell_TrayWnd 等
    bool transientClass = false; // Alt+Tab/任务视图/开始菜单等过渡窗口
    bool noActivate = false;     // WS_EX_NOACTIVATE 覆盖层
    bool shellExe = false;       // explorer 等外壳进程
    bool cloaked = false;        // DWM 隐藏（其它虚拟桌面/挂起 UWP）
    LONG_PTR style = 0;
    LONG_PTR exStyle = 0;
    RECT rect{};
    RECT monitor{};
    bool qunsD3DFullscreen = false;
};

// 返回该窗口是否视为“正在前台全屏”。
// 重点：无边框窗口全屏常见为 WS_POPUP，也可能是去掉了 WS_THICKFRAME 的最大化自绘标题栏窗口；
// 只有同时带标题栏和可缩放边框的普通最大化窗口才排除，避免任务栏自动隐藏时误隐藏灵动岛。
inline bool wislandIsFullscreenWindow(const WislandFullscreenTraits& w) {
    if (w.self || w.desktopOrShell) return false;
    if (!w.visible || w.minimized) return false;
    if (w.shellClass || w.transientClass) return false;
    if (w.noActivate || w.shellExe || w.cloaked) return false;

    const LONG_PTR style = w.style;
    const LONG_PTR ex = w.exStyle;
    (void)ex; // 工具窗口/无边框覆盖层最终由矩形与排除项决定，不因 WS_EX_TOOLWINDOW 直接排除全屏游戏
    const bool normalMaxBox = (style & WS_MAXIMIZE) && (style & WS_CAPTION) == WS_CAPTION &&
                              (style & WS_THICKFRAME) == WS_THICKFRAME;
    if (normalMaxBox) return false;

    // 允许 1px 的 DPI/边框取整差异
    const RECT& r = w.rect;
    const RECT& m = w.monitor;
    const bool covers = r.left <= m.left + 1 && r.top <= m.top + 1 &&
                        r.right >= m.right - 1 && r.bottom >= m.bottom - 1;
    if (covers) return true;

    // 仅当系统明确报告 D3D 独占全屏/演示模式时才不依赖窗口矩形。
    // QUNS_BUSY 不能单独作为依据：桌面上打开普通窗口/浮层也可能返回该值。
    return w.qunsD3DFullscreen;
}
