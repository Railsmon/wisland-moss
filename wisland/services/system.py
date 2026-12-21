# -*- coding: utf-8 -*-
"""系统服务：无线电（Wi-Fi / 蓝牙）、窗口列表与激活、性能监控（CPU/内存/GPU/网络/磁盘）。"""
from __future__ import annotations

import asyncio
import ctypes
import os
import re
import threading
import time
import traceback
from collections import deque
from ctypes import wintypes as W

from PySide6 import QtCore, QtGui

from wisland.core.bg import launch, run_bg, run_hidden, ui


def _decode(data: bytes) -> str:
    """netsh 等命令输出：先试 UTF-8，再按 OEM 代码页（中文系统为 cp936）。"""
    if not data:
        return ""
    try:
        return data.decode("utf-8")
    except UnicodeDecodeError:
        pass
    for enc in (f"cp{ctypes.windll.kernel32.GetOEMCP()}", "mbcs", "gbk"):
        try:
            return data.decode(enc)
        except Exception:  # noqa: BLE001
            continue
    return data.decode("utf-8", "replace")


# ======================================================================
# 无线电
# ======================================================================
try:
    from winrt.windows.devices.radios import Radio as _Radio, RadioAccessStatus as _RAS, \
        RadioKind as _RK, RadioState as _RS
except Exception:  # noqa: BLE001
    traceback.print_exc()
    _Radio = None
try:
    from winrt.windows.devices.bluetooth import BluetoothAdapter as _BtAdapter
except Exception:  # noqa: BLE001
    _BtAdapter = None


class RadioService(QtCore.QObject):
    """changed(dict): {wifi_on, wifi_ssid, wifi_signal(int % 或 None), bt_on,
    wifi_available, bt_available}"""

    changed = QtCore.Signal(dict)
    # 只读开关状态（Radio API，开销很小）；控制页打开时会立即刷新一次
    POLL_S = 30.0

    def __init__(self, parent=None):
        super().__init__(parent)
        ui(lambda: None)
        self.state: dict = {"wifi_on": False, "wifi_ssid": "", "wifi_signal": None,
                            "bt_on": False, "wifi_available": False, "bt_available": False}
        self._loop: asyncio.AbstractEventLoop | None = None
        self._thread: threading.Thread | None = None
        self._stop = threading.Event()
        self._wake: asyncio.Event | None = None
        self._access = None
        self._last_emit = None

    def start(self):
        if self._thread and self._thread.is_alive():
            return
        self._stop.clear()
        self._thread = threading.Thread(target=self._run, name="wisland-radio", daemon=True)
        self._thread.start()

    def stop(self):
        self._stop.set()
        self.refresh()
        th = self._thread
        if th is not None and th.is_alive():
            th.join(timeout=2)
        # join 超时也不能丢引用：否则下次 start() 会再起一条，两条同时轮询无线状态
        self._thread = th if (th is not None and th.is_alive()) else None

    def refresh(self):
        loop, wake = self._loop, self._wake
        if loop is not None and wake is not None:
            try:
                loop.call_soon_threadsafe(wake.set)
            except RuntimeError:
                pass

    def _run(self):
        loop = asyncio.new_event_loop()
        asyncio.set_event_loop(loop)
        self._loop = loop
        try:
            loop.run_until_complete(self._main())
        except Exception:  # noqa: BLE001
            traceback.print_exc()
        finally:
            self._loop = None
            loop.close()

    async def _main(self):
        self._wake = asyncio.Event()
        while not self._stop.is_set():
            try:
                await self._poll()
            except Exception:  # noqa: BLE001
                traceback.print_exc()
            try:
                await asyncio.wait_for(self._wake.wait(), self.POLL_S)
            except asyncio.TimeoutError:
                pass
            self._wake.clear()

    async def _radios(self):
        if _Radio is None:
            return []
        if self._access is None:
            try:
                self._access = await _Radio.request_access_async()
            except Exception:  # noqa: BLE001
                traceback.print_exc()
                self._access = _RAS.UNSPECIFIED
        radios = list(await _Radio.get_radios_async() or [])
        # 部分电脑上 Radio.GetRadiosAsync 不返回蓝牙（驱动 / 权限原因），改从默认蓝牙适配器取
        if _BtAdapter is not None and not any(int(r.kind) == int(_RK.BLUETOOTH) for r in radios):
            try:
                ad = await _BtAdapter.get_default_async()
                r = await ad.get_radio_async() if ad is not None else None
                if r is not None:
                    radios.append(r)
            except Exception:  # noqa: BLE001
                pass
        return radios

    async def _poll(self):
        st = dict(self.state)
        st.update(wifi_on=False, bt_on=False, wifi_available=False, bt_available=False)
        try:
            for r in await self._radios():
                kind = int(r.kind)
                on = int(r.state) == int(_RS.ON)
                if kind == int(_RK.WI_FI):
                    st["wifi_available"] = True
                    st["wifi_on"] = st["wifi_on"] or on
                elif kind == int(_RK.BLUETOOTH):
                    st["bt_available"] = True
                    st["bt_on"] = st["bt_on"] or on
        except Exception:  # noqa: BLE001
            traceback.print_exc()
        # 不再调用 netsh wlan 读取 Wi-Fi 名称：Windows 11 24H2 起它算作「访问位置」，
        # 每次轮询任务栏都会闪位置图标。
        self.state = st
        if st != self._last_emit:
            self._last_emit = dict(st)
            self.changed.emit(dict(st))

    def _set(self, kind: int, on: bool):
        loop = self._loop
        if loop is None:
            return

        async def go():
            try:
                for r in await self._radios():
                    if int(r.kind) == kind:
                        await r.set_state_async(_RS.ON if on else _RS.OFF)
                await asyncio.sleep(0.5)
            except Exception:  # noqa: BLE001
                traceback.print_exc()
            if self._wake:
                self._wake.set()
        try:
            asyncio.run_coroutine_threadsafe(go(), loop)
        except RuntimeError:
            pass

    def set_wifi(self, on: bool):
        if _Radio is not None:
            self._set(int(_RK.WI_FI), bool(on))

    def set_bluetooth(self, on: bool):
        if _Radio is not None:
            self._set(int(_RK.BLUETOOTH), bool(on))


# ======================================================================
# 窗口
# ======================================================================
_u32 = ctypes.WinDLL("user32")
_k32 = ctypes.windll.kernel32
_dwm = ctypes.windll.dwmapi
_shell32 = ctypes.windll.shell32

GWL_STYLE, GWL_EXSTYLE = -16, -20
WS_VISIBLE = 0x10000000
WS_MAXIMIZE, WS_CAPTION = 0x01000000, 0x00C00000
WS_EX_TOOLWINDOW, WS_EX_APPWINDOW, WS_EX_NOACTIVATE = 0x80, 0x40000, 0x08000000
GW_OWNER = 4
DWMWA_CLOAKED = 14
WM_GETICON, WM_CLOSE = 0x007F, 0x0010
ICON_SMALL, ICON_BIG, ICON_SMALL2 = 0, 1, 2
GCLP_HICON, GCLP_HICONSM = -14, -34
SMTO_ABORTIFHUNG = 0x0002
SW_RESTORE, SW_SHOW = 9, 5
SWP_NOSIZE, SWP_NOZORDER = 0x0001, 0x0004
PROCESS_QUERY_LIMITED_INFORMATION = 0x1000
VK_MENU, KEYEVENTF_KEYUP = 0x12, 0x0002
_VK = {"ctrl": 0x11, "control": 0x11, "alt": 0x12, "shift": 0x10, "win": 0x5B}


def send_hotkey(spec: str) -> bool:
    """模拟按下组合键，如 "Ctrl+Alt+W" / "Ctrl+Alt+Z"（带扫描码与短按保持，确保 Electron/Chromium 全局热键稳定响应）。"""
    keys = []
    for part in (spec or "").split("+"):
        k = part.strip().lower()
        if k in _VK:
            keys.append(_VK[k])
        elif len(k) == 1 and k.isalnum():
            keys.append(ord(k.upper()))
        elif k.startswith("f") and k[1:].isdigit():
            keys.append(0x70 + int(k[1:]) - 1)
    if not keys:
        return False
    try:
        scans = [int(_u32.MapVirtualKeyW(vk, 0) & 0xFF) for vk in keys]
        for vk, sc in zip(keys, scans):
            _u32.keybd_event(vk, sc, 0, 0)
        time.sleep(0.02)
        for vk, sc in reversed(list(zip(keys, scans))):
            _u32.keybd_event(vk, sc, KEYEVENTF_KEYUP, 0)
        return True
    except Exception:  # noqa: BLE001
        return False
MONITOR_DEFAULTTONEAREST = 2

_WNDENUMPROC = ctypes.WINFUNCTYPE(W.BOOL, W.HWND, W.LPARAM)
_u32.EnumWindows.argtypes = [_WNDENUMPROC, W.LPARAM]
_u32.EnumChildWindows.argtypes = [W.HWND, _WNDENUMPROC, W.LPARAM]
_u32.GetWindowLongPtrW.restype = ctypes.c_ssize_t
_u32.GetWindowLongPtrW.argtypes = [W.HWND, ctypes.c_int]
_u32.GetClassLongPtrW.restype = ctypes.c_size_t
_u32.GetClassLongPtrW.argtypes = [W.HWND, ctypes.c_int]
_u32.GetWindow.restype = W.HWND
_u32.GetWindow.argtypes = [W.HWND, W.UINT]
_u32.GetWindowTextLengthW.argtypes = [W.HWND]
_u32.GetWindowTextW.argtypes = [W.HWND, W.LPWSTR, ctypes.c_int]
_u32.GetClassNameW.argtypes = [W.HWND, W.LPWSTR, ctypes.c_int]
_u32.GetWindowThreadProcessId.argtypes = [W.HWND, ctypes.POINTER(W.DWORD)]
_u32.GetWindowThreadProcessId.restype = W.DWORD
_u32.SendMessageTimeoutW.argtypes = [W.HWND, W.UINT, W.WPARAM, W.LPARAM, W.UINT, W.UINT,
                                     ctypes.POINTER(ctypes.c_size_t)]
_u32.SendMessageTimeoutW.restype = ctypes.c_ssize_t
_u32.PostMessageW.argtypes = [W.HWND, W.UINT, W.WPARAM, W.LPARAM]
_u32.IsWindowVisible.argtypes = [W.HWND]
_u32.IsWindow.argtypes = [W.HWND]
_u32.IsIconic.argtypes = [W.HWND]
_u32.ShowWindow.argtypes = [W.HWND, ctypes.c_int]
_u32.GetCursorPos.argtypes = [ctypes.POINTER(W.POINT)]
_u32.SetCursorPos.argtypes = [ctypes.c_int, ctypes.c_int]
_u32.mouse_event.argtypes = [W.DWORD, W.DWORD, W.DWORD, W.DWORD, ctypes.c_size_t]
_u32.WindowFromPoint.argtypes = [W.POINT]
_u32.WindowFromPoint.restype = W.HWND
_u32.SetWindowPos.argtypes = [W.HWND, W.HWND, ctypes.c_int, ctypes.c_int,
                              ctypes.c_int, ctypes.c_int, W.UINT]
_u32.SetWindowPos.restype = W.BOOL
_u32.SetForegroundWindow.argtypes = [W.HWND]
_u32.BringWindowToTop.argtypes = [W.HWND]
_u32.GetForegroundWindow.restype = W.HWND
_u32.AttachThreadInput.argtypes = [W.DWORD, W.DWORD, W.BOOL]
_u32.GetWindowRect.argtypes = [W.HWND, ctypes.POINTER(W.RECT)]
_u32.MonitorFromWindow.argtypes = [W.HWND, W.DWORD]
_u32.MonitorFromWindow.restype = W.HMONITOR
_u32.GetShellWindow.restype = W.HWND
_u32.GetAncestor.argtypes = [W.HWND, W.UINT]
_u32.GetAncestor.restype = W.HWND
_u32.keybd_event.argtypes = [W.BYTE, W.BYTE, W.DWORD, ctypes.c_size_t]
_u32.DestroyIcon.argtypes = [W.HICON]
_dwm.DwmGetWindowAttribute.argtypes = [W.HWND, W.DWORD, ctypes.c_void_p, W.DWORD]
_k32.OpenProcess.restype = W.HANDLE
_k32.OpenProcess.argtypes = [W.DWORD, W.BOOL, W.DWORD]
_k32.QueryFullProcessImageNameW.argtypes = [W.HANDLE, W.DWORD, W.LPWSTR, ctypes.POINTER(W.DWORD)]
_k32.CloseHandle.argtypes = [W.HANDLE]
_shell32.ExtractIconExW.argtypes = [W.LPCWSTR, ctypes.c_int, ctypes.POINTER(W.HICON),
                                    ctypes.POINTER(W.HICON), W.UINT]


class _MONITORINFO(ctypes.Structure):
    _fields_ = [("cbSize", W.DWORD), ("rcMonitor", W.RECT), ("rcWork", W.RECT), ("dwFlags", W.DWORD)]


class _GUID(ctypes.Structure):
    _fields_ = [("Data1", W.DWORD), ("Data2", W.WORD), ("Data3", W.WORD),
                ("Data4", ctypes.c_ubyte * 8)]


class _NOTIFYICONIDENTIFIER(ctypes.Structure):
    _fields_ = [("cbSize", W.DWORD), ("hWnd", W.HWND), ("uID", W.UINT), ("guidItem", _GUID)]


_shell32.Shell_NotifyIconGetRect.argtypes = [ctypes.POINTER(_NOTIFYICONIDENTIFIER),
                                             ctypes.POINTER(W.RECT)]
_shell32.Shell_NotifyIconGetRect.restype = ctypes.c_long


_u32.GetMonitorInfoW.argtypes = [W.HMONITOR, ctypes.POINTER(_MONITORINFO)]

_SHELL_CLASSES = {"Progman", "WorkerW", "Shell_TrayWnd", "Shell_SecondaryTrayWnd"}

# 过渡 / 覆盖层界面：同样铺满整个屏幕，但不是「全屏应用」。
# Alt+Tab 切换器（Win11: XamlExplorerHostIslandWindow，Win10: MultitaskingViewFrame）、
# 开始菜单 / 搜索 / 输入体验（Windows.UI.Core.CoreWindow）、各种游戏覆盖层。
# 之前把它们当全屏应用，在浏览器和桌面之间切换时灵动岛会跟着藏起来又冒出来，看起来像闪一下。
_TRANSIENT_CLASSES = {
    "XamlExplorerHostIslandWindow",
    "MultitaskingViewFrame",
    "ForegroundStaging",
    "Windows.UI.Core.CoreWindow",
    "Shell_InputSwitchTopLevelWindow",
    "CEF-OSC-WIDGET",
    "NVIDIA GeForce Overlay",
    "TaskListThumbnailWnd",
    "Xaml_WindowedPopupClass",
}
# 这些进程的窗口都是系统外壳界面（资源管理器桌面、开始菜单、输入法宿主、搜索……），不算全屏应用
_SHELL_EXES = {
    "explorer.exe", "shellexperiencehost.exe", "startmenuexperiencehost.exe",
    "textinputhost.exe", "searchhost.exe", "searchapp.exe", "lockapp.exe",
}


def _title(hwnd) -> str:
    n = _u32.GetWindowTextLengthW(hwnd)
    if n <= 0:
        return ""
    buf = ctypes.create_unicode_buffer(n + 1)
    _u32.GetWindowTextW(hwnd, buf, n + 1)
    return buf.value


def _class(hwnd) -> str:
    buf = ctypes.create_unicode_buffer(256)
    _u32.GetClassNameW(hwnd, buf, 256)
    return buf.value


def _pid(hwnd) -> int:
    pid = W.DWORD()
    _u32.GetWindowThreadProcessId(hwnd, ctypes.byref(pid))
    return pid.value


def _exe_path(pid: int) -> str:
    h = _k32.OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, False, pid)
    if not h:
        return ""
    try:
        buf = ctypes.create_unicode_buffer(1024)
        n = W.DWORD(1024)
        if _k32.QueryFullProcessImageNameW(h, 0, buf, ctypes.byref(n)):
            return buf.value
        return ""
    finally:
        _k32.CloseHandle(h)


def _cloaked(hwnd) -> bool:
    v = W.DWORD()
    if _dwm.DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, ctypes.byref(v), ctypes.sizeof(v)) == 0:
        return v.value != 0
    return False


def _hicon_to_image(hicon) -> QtGui.QImage | None:
    if not hicon:
        return None
    try:
        img = QtGui.QImage.fromHICON(int(hicon))
        return None if img.isNull() else img
    except Exception:  # noqa: BLE001
        return None


class WindowService(QtCore.QObject):
    notice = QtCore.Signal(str)
    """Alt-Tab 风格窗口列表、激活、关闭、全屏检测。全部是同步的快速 Win32 调用（主线程可用）。"""

    def __init__(self, parent=None):
        super().__init__(parent)
        self._own_pid = os.getpid()
        self._icons: dict[int, QtGui.QImage | None] = {}
        self._exe_icons: dict[str, QtGui.QImage | None] = {}
        self._exe_cache: dict[int, str] = {}

    def start(self):
        pass

    def stop(self):
        pass

    # ---------------- 列表 ----------------
    def _is_alt_tab(self, hwnd) -> bool:
        if not _u32.IsWindowVisible(hwnd):
            return False
        ex = _u32.GetWindowLongPtrW(hwnd, GWL_EXSTYLE)
        if ex & WS_EX_TOOLWINDOW and not ex & WS_EX_APPWINDOW:
            return False
        if ex & WS_EX_NOACTIVATE and not ex & WS_EX_APPWINDOW:
            return False
        if _u32.GetWindow(hwnd, GW_OWNER) and not ex & WS_EX_APPWINDOW:
            return False
        if _cloaked(hwnd):
            return False
        return True

    def _real_pid(self, hwnd, pid: int, exe: str) -> int:
        """UWP 窗口属于 ApplicationFrameHost.exe，找其子 CoreWindow 的真实进程。"""
        if exe.lower() != "applicationframehost.exe":
            return pid
        found = []

        def cb(h, lp):
            p = _pid(h)
            if p != pid:
                found.append(p)
                return False
            return True
        _u32.EnumChildWindows(hwnd, _WNDENUMPROC(cb), 0)
        return found[0] if found else pid

    def _exe_for(self, pid: int) -> str:
        p = self._exe_cache.get(pid)
        if p is None:
            p = _exe_path(pid)
            if len(self._exe_cache) > 512:
                self._exe_cache.clear()
            self._exe_cache[pid] = p
        return p

    def list_windows(self) -> list[dict]:
        hwnds: list[int] = []

        def cb(h, lp):
            hwnds.append(h)
            return True
        try:
            _u32.EnumWindows(_WNDENUMPROC(cb), 0)
        except Exception:  # noqa: BLE001
            traceback.print_exc()
            return []
        fg = _u32.GetForegroundWindow() or 0
        fg_root = _u32.GetAncestor(fg, 3) if fg else 0   # GA_ROOTOWNER
        out = []
        alive = set()
        for h in hwnds:
            try:
                if not self._is_alt_tab(h):
                    continue
                title = _title(h)
                if not title.strip():
                    continue
                pid = _pid(h)
                if pid == self._own_pid:
                    continue
                path = self._exe_for(pid)
                exe = os.path.basename(path)
                rpid = self._real_pid(h, pid, exe)
                if rpid != pid:
                    pid = rpid
                    path = self._exe_for(pid) or path
                    exe = os.path.basename(path)
                alive.add(h)
                out.append({"hwnd": int(h), "title": title, "exe": exe, "pid": pid,
                            "icon": self._icon(h, path),
                            "active": h == fg or h == fg_root})
            except Exception:  # noqa: BLE001
                traceback.print_exc()
        for h in list(self._icons):
            if h not in alive:
                del self._icons[h]
        return out

    def _icon(self, hwnd, path: str):
        if hwnd in self._icons and self._icons[hwnd] is not None:
            return self._icons[hwnd]
        img = None
        for wp in (ICON_BIG, ICON_SMALL2, ICON_SMALL):
            res = ctypes.c_size_t(0)
            if _u32.SendMessageTimeoutW(hwnd, WM_GETICON, wp, 0, SMTO_ABORTIFHUNG, 50,
                                        ctypes.byref(res)) and res.value:
                img = _hicon_to_image(res.value)
                if img is not None:
                    break
        if img is None:
            for idx in (GCLP_HICON, GCLP_HICONSM):
                hi = _u32.GetClassLongPtrW(hwnd, idx)
                if hi:
                    img = _hicon_to_image(hi)
                    if img is not None:
                        break
        if img is None and path:
            img = self._exe_icon(path)
        self._icons[hwnd] = img
        return img

    def _exe_icon(self, path: str):
        key = path.lower()
        if key in self._exe_icons:
            return self._exe_icons[key]
        img = None
        large, small = W.HICON(), W.HICON()
        try:
            if _shell32.ExtractIconExW(path, 0, ctypes.byref(large), ctypes.byref(small), 1) > 0:
                img = _hicon_to_image(large.value) or _hicon_to_image(small.value)
        except Exception:  # noqa: BLE001
            pass
        finally:
            for h in (large, small):
                if h.value:
                    _u32.DestroyIcon(h)
        self._exe_icons[key] = img
        return img

    # ---------------- 操作 ----------------
    def activate(self, hwnd: int) -> bool:
        try:
            hwnd = int(hwnd)
            if not _u32.IsWindow(hwnd):
                return False
            self.ensure_on_screen(hwnd)
            if _u32.IsIconic(hwnd):
                _u32.ShowWindow(hwnd, SW_RESTORE)
            # 不再模拟按 Alt（会让 QQ / 微信 进入菜单模式）。用户刚点击过灵动岛，本进程通常
            # 有权设置前台窗口；不行时再临时挂接前台线程的输入队列。
            ok = bool(_u32.SetForegroundWindow(hwnd))
            if not ok or _u32.GetForegroundWindow() != hwnd:
                fg = _u32.GetForegroundWindow()
                cur_tid = _k32.GetCurrentThreadId()
                fg_tid = _u32.GetWindowThreadProcessId(fg, None) if fg else 0
                tgt_tid = _u32.GetWindowThreadProcessId(hwnd, None)
                attached = []
                for t in {fg_tid, tgt_tid}:
                    if t and t != cur_tid and _u32.AttachThreadInput(cur_tid, t, True):
                        attached.append(t)
                try:
                    _u32.BringWindowToTop(hwnd)
                    ok = bool(_u32.SetForegroundWindow(hwnd))
                finally:
                    for t in attached:
                        _u32.AttachThreadInput(cur_tid, t, False)
            _u32.BringWindowToTop(hwnd)
            return ok or _u32.GetForegroundWindow() == hwnd
        except Exception:  # noqa: BLE001
            traceback.print_exc()
            return False

    def find_app_window(self, exe: str) -> int | None:
        """找到某个进程（按 exe 文件名）的顶层窗口，按 Z 序返回最上面的那个。"""
        exe = os.path.basename(exe or "").lower()
        if not exe:
            return None
        hwnds: list[int] = []

        def cb(h, lp):
            hwnds.append(h)
            return True
        try:
            _u32.EnumWindows(_WNDENUMPROC(cb), 0)
        except Exception:  # noqa: BLE001
            return None
        for h in hwnds:
            try:
                if not self._is_alt_tab(h) or not _title(h).strip():
                    continue
                pid = _pid(h)
                path = self._exe_for(pid)
                name = os.path.basename(path)
                rpid = self._real_pid(h, pid, name)
                if rpid != pid:
                    name = os.path.basename(self._exe_for(rpid) or path)
                if name.lower() == exe:
                    return int(h)
            except Exception:  # noqa: BLE001
                continue
        return None

    _NAMED_MAIN_TITLES = {
        "qq.exe": ("qq",),
        "qqnt.exe": ("qq",),
        "tim.exe": ("tim",),
        "weixin.exe": ("微信", "weixin", "wechat"),
        "wechat.exe": ("微信", "weixin", "wechat"),
    }

    def find_hidden_main_window(self, exe: str, titles: list[str] | None = None) -> int | None:
        """托盘里的应用：主窗口可能只是被隐藏了。在对应进程的顶层窗口里找最大非附属主窗口（含不可见）。"""
        exe = os.path.basename(exe or "").lower()
        want = [t.lower() for t in (titles or [])]
        if not want and exe in self._NAMED_MAIN_TITLES:
            want = list(self._NAMED_MAIN_TITLES[exe])
        if not exe:
            return None
        hwnds: list[int] = []

        def cb(h, lp):
            hwnds.append(h)
            return True
        try:
            _u32.EnumWindows(_WNDENUMPROC(cb), 0)
        except Exception:  # noqa: BLE001
            return None
        best = None
        for h in hwnds:
            try:
                if _u32.GetWindow(h, 4):              # 有 owner 的不是主窗口
                    continue
                ex = _u32.GetWindowLongPtrW(h, GWL_EXSTYLE)
                if ex & WS_EX_TOOLWINDOW and not (ex & WS_EX_APPWINDOW):
                    continue
                title = _title(h).strip().lower()
                # 未命名隐藏窗口（例如 QQNT/Electron 的离屏后台容器）禁止强行 ShowWindow，否则会弹出白屏空框
                if not title:
                    continue
                if want and title not in want:
                    continue
                name = os.path.basename(self._exe_for(_pid(h))).lower()
                if name != exe:
                    continue
                r = W.RECT()
                _u32.GetWindowRect(h, ctypes.byref(r))
                area = (r.right - r.left) * (r.bottom - r.top)
                if area < 160 * 160:
                    continue
                if best is None or area > best[1]:
                    best = (int(h), area)
            except Exception:  # noqa: BLE001
                continue
        return best[0] if best else None

    def _process_running(self, exe: str) -> bool:
        import psutil
        exe = exe.lower()
        for p in psutil.process_iter(["name"]):
            if (p.info["name"] or "").lower() == exe:
                return True
        return False

    def _focus_later(self, exe: str, hk: str = ""):
        h = self.find_app_window(exe)
        if h:
            self.activate(h)
            return
        if hk:
            self.notice.emit(f"未能唤出 {exe} 窗口：请检查应用内「显示窗口」热键是否为 {hk}")

    # ---------------- 托盘图标点击（Electron 系应用：QQ 等） ----------------
    # QQ/微信 收进托盘后主窗口是 SW_HIDE 的 Electron 窗口，从外部 ShowWindow 只会得到一个白框
    # （渲染进程已挂起）。等价于用户点托盘图标的做法是向 Electron 的托盘宿主窗口投递点击消息。
    _WM_USER_MSG, _WM_APP_MSG = 0x0400, 0x8000
    _WM_LBUTTONDOWN, _WM_LBUTTONUP, _WM_LBUTTONDBLCLK = 0x0201, 0x0202, 0x0203

    def _tray_hosts(self, exes) -> list[int]:
        want = {os.path.basename(str(e or "")).lower() for e in (exes or []) if e}
        if not want:
            return []
        hwnds: list[int] = []

        def cb(h, lp):
            hwnds.append(h)
            return True
        try:
            _u32.EnumWindows(_WNDENUMPROC(cb), 0)
        except Exception:  # noqa: BLE001
            return []
        out = []
        for h in hwnds:
            try:
                if _class(h) != "Electron_NotifyIconHostWindow":
                    continue
                if os.path.basename(self._exe_for(_pid(h))).lower() in want:
                    out.append(int(h))
            except Exception:  # noqa: BLE001
                continue
        return out

    def tray_icon_ids(self, host: int, limit: int = 24) -> list[int]:
        """扫出某个托盘宿主窗口下真实存在的图标 id（QQ 多账号时 id 不一定是 1）。"""
        ids: list[int] = []
        size = ctypes.sizeof(_NOTIFYICONIDENTIFIER)
        for i in range(max(0, limit)):
            ident = _NOTIFYICONIDENTIFIER()
            ident.cbSize = size
            ident.hWnd = host
            ident.uID = i
            rect = W.RECT()
            try:
                if _shell32.Shell_NotifyIconGetRect(ctypes.byref(ident), ctypes.byref(rect)) == 0:
                    ids.append(i)
            except Exception:  # noqa: BLE001
                break
        return ids

    def tray_click(self, exes) -> int | None:
        """模拟点托盘图标把应用唤出来，成功返回它的窗口句柄。

        QQ（Electron）的托盘回调是 ``WM_APP+1``，要按 DOWN → UP → DBLCLK → UP 整串发；
        图标 id 用 Shell_NotifyIconGetRect 扫出来（多账号时可能不是 1），窗口要几百毫秒才出来。
        """
        want = {os.path.basename(str(e or "")).lower() for e in (exes or []) if e}
        hosts = self._tray_hosts(want)
        if not hosts:
            return None
        app_msg, user_msg = self._WM_APP_MSG + 1, self._WM_USER_MSG + 1
        for host in hosts:
            for icon_id in (self.tray_icon_ids(host) or [1]):
                # ① 实测有效：只发双击（QQ 的 Electron 托盘就认这个）
                _u32.PostMessageW(host, app_msg, icon_id, self._WM_LBUTTONDBLCLK)
                h = self._wait_window(want, 1.2)
                print(f"[tray] dblclk host={host} icon={icon_id} -> hwnd={h}", flush=True)
                if h:
                    return h
                # ② 完整点击序列（岛仔的做法，部分版本只认真实点击序列）
                for btn in (self._WM_LBUTTONDOWN, self._WM_LBUTTONUP,
                            self._WM_LBUTTONDBLCLK, self._WM_LBUTTONUP):
                    _u32.PostMessageW(host, app_msg, icon_id, btn)
                h = self._wait_window(want, 1.0)
                print(f"[tray] sequence host={host} icon={icon_id} -> hwnd={h}", flush=True)
                if h:
                    return h
                # ③ 另一套消息号兜底
                _u32.PostMessageW(host, user_msg, icon_id, self._WM_LBUTTONDBLCLK)
                h = self._wait_window(want, 0.6)
                print(f"[tray] user-msg host={host} icon={icon_id} -> hwnd={h}", flush=True)
                if h:
                    return h
        return None

    def ensure_on_screen(self, hwnd: int) -> None:
        """把完全跑到屏幕外的窗口挪回当前显示器（QQ 收托盘后常把窗口停到屏幕外）。"""
        try:
            h = int(hwnd)
            r = W.RECT()
            if not _u32.GetWindowRect(h, ctypes.byref(r)):
                return
            mi = _MONITORINFO()
            mi.cbSize = ctypes.sizeof(_MONITORINFO)
            hm = _u32.MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST)
            if not hm or not _u32.GetMonitorInfoW(hm, ctypes.byref(mi)):
                return
            wa = mi.rcWork
            w, hh = r.right - r.left, r.bottom - r.top
            outside = (r.right <= wa.left + 8 or r.left >= wa.right - 8
                       or r.bottom <= wa.top + 8 or r.top >= wa.bottom - 8)
            if not outside:
                return
            x = wa.left + max(0, (wa.right - wa.left - w) // 2)
            y = wa.top + max(0, (wa.bottom - wa.top - hh) // 2)
            _u32.SetWindowPos(h, 0, x, y, 0, 0, SWP_NOSIZE | SWP_NOZORDER)
            print(f"[win] move on-screen hwnd={h} -> ({x},{y}) {w}x{hh}", flush=True)
        except Exception:  # noqa: BLE001
            pass

    def show_hidden(self, hwnd: int) -> bool:
        try:
            _u32.ShowWindow(hwnd, SW_SHOW)
            if _u32.IsIconic(hwnd):
                _u32.ShowWindow(hwnd, SW_RESTORE)
            return self.activate(hwnd)
        except Exception:  # noqa: BLE001
            return False

    def _click_at(self, x: int, y: int) -> None:
        old = W.POINT()
        _u32.GetCursorPos(ctypes.byref(old))
        _u32.SetCursorPos(int(x), int(y))
        time.sleep(0.03)
        _u32.mouse_event(0x0002, 0, 0, 0, 0)   # LEFTDOWN
        time.sleep(0.05)
        _u32.mouse_event(0x0004, 0, 0, 0, 0)   # LEFTUP
        time.sleep(0.05)
        _u32.SetCursorPos(old.x, old.y)

    def open_latest_chat(self, hwnd: int) -> bool:
        """把自绘会话列表的应用（微信）切到前台，并点开列表第一项（最新会话）。

        微信窗口用 MMUIRender 自绘，UIA 读不到会话项，只能按布局点：左侧图标栏之后就是
        会话列表，第一项中心大约在窗口高度的 15.5% 处。窗口本来就在前台时不点，避免打断。
        """
        try:
            hwnd = int(hwnd)
            if not _u32.IsWindow(hwnd):
                return False
            already = int(_u32.GetForegroundWindow() or 0) == hwnd
            if not self.activate(hwnd):
                return False
            if already:
                return True
            time.sleep(0.4)
            if int(_u32.GetForegroundWindow() or 0) != hwnd:
                return False
            r = W.RECT()
            if not _u32.GetWindowRect(hwnd, ctypes.byref(r)):
                return False
            w, h = r.right - r.left, r.bottom - r.top
            if w < 600 or h < 400:
                return False
            x = r.left + int(w * 0.12)
            y = r.top + int(h * 0.155)
            target = int(_u32.WindowFromPoint(W.POINT(x, y)) or 0)
            if not target or int(_u32.GetAncestor(target, 2) or 0) != hwnd:
                return False
            self._click_at(x, y)
            print(f"[click] latest chat ({x},{y}) hwnd={hwnd}", flush=True)
            return True
        except Exception:  # noqa: BLE001
            return False

    _DEFAULT_RESTORE_HOTKEYS = {
        "qq.exe": "Ctrl+Alt+Z",
        "qqnt.exe": "Ctrl+Alt+Z",
        "tim.exe": "Ctrl+Alt+Z",
        "weixin.exe": "Ctrl+Alt+W",
        "wechat.exe": "Ctrl+Alt+W",
    }
    _SINGLE_SESSION_MESSENGERS = frozenset(_DEFAULT_RESTORE_HOTKEYS)

    def restore_running(self, exe: str) -> bool:
        low = os.path.basename(exe or "").lower()
        if not low:
            return False
        h = self.find_app_window(low)
        if h and self.activate(h):
            return True
        # 应用自己的「显示/打开窗口」热键最接近原生操作（QQ 里要在「快捷键」页先设好）
        h = self.hotkey_open(low, "show")
        if h and self.activate(h):
            return True
        # 收起到托盘的 QQ/微信 没有可见窗口，模拟点一下托盘图标
        if low in self._SINGLE_SESSION_MESSENGERS:
            h = self.tray_click((low,))
            if h and self.activate(h):
                return True
        return False

    # ---------------- 应用自带热键 ----------------
    # QQ 的「快捷键」页默认全是空的：没有热键时发什么都没用。用户设好后这两条路最可靠：
    #   apps.restore_hotkey -> QQ「打开或隐藏QQ所有窗口」
    #   apps.unread_hotkey  -> QQ「打开最新未读消息窗口」（正好弹出新消息所在的聊天窗口）
    _DEFAULT_UNREAD_HOTKEYS = {
        "qq.exe": "Ctrl+Alt+Q",
        "qqnt.exe": "Ctrl+Alt+Q",
        "tim.exe": "Ctrl+Alt+Q",
    }

    def _wait_window(self, exes, timeout: float = 1.5) -> int | None:
        end = time.time() + timeout
        while time.time() < end:
            h = self.find_any_window(exes)
            if h:
                return h
            time.sleep(0.15)
        return None

    def _hotkey_for(self, exe: str, kind: str) -> str:
        from wisland.core.config import cfg
        low = os.path.basename(str(exe or "")).lower()
        if not low:
            return ""
        if kind == "unread":
            conf = {str(k).lower(): v for k, v in (cfg.get("apps.unread_hotkey") or {}).items()}
            return conf.get(low) or self._DEFAULT_UNREAD_HOTKEYS.get(low) or ""
        conf = {str(k).lower(): v for k, v in (cfg.get("apps.restore_hotkey") or {}).items()}
        return conf.get(low) or self._DEFAULT_RESTORE_HOTKEYS.get(low) or ""

    def hotkey_open(self, exe: str, kind: str = "show", timeout: float = 1.5) -> int | None:
        """按应用自己的热键打开窗口，成功返回窗口句柄。kind: show / unread。"""
        low = os.path.basename(str(exe or "")).lower()
        hk = self._hotkey_for(low, kind)
        if not low or not hk or not self._process_running(low):
            return None
        if not send_hotkey(hk):
            return None
        h = self._wait_window({low}, timeout)
        print(f"[hotkey] {low} {kind} '{hk}' -> hwnd={h}", flush=True)
        return h

    def hotkey_open_any(self, exes, kind: str = "show", timeout: float = 1.5) -> int | None:
        for exe in sorted({os.path.basename(str(e or "")).lower() for e in (exes or []) if e}):
            if not self._process_running(exe):
                continue
            h = self.hotkey_open(exe, kind, timeout)
            if h:
                return h
        return None

    def open_or_focus(self, path: str, exe: str | None = None, args=None) -> str:
        """应用已打开 -> 切到它的窗口；否则启动。返回 "focused" / "launched" / "failed"。"""
        exe = exe or (os.path.basename(path) if str(path).lower().endswith(".exe") else "")
        if exe and self.restore_running(exe):
            return "focused"
        # QQ / 微信等已在后台运行时再次启动主程序会弹出“登录新账号”窗口，禁止重复启动
        if exe and exe.lower() in self._SINGLE_SESSION_MESSENGERS and self._process_running(exe):
            self.notice.emit(f"{exe} 已在运行但未响应热键，请从系统托盘打开")
            return "focused"
        if args and isinstance(args, str):
            args = args.split()
        return "launched" if launch(path, list(args or [])) else "failed"

    # ---------------- 登录窗口（Dock 里点 QQ 图标用） ----------------
    # QQ/TIM 用 /background 开机自启时会驻留在托盘，甚至一个窗口都没有（登录窗口关掉了）。
    # 这种情况下再启动一次主程序，已有实例才会弹出「选择账号登录 / 登录新账号」窗口。
    _LOGIN_WINDOW_EXES = frozenset({"qq.exe", "qqnt.exe", "tim.exe"})

    @classmethod
    def prefers_login_window(cls, exe: str) -> bool:
        """该程序在 Dock 里点击时是否应该弹登录窗口（目前是 QQ / TIM）。"""
        return os.path.basename(str(exe or "")).lower() in cls._LOGIN_WINDOW_EXES

    def open_login(self, path: str, exe: str | None = None) -> str:
        """打开应用（QQ/TIM 在 Dock 里点击时的入口）。

        QQ 用 /background 开机自启后会一直驻留：未登录时托盘点一下就是「选择账号登录」窗口，
        已登录时是主面板。直接再启动 QQ.exe 在这两种情况下都唤不出东西，所以先模拟点托盘图标，
        不行再启动主程序。
        """
        exe = exe or (os.path.basename(str(path)) if str(path).lower().endswith(".exe") else "")
        if not self.prefers_login_window(exe):
            return self.open_or_focus(path, exe)
        low = os.path.basename(str(exe or path)).lower()
        h = self.find_app_window(low)
        if h and self.activate(h):
            return "focused"
        # QQ 自己的「打开或隐藏QQ所有窗口」热键（未登录时会弹账号选择窗口）
        h = self.hotkey_open(low, "show")
        if h and self.activate(h):
            return "focused"
        h = self.tray_click((low,))
        if h and self.activate(h):
            return "focused"
        if not launch(path, []):
            self.notice.emit(f"无法启动 {exe or path}")
            return "failed"
        # 万一已有实例没接住这次启动（比如还在冷启动中），过一会儿再兜底恢复一次窗口
        # open_login 可能运行在后台线程，QTimer.singleShot 必须切回主线程再调用
        ui(lambda e=low: QtCore.QTimer.singleShot(1500, lambda e=e: self._login_fallback(e)))
        return "launched"

    def _login_fallback(self, exe: str):
        """登录窗口没出现时的兜底：先按「打开或隐藏QQ所有窗口」热键，再点托盘。"""
        low = os.path.basename(str(exe or "")).lower()
        if not low:
            return
        run_bg(self._login_fallback_now, low)

    def _login_fallback_now(self, low: str):
        h = self.find_app_window(low)
        if h:
            self.activate(h)
            return
        h = self.hotkey_open(low, "show")
        if h and self.activate(h):
            return
        h = self.tray_click((low,))
        if h and self.activate(h):
            return

    def find_any_window(self, exes) -> int | None:
        """按 Z 序返回属于 exe 集合的最上面一个可见顶层窗口（点通知时用来定位聊天窗口）。"""
        want = {os.path.basename(str(e or "")).lower() for e in (exes or []) if e}
        if not want:
            return None
        hwnds: list[int] = []

        def cb(h, lp):
            hwnds.append(h)
            return True
        try:
            _u32.EnumWindows(_WNDENUMPROC(cb), 0)
        except Exception:  # noqa: BLE001
            return None
        for h in hwnds:
            try:
                if not self._is_alt_tab(h) or not _title(h).strip():
                    continue
                name = os.path.basename(self._exe_for(_pid(h))).lower()
                if name in want:
                    return int(h)
            except Exception:  # noqa: BLE001
                continue
        return None

    def close(self, hwnd: int) -> bool:
        try:
            return bool(_u32.PostMessageW(int(hwnd), WM_CLOSE, 0, 0))
        except Exception:  # noqa: BLE001
            return False

    def foreground_is_fullscreen(self, own_hwnd=None) -> bool:
        try:
            fg = _u32.GetForegroundWindow()
            if not fg or fg == _u32.GetShellWindow():
                return False
            if own_hwnd and int(fg) == int(own_hwnd):
                return False
            pid = _pid(fg)
            if pid == self._own_pid:
                return False
            cls = _class(fg)
            if cls in _SHELL_CLASSES or cls in _TRANSIENT_CLASSES:
                return False
            # 工具窗口 / 无激活覆盖层（Alt+Tab 切换器、截图遮罩、游戏内覆盖…）都不是用户正在用的全屏应用
            ex = _u32.GetWindowLongPtrW(fg, GWL_EXSTYLE)
            if (ex & WS_EX_TOOLWINDOW) and not (ex & WS_EX_APPWINDOW):
                return False
            try:
                exe = os.path.basename(_exe_path(pid)).lower()
            except Exception:  # noqa: BLE001
                exe = ""
            if exe in _SHELL_EXES:
                return False
            # 被 DWM 隐藏（最小化 / 在别的虚拟桌面 / 挂起的 UWP）的窗口不可能真的铺在眼前
            if _cloaked(fg):
                return False
            style = _u32.GetWindowLongPtrW(fg, GWL_STYLE)
            # 普通的最大化窗口（带标题栏）不算全屏；任务栏自动隐藏时它也会铺满整个显示器
            if style & WS_MAXIMIZE and (style & WS_CAPTION) == WS_CAPTION:
                return False
            r = W.RECT()
            if not _u32.GetWindowRect(fg, ctypes.byref(r)):
                return False
            mi = _MONITORINFO()
            mi.cbSize = ctypes.sizeof(_MONITORINFO)
            hm = _u32.MonitorFromWindow(fg, MONITOR_DEFAULTTONEAREST)
            if not hm or not _u32.GetMonitorInfoW(hm, ctypes.byref(mi)):
                return False
            m = mi.rcMonitor
            return r.left <= m.left and r.top <= m.top and r.right >= m.right and r.bottom >= m.bottom
        except Exception:  # noqa: BLE001
            return False


# ======================================================================
# 性能
# ======================================================================
_PDH_FMT_DOUBLE = 0x00000200
_PDH_MORE_DATA = 0x800007D2
_PDH_CSTATUS_VALID_DATA, _PDH_CSTATUS_NEW_DATA = 0, 1


class _PDH_FMT_COUNTERVALUE(ctypes.Structure):
    _fields_ = [("CStatus", W.DWORD), ("doubleValue", ctypes.c_double)]


class _PDH_FMT_COUNTERVALUE_ITEM_W(ctypes.Structure):
    _fields_ = [("szName", W.LPWSTR), ("FmtValue", _PDH_FMT_COUNTERVALUE)]


class _Pdh:
    """GPU 计数器（PDH 通配实例）。只在性能线程里使用。"""

    PATHS = {
        "gpu": r"\GPU Engine(*engtype_3D)\Utilization Percentage",
        "gpu_mem": r"\GPU Adapter Memory(*)\Dedicated Usage",
    }
    READD_S = 30.0

    def __init__(self):
        try:
            self.pdh = ctypes.windll.pdh
        except OSError:
            self.pdh = None
        self.query = None
        self.counters: dict[str, ctypes.c_void_p] = {}
        self.added_at = 0.0
        self.primed = False

    def _open(self):
        p = self.pdh
        self.close()
        q = ctypes.c_void_p()
        if p.PdhOpenQueryW(None, None, ctypes.byref(q)) != 0:
            return False
        self.query = q
        for k, path in self.PATHS.items():
            c = ctypes.c_void_p()
            if p.PdhAddEnglishCounterW(q, ctypes.c_wchar_p(path), None, ctypes.byref(c)) == 0:
                self.counters[k] = c
        self.added_at = time.monotonic()
        self.primed = False
        p.PdhCollectQueryData(q)
        return bool(self.counters)

    def close(self):
        if self.query is not None and self.pdh is not None:
            try:
                self.pdh.PdhCloseQuery(self.query)
            except Exception:  # noqa: BLE001
                pass
        self.query = None
        self.counters = {}

    def _array(self, c) -> list[tuple[str, float]]:
        p = self.pdh
        size, count = W.DWORD(0), W.DWORD(0)
        r = p.PdhGetFormattedCounterArrayW(c, _PDH_FMT_DOUBLE, ctypes.byref(size), ctypes.byref(count), None)
        if (r & 0xFFFFFFFF) != _PDH_MORE_DATA or size.value == 0:
            return []
        buf = (ctypes.c_byte * size.value)()
        r = p.PdhGetFormattedCounterArrayW(c, _PDH_FMT_DOUBLE, ctypes.byref(size), ctypes.byref(count), buf)
        if r != 0:
            return []
        items = ctypes.cast(buf, ctypes.POINTER(_PDH_FMT_COUNTERVALUE_ITEM_W))
        out = []
        for i in range(count.value):
            it = items[i]
            if it.FmtValue.CStatus in (_PDH_CSTATUS_VALID_DATA, _PDH_CSTATUS_NEW_DATA):
                out.append((it.szName or "", it.FmtValue.doubleValue))
        return out

    def sample(self) -> tuple[float | None, float | None]:
        """-> (gpu_3d_percent, gpu_dedicated_bytes)"""
        if self.pdh is None:
            return None, None
        try:
            if self.query is None or time.monotonic() - self.added_at > self.READD_S:
                if not self._open():
                    return None, None
                return None, None   # 刚添加的速率计数器需要两次采集
            if self.pdh.PdhCollectQueryData(self.query) != 0:
                return None, None
            gpu = mem = None
            c = self.counters.get("gpu")
            if c is not None:
                per_adapter: dict[str, float] = {}
                for name, v in self._array(c):
                    m = re.search(r"luid_(0x[0-9a-fA-F]+_0x[0-9a-fA-F]+)", name)
                    key = m.group(1) if m else ""
                    per_adapter[key] = per_adapter.get(key, 0.0) + v
                gpu = max(0.0, min(100.0, max(per_adapter.values()))) if per_adapter else 0.0
            c = self.counters.get("gpu_mem")
            if c is not None:
                vals = self._array(c)
                mem = sum(v for _, v in vals) if vals else None
            return gpu, mem
        except Exception:  # noqa: BLE001
            traceback.print_exc()
            self.close()
            return None, None


class _NvmlMem(ctypes.Structure):
    _fields_ = [("total", ctypes.c_ulonglong), ("free", ctypes.c_ulonglong), ("used", ctypes.c_ulonglong)]


class _Nvml:
    """NVIDIA 显卡温度 / 风扇 / 功耗 / 显存（nvml.dll，ctypes 直调，单次读取约 0.03ms）。

    没有 NVIDIA 显卡或 nvml.dll 不可用时 sample() 返回空字典。
    """

    def __init__(self):
        self.ok = False
        self.dev = None
        self._lib = None
        try:
            lib = ctypes.WinDLL("nvml.dll")
            if lib.nvmlInit_v2() != 0:
                return
            n = ctypes.c_uint()
            if lib.nvmlDeviceGetCount_v2(ctypes.byref(n)) != 0 or n.value == 0:
                return
            dev = ctypes.c_void_p()
            if lib.nvmlDeviceGetHandleByIndex_v2(0, ctypes.byref(dev)) != 0:
                return
            self._lib, self.dev, self.ok = lib, dev, True
        except Exception:  # noqa: BLE001
            self.ok = False

    def close(self):
        if self.ok and self._lib is not None:
            try:
                self._lib.nvmlShutdown()
            except Exception:  # noqa: BLE001
                pass
        self.ok = False

    def sample(self) -> dict:
        if not self.ok:
            return {}
        lib, dev = self._lib, self.dev
        out: dict = {}
        try:
            t = ctypes.c_uint()
            if lib.nvmlDeviceGetTemperature(dev, 0, ctypes.byref(t)) == 0:
                out["temp"] = float(t.value)
            f = ctypes.c_uint()
            if lib.nvmlDeviceGetFanSpeed(dev, ctypes.byref(f)) == 0:
                out["fan"] = float(f.value)
            p = ctypes.c_uint()
            if lib.nvmlDeviceGetPowerUsage(dev, ctypes.byref(p)) == 0:
                out["power"] = p.value / 1000.0
            lim = ctypes.c_uint()
            if lib.nvmlDeviceGetPowerManagementLimit(dev, ctypes.byref(lim)) == 0:
                out["power_limit"] = lim.value / 1000.0
            mem = _NvmlMem()
            if lib.nvmlDeviceGetMemoryInfo(dev, ctypes.byref(mem)) == 0:
                out["mem_used"] = int(mem.used)
                out["mem_total"] = int(mem.total)
        except Exception:  # noqa: BLE001
            return {}
        return out


class _CpuTemp:
    """CPU 温度。Windows 没有免驱动的标准接口，这里读硬件监控软件暴露的 WMI：

    LibreHardwareMonitor / OpenHardwareMonitor 的 root\\… 命名空间里的 Temperature 传感器。
    两者都没装（也没以管理员运行）时返回 None——不拿 ACPI 热区充数，那是个恒定桩值。
    """

    NAMESPACES = (r"root\LibreHardwareMonitor", r"root\OpenHardwareMonitor")
    RETRY_S = 60.0

    def __init__(self):
        self._svc = None
        self._next_try = 0.0
        self._tried = False

    def _conn(self):
        if self._svc is not None:
            return self._svc
        if self._tried and time.monotonic() < self._next_try:
            return None
        self._tried = True
        try:
            import comtypes.client
            comtypes.CoInitialize()
        except Exception:  # noqa: BLE001
            self._next_try = time.monotonic() + self.RETRY_S
            return None
        for ns in self.NAMESPACES:
            try:
                svc = comtypes.client.CoGetObject(
                    "winmgmts:{impersonationLevel=impersonate}!\\\\.\\" + ns)
                svc.ExecQuery("SELECT * FROM Sensor WHERE SensorType='Temperature'")
                self._svc = svc
                return svc
            except Exception:  # noqa: BLE001
                continue
        self._next_try = time.monotonic() + self.RETRY_S
        return None

    def sample(self) -> float | None:
        svc = self._conn()
        if svc is None:
            return None
        try:
            best = None
            for o in svc.ExecQuery("SELECT * FROM Sensor WHERE SensorType='Temperature'"):
                name = str(o.Properties_.Item("Name").Value or "")
                val = o.Properties_.Item("Value").Value
                if val is None:
                    continue
                v = float(val)
                if not (0.0 < v < 130.0):
                    continue
                low = name.lower()
                if "cpu" not in low:
                    continue
                score = 2 if any(k in low for k in ("package", "total", "tctl", "tdie")) else 1
                if best is None or score > best[0]:
                    best = (score, v)
            return best[1] if best else None
        except Exception:  # noqa: BLE001
            self._svc = None
            self._next_try = time.monotonic() + self.RETRY_S
            return None


class PerfService(QtCore.QObject):
    """updated(dict): {cpu, cpu_per_core:[...], mem_pct, mem_used, mem_total, gpu(None 可),
    gpu_mem(bytes|None), net_up, net_down, disk_r, disk_w (bytes/s),
    cpu_temp, gpu_temp, gpu_fan, gpu_power, gpu_power_limit, gpu_mem_used, gpu_mem_total,
    cpu_freq（读不到的为 None）,
    history: {cpu, mem, gpu, net_up, net_down}（各最近 60 个）}"""

    updated = QtCore.Signal(dict)
    INTERVAL = 1.0
    IDLE_INTERVAL = 5.0     # 没有页面在看性能数据时降到 5 秒一次
    HISTORY = 60
    TEMP_EVERY = 2          # CPU 温度（WMI）每 2 拍采一次，避免每秒查 WMI

    def __init__(self, parent=None, per_core: bool = True):
        super().__init__(parent)
        ui(lambda: None)   # 确保 bg 的 _Invoker 在主线程创建（run_bg 回调依赖它）
        self.per_core = per_core
        self.state: dict = {}
        self.history = {k: deque(maxlen=self.HISTORY) for k in ("cpu", "mem", "gpu", "net_up", "net_down")}
        self._thread: threading.Thread | None = None
        self._stop = threading.Event()
        self._procs: dict[int, object] = {}
        self._proc_lock = threading.Lock()
        self._last_gpu = None
        self.watching = 0            # 正在看性能数据的页面数（>0 才按 1 秒采样）

    def start(self):
        if self._thread and self._thread.is_alive():
            return
        self._stop.clear()
        self._thread = threading.Thread(target=self._run, name="wisland-perf", daemon=True)
        self._thread.start()

    def stop(self):
        self._stop.set()
        th = self._thread
        if th is not None and th.is_alive():
            th.join(timeout=2)
        # 同样不能丢引用：采样线程没退出前再 start() 会变成两条线程同时读 PDH / NVML
        self._thread = th if (th is not None and th.is_alive()) else None

    def _run(self):
        import psutil
        pdh = _Pdh()
        nvml = _Nvml()
        cpu_temp = _CpuTemp()
        tick = 0
        last_cpu_temp = None
        psutil.cpu_percent(None)
        if self.per_core:
            psutil.cpu_percent(None, percpu=True)
        last_t = time.monotonic()
        net0 = psutil.net_io_counters()
        try:
            disk0 = psutil.disk_io_counters()
        except Exception:  # noqa: BLE001
            disk0 = None
        pdh.sample()
        while True:
            # 没人看性能页时降到 5 秒一次；历史曲线仍然是 60 点，只是粒度变粗
            interval = self.INTERVAL if self.watching > 0 else self.IDLE_INTERVAL
            if self._stop.wait(interval):
                break
            try:
                now = time.monotonic()
                dt = max(1e-3, now - last_t)
                last_t = now
                cpu = psutil.cpu_percent(None)
                cores = psutil.cpu_percent(None, percpu=True) if (self.per_core and self.watching > 0) else []
                vm = psutil.virtual_memory()
                net = psutil.net_io_counters()
                up = max(0.0, (net.bytes_sent - net0.bytes_sent) / dt)
                down = max(0.0, (net.bytes_recv - net0.bytes_recv) / dt)
                net0 = net
                dr = dw = 0.0
                try:
                    disk = psutil.disk_io_counters()
                    if disk and disk0:
                        dr = max(0.0, (disk.read_bytes - disk0.read_bytes) / dt)
                        dw = max(0.0, (disk.write_bytes - disk0.write_bytes) / dt)
                    disk0 = disk
                except Exception:  # noqa: BLE001
                    pass
                gpu, gpu_mem = pdh.sample()
                if gpu is None:
                    gpu = self._last_gpu   # 重新添加计数器的那一拍沿用上次
                else:
                    self._last_gpu = gpu
                # 显卡温度 / 风扇 / 功耗 / 显存：NVML 单次约 0.03ms，可以每拍都读
                nv = nvml.sample() if self.watching > 0 else {}
                # CPU 温度要走 WMI，每 2 拍一次；没人看性能页时完全不查
                if self.watching > 0 and tick % self.TEMP_EVERY == 0:
                    last_cpu_temp = cpu_temp.sample()
                tick += 1
                try:
                    freq = psutil.cpu_freq()
                    cpu_freq = float(freq.current) if freq and freq.current else None
                except Exception:  # noqa: BLE001
                    cpu_freq = None
                h = self.history
                h["cpu"].append(cpu)
                h["mem"].append(vm.percent)
                h["gpu"].append(gpu if gpu is not None else 0.0)
                h["net_up"].append(up)
                h["net_down"].append(down)
                st = {"cpu": cpu, "cpu_per_core": cores, "mem_pct": vm.percent,
                      "mem_used": vm.total - vm.available, "mem_total": vm.total,
                      "gpu": gpu, "gpu_mem": gpu_mem, "net_up": up, "net_down": down,
                      "disk_r": dr, "disk_w": dw,
                      "cpu_temp": last_cpu_temp, "cpu_freq": cpu_freq,
                      "gpu_temp": nv.get("temp"), "gpu_fan": nv.get("fan"),
                      "gpu_power": nv.get("power"), "gpu_power_limit": nv.get("power_limit"),
                      "gpu_mem_used": nv.get("mem_used"), "gpu_mem_total": nv.get("mem_total"),
                      "history": {k: list(v) for k, v in h.items()}}
                self.state = st
                if self.watching > 0:
                    # 没人看时不发信号，收起态也就不用每秒重绘一次
                    self.updated.emit(st)
            except Exception:  # noqa: BLE001
                traceback.print_exc()
        pdh.close()
        nvml.close()

    def top_processes(self, n: int = 5, by: str = "cpu") -> list[dict]:
        """[{name, pid, cpu(占总 CPU 的 %), mem(bytes)}]；后台线程调用。
        首次调用时 CPU 值为 0（需要两次采样），之后为两次调用间的平均值。"""
        import psutil
        ncpu = psutil.cpu_count() or 1
        rows = []
        with self._proc_lock:
            seen = set()
            for p in psutil.process_iter():
                pid = p.pid
                if pid == 0:
                    continue
                seen.add(pid)
                proc = self._procs.get(pid)
                if proc is None:
                    proc = p
                    self._procs[pid] = proc
                    try:
                        proc.cpu_percent(None)
                    except Exception:  # noqa: BLE001
                        pass
                    continue
                try:
                    with proc.oneshot():
                        c = proc.cpu_percent(None) / ncpu
                        mem = proc.memory_info().rss
                        name = proc.name()
                    rows.append({"name": name, "pid": pid, "cpu": c, "mem": mem})
                except Exception:  # noqa: BLE001
                    continue
            for pid in list(self._procs):
                if pid not in seen:
                    del self._procs[pid]
        key = "mem" if by == "mem" else "cpu"
        rows.sort(key=lambda r: r[key], reverse=True)
        return rows[:n]
