#pragma once
// 全屏前台检测（岛与 Dock 共用）：排除外壳/过渡覆盖层/工具窗口/被 DWM 隐藏窗口，避免 Alt+Tab、任务视图、开始菜单误判。
#include <windows.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <shlobj.h>

#include <cwchar>
#include <cwctype>

inline bool wislandForegroundIsFullscreen(HWND self) {
    HWND fg = GetForegroundWindow();
    if (!fg || fg == self || fg == GetShellWindow() || fg == GetDesktopWindow()) return false;
    // 最小化 / 尚未显示的窗口不可能铺满屏幕；前台检测偶尔会滞留在这类窗口上
    if (!IsWindowVisible(fg) || IsIconic(fg)) return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(fg, &pid);
    if (pid == GetCurrentProcessId()) return false;
    wchar_t cls[96]{};
    GetClassNameW(fg, cls, 96);
    static const wchar_t* kShell[] = {L"Progman", L"WorkerW", L"Shell_TrayWnd", L"Shell_SecondaryTrayWnd"};
    static const wchar_t* kTransient[] = {L"XamlExplorerHostIslandWindow", L"MultitaskingViewFrame",
                                          L"ForegroundStaging", L"Windows.UI.Core.CoreWindow",
                                          L"Shell_InputSwitchTopLevelWindow", L"CEF-OSC-WIDGET"};
    for (auto* c : kShell)
        if (wcscmp(cls, c) == 0) return false;
    for (auto* c : kTransient)
        if (wcscmp(cls, c) == 0) return false;
    // 工具窗口 / 无激活覆盖层（Alt+Tab 切换器、截图遮罩、游戏内覆盖…）都不是用户正在用的全屏应用
    LONG_PTR ex = GetWindowLongPtrW(fg, GWL_EXSTYLE);
    if (ex & WS_EX_NOACTIVATE) return false;
    if ((ex & WS_EX_TOOLWINDOW) && !(ex & WS_EX_APPWINDOW)) return false;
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
                if (wcscmp(low, e) == 0) return false;
        }
    }
    // 被 DWM 隐藏（最小化 / 在别的虚拟桌面 / 挂起的 UWP）的窗口不可能真的铺在眼前
    {
        DWORD cloaked = 0;
        if (SUCCEEDED(DwmGetWindowAttribute(fg, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked) return false;
    }
    LONG_PTR style = GetWindowLongPtrW(fg, GWL_STYLE);
    // 普通的最大化窗口（带标题栏）不算全屏；任务栏自动隐藏时它也会铺满整个显示器
    if ((style & WS_MAXIMIZE) && (style & WS_CAPTION) == WS_CAPTION) return false;
    RECT r{};
    if (!GetWindowRect(fg, &r)) return false;
    HMONITOR hm = MonitorFromWindow(fg, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!hm || !GetMonitorInfoW(hm, &mi)) return false;
    const RECT& m = mi.rcMonitor;
    const bool covers = r.left <= m.left && r.top <= m.top && r.right >= m.right && r.bottom >= m.bottom;
    if (covers) return true;
    // 仅当 Windows 明确报告 D3D 独占全屏 / 演示模式时才不看窗口矩形。
    // 注意桌面本身也会返回 QUNS_BUSY（实测为 2），所以 QUNS_BUSY 不能单独作为全屏依据，
    // 否则桌面上打开任意非工具窗口的弹出菜单/浮层都会让灵动岛和 Dock 一起消失。
    QUERY_USER_NOTIFICATION_STATE quns = QUNS_ACCEPTS_NOTIFICATIONS;
    if (SUCCEEDED(SHQueryUserNotificationState(&quns)) &&
        (quns == QUNS_RUNNING_D3D_FULL_SCREEN || quns == QUNS_PRESENTATION_MODE))
        return true;
    return false;
}