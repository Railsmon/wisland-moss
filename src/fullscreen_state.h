#pragma once
// 全屏前台检测（岛与 Dock 共用）：排除外壳/过渡覆盖层/工具窗口/被 DWM 隐藏窗口，避免 Alt+Tab、任务视图、开始菜单误判。
#include <windows.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <shlobj.h>

#include <cwchar>
#include <cwctype>

#include "fullscreen_decision.h"

inline bool wislandWindowIsFullscreenCandidate(HWND cand, HWND self) {
    if (!cand) return false;
    WislandFullscreenTraits w;
    w.self = (cand == self);
    w.desktopOrShell = (cand == GetShellWindow() || cand == GetDesktopWindow());
    w.visible = IsWindowVisible(cand) != FALSE;
    w.minimized = IsIconic(cand) != FALSE;

    DWORD pid = 0;
    GetWindowThreadProcessId(cand, &pid);
    if (pid == GetCurrentProcessId()) return false;

    wchar_t cls[96]{};
    GetClassNameW(cand, cls, 96);
    static const wchar_t* kShell[] = {L"Progman", L"WorkerW", L"Shell_TrayWnd", L"Shell_SecondaryTrayWnd"};
    static const wchar_t* kTransient[] = {L"XamlExplorerHostIslandWindow", L"MultitaskingViewFrame",
                                          L"ForegroundStaging",
                                          L"Shell_InputSwitchTopLevelWindow", L"CEF-OSC-WIDGET"};
    for (auto* c : kShell)
        if (wcscmp(cls, c) == 0) w.shellClass = true;
    for (auto* c : kTransient)
        if (wcscmp(cls, c) == 0) w.transientClass = true;

    w.style = GetWindowLongPtrW(cand, GWL_STYLE);
    w.exStyle = GetWindowLongPtrW(cand, GWL_EXSTYLE);
    // 无激活覆盖层（Alt+Tab 切换器、截图遮罩、游戏内覆盖…）不是用户正在用的全屏应用
    w.noActivate = (w.exStyle & WS_EX_NOACTIVATE) != 0;

    // 外壳进程（explorer / 开始菜单 / 搜索 / 输入体验 / 锁屏）
    {
        wchar_t path[MAX_PATH]{};
        DWORD n = 0;
        if (HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
            n = MAX_PATH;
            if (!QueryFullProcessImageNameW(hp, 0, path, &n)) n = 0;
            CloseHandle(hp);
        }
        if (n > 0) {
            const wchar_t* base = wcsrchr(path, L'\\');
            base = base ? base + 1 : path;
            wchar_t low[MAX_PATH]{};
            for (int i = 0; base[i] && i < MAX_PATH - 1; ++i) low[i] = (wchar_t)towlower(base[i]);
            static const wchar_t* kShellExes[] = {L"explorer.exe", L"shellexperiencehost.exe", L"startmenuexperiencehost.exe",
                                                  L"textinputhost.exe", L"searchhost.exe", L"searchapp.exe", L"lockapp.exe"};
            for (auto* e : kShellExes)
                if (wcscmp(low, e) == 0) w.shellExe = true;
        }
    }

    // 被 DWM 隐藏（最小化 / 在别的虚拟桌面 / 挂起的 UWP）的窗口不可能真的铺在眼前
    {
        DWORD cloaked = 0;
        if (SUCCEEDED(DwmGetWindowAttribute(cand, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked)
            w.cloaked = true;
    }

    if (!GetWindowRect(cand, &w.rect)) return false;
    HMONITOR hm = MonitorFromWindow(cand, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!hm || !GetMonitorInfoW(hm, &mi)) return false;
    w.monitor = mi.rcMonitor;

    QUERY_USER_NOTIFICATION_STATE quns = QUNS_ACCEPTS_NOTIFICATIONS;
    if (SUCCEEDED(SHQueryUserNotificationState(&quns)))
        w.qunsD3DFullscreen = (quns == QUNS_RUNNING_D3D_FULL_SCREEN || quns == QUNS_PRESENTATION_MODE);

    return wislandIsFullscreenWindow(w);
}

inline bool wislandForegroundIsFullscreen(HWND self) {
    HWND fg = GetForegroundWindow();
    if (!fg || fg == self) return false;
    if (wislandWindowIsFullscreenCandidate(fg, self)) return true;
    // 某些无边框全屏/游戏会弹出一个同进程的顶层附着窗口作为前台窗口，回查其根所有者
    HWND root = GetAncestor(fg, GA_ROOTOWNER);
    if (root && root != fg) {
        DWORD p1 = 0, p2 = 0;
        GetWindowThreadProcessId(fg, &p1);
        GetWindowThreadProcessId(root, &p2);
        if (p1 == p2 && wislandWindowIsFullscreenCandidate(root, self)) return true;
    }
    return false;
}
