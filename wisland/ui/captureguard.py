# -*- coding: utf-8 -*-
"""截图守卫。

微信 / QQ 的截图快捷键按下后，会立刻用 GDI 把整屏 BitBlt 成一张"冻结图"，再在冻结图上选区。
这类抓屏直接读屏幕 DC，不走 DWM 的捕获接口，所以 SetWindowDisplayAffinity
（WDA_EXCLUDEFROMCAPTURE）对它们无效 —— 灵动岛照样会出现在截图里。

这种情况下只能抢在抓屏之前把窗口从屏幕上摘下来：这里装一个低级键盘钩子（只监听、不拦截），
命中截图类快捷键、且前台是微信 / QQ 时，立即 SW_HIDE 灵动岛并 DwmFlush 让合成帧立刻生效，
等截图结束（按下 Esc 或 1.6 秒后）再恢复。系统截图 / 录屏走 DWM，仍然由 WDA 那条路负责。
"""
from __future__ import annotations

import ctypes
import os
import time
from ctypes import wintypes

from PySide6 import QtCore

WH_KEYBOARD_LL = 13
WM_KEYDOWN = 0x0100
WM_SYSKEYDOWN = 0x0104
VK_ESCAPE = 0x1B
VK_SNAPSHOT = 0x2C          # PrintScreen
VK_A = 0x41
VK_MENU = 0x12
LLKHF_ALTDOWN = 0x20

# 会"按下快捷键就立刻冻结整屏"的截图工具：微信 / 企业微信 / QQ / TIM
CAPTURE_APPS = {"wechat.exe", "weixin.exe", "wxwork.exe", "qq.exe", "qqnt.exe", "tim.exe"}

_HOLD_MS = 1600             # 截图结束后多久恢复（取选区往往要几秒，给足时间）


def _log(msg: str):
    """临时调试：记录钩子命中与隐藏/恢复的时间点，排查与抓屏的时序竞争。"""
    try:
        path = os.path.join(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))),
                            "data", "capture_debug.log")
        with open(path, "a", encoding="utf-8") as f:
            f.write("%.3f %s\n" % (time.perf_counter(), msg))
    except Exception:  # noqa: BLE001
        pass


class KBDLLHOOKSTRUCT(ctypes.Structure):
    _fields_ = [("vkCode", wintypes.DWORD), ("scanCode", wintypes.DWORD), ("flags", wintypes.DWORD),
                ("time", wintypes.DWORD), ("dwExtraInfo", ctypes.c_size_t)]


def _foreground_exe() -> str:
    try:
        u = ctypes.WinDLL("user32")
        k = ctypes.WinDLL("kernel32")
        hwnd = u.GetForegroundWindow()
        pid = wintypes.DWORD()
        u.GetWindowThreadProcessId(hwnd, ctypes.byref(pid))
        if not pid.value:
            return ""
        # PROCESS_QUERY_LIMITED_INFORMATION
        h = k.OpenProcess(0x1000, False, pid.value)
        if not h:
            return ""
        try:
            buf = ctypes.create_unicode_buffer(512)
            size = wintypes.DWORD(len(buf))
            if k.QueryFullProcessImageNameW(h, 0, buf, ctypes.byref(size)):
                return os.path.basename(buf.value).lower()
        finally:
            k.CloseHandle(h)
    except Exception:  # noqa: BLE001
        return ""
    return ""


class CaptureGuard(QtCore.QObject):
    """只在"截图里隐藏"打开时安装：键盘钩子 + 短暂隐藏灵动岛。"""

    def __init__(self, island):
        super().__init__(island)
        self.island = island
        self.handle = None
        self._proc = None
        self._u = None
        self._timer = QtCore.QTimer(self, singleShot=True, interval=_HOLD_MS, timeout=self._restore)

    # ------------------------------------------------------------------ 钩子
    def install(self):
        if self.handle:
            return
        u = ctypes.WinDLL("user32", use_last_error=True)
        k = ctypes.WinDLL("kernel32", use_last_error=True)
        LRESULT = ctypes.c_ssize_t
        HOOKPROC = ctypes.WINFUNCTYPE(LRESULT, ctypes.c_int, wintypes.WPARAM, wintypes.LPARAM)
        u.SetWindowsHookExW.argtypes = [ctypes.c_int, HOOKPROC, wintypes.HINSTANCE, wintypes.DWORD]
        u.SetWindowsHookExW.restype = ctypes.c_void_p
        u.CallNextHookEx.argtypes = [ctypes.c_void_p, ctypes.c_int, wintypes.WPARAM, wintypes.LPARAM]
        u.CallNextHookEx.restype = LRESULT
        u.UnhookWindowsHookEx.argtypes = [ctypes.c_void_p]
        u.GetAsyncKeyState.argtypes = [ctypes.c_int]
        u.GetAsyncKeyState.restype = ctypes.c_short
        k.GetModuleHandleW.restype = wintypes.HMODULE
        self._u = u

        def _alt_down(flags: int) -> bool:
            # 物理按键时钩子会带 LLKHF_ALTDOWN；模拟注入的输入没有这个位，用 GetAsyncKeyState 兜底
            return bool(flags & LLKHF_ALTDOWN) or bool(u.GetAsyncKeyState(VK_MENU) & 0x8000)

        def proc(code, wparam, lparam):
            if code < 0:
                return u.CallNextHookEx(self.handle, code, wparam, lparam)
            if wparam in (WM_KEYDOWN, WM_SYSKEYDOWN):
                info = ctypes.cast(lparam, ctypes.POINTER(KBDLLHOOKSTRUCT)).contents
                vk = int(info.vkCode)
                if vk == VK_ESCAPE and self._timer.isActive():
                    self._restore()                     # 取消截图：立刻回位
                elif vk == VK_SNAPSHOT:
                    self._hide()                        # 系统截图：先藏再让它抓
                elif vk == VK_A and _alt_down(int(info.flags)):
                    if _foreground_exe() in CAPTURE_APPS:
                        self._hide()                    # 微信 / QQ 的 Alt+A：抓屏前就藏起来
            return u.CallNextHookEx(self.handle, code, wparam, lparam)

        self._proc = HOOKPROC(proc)
        self.handle = u.SetWindowsHookExW(WH_KEYBOARD_LL, self._proc, k.GetModuleHandleW(None), 0)

    def remove(self):
        if self.handle:
            try:
                self._u.UnhookWindowsHookEx(self.handle)
            except Exception:  # noqa: BLE001
                pass
        self.handle = None
        self._proc = None
        self._restore()

    # ------------------------------------------------------------------ 动作
    def _hide(self):
        try:
            _log("hide: begin")
            self.island.set_capture_hidden(True)
            # 抓屏读的是已经合成的桌面：立刻 DwmFlush 一次，保证隐藏已经落到这一帧里
            ctypes.WinDLL("dwmapi").DwmFlush()
            _log("hide: done")
        except Exception as e:  # noqa: BLE001
            _log("hide: error %r" % (e,))
        self._timer.start()

    def _restore(self):
        _log("restore: begin")
        self._timer.stop()
        try:
            self.island.set_capture_hidden(False)
            _log("restore: done")
        except Exception as e:  # noqa: BLE001
            _log("restore: error %r" % (e,))
