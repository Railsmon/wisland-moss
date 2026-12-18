# -*- coding: utf-8 -*-
"""消息提醒：QQ / 微信 / 邮件。

三个来源：
  A. 轮询 Windows 通知数据库 wpndatabase.db（只读），新出现的 toast 按 PrimaryId 前缀映射。
  B. UI 收到 HSHELL_FLASH 时调用 on_flash(hwnd)，按进程名映射（8 秒内同类去重）。
  C. 邮件兜底：每 20 秒检查 Thunderbird 各账户 INBOX mbox 文件是否变大。

隐私：不对外暴露消息正文；邮件连发件人都不带。QQ/微信 仅可选带 "sender"（toast 第一行文字）。
"""
from __future__ import annotations

import configparser
import ctypes
import os
import re
import sqlite3
import threading
import time
from ctypes import wintypes
from pathlib import Path

from PySide6 import QtCore

from wisland.core.bg import launch, run_bg, ui
from wisland.core.config import cfg, expand

WPN_DB = os.path.expandvars(r"%LOCALAPPDATA%\Microsoft\Windows\Notifications\wpndatabase.db")
POLL_MS = 1000
MAIL_FILE_MS = 20_000
FLASH_DEDUPE_S = 8.0
MAIL_TOAST_GRACE_S = 60.0
HISTORY_MAX = 50

_FILETIME_EPOCH_DIFF = 116444736000000000  # 1601 -> 1970，单位 100ns


def filetime_to_epoch(ft) -> float:
    try:
        ft = int(ft)
    except (TypeError, ValueError):
        return time.time()
    if ft <= 0:
        return time.time()
    return (ft - _FILETIME_EPOCH_DIFF) / 1e7


import html
_TEXT_RE = re.compile(r"<text\b([^>]*?)(?<!/)>(.*?)</text>", re.S | re.I)
# QQ/微信 的 toast 里带 <toast launch="ntqq-notification://...">，就是“点通知打开哪个会话”的深链
_LAUNCH_RE = re.compile(r"<toast\b[^>]*?\blaunch\s*=\s*\"([^\"]+)\"", re.S | re.I)
_SKIP_SENDER = {"qq", "tim", "微信", "weixin", "wechat", "新消息", "系统通知"}

# QQ/TIM 的托盘、天气、频道、更新器等壳窗口也会闪任务栏，但它们不是聊天窗口
_FLASH_SHELL_TITLES = {
    "qq", "tim", "qq消息", "微信", "wechat", "weixin", "新消息", "系统通知",
    "天气", "qq空间", "qq邮箱", "qq音乐", "qq频道", "qq看点", "腾讯文档",
    "腾讯会议", "腾讯新闻", "qq运动", "qq钱包", "qq游戏", "qq直播", "qq阅读",
    "qq小程序", "qq安全中心", "qq安全", "安全中心", "登录", "登录qq", "设置",
    "更新", "检查更新", "版本更新", "主面板",
}
_FLASH_SHELL_RE = re.compile(
    r"^(qq|tim|微信|wechat|weixin)[\s\-–—_]*(登录|设置|更新|检查更新|主面板|快捷登录|"
    r"天气|频道|看点|空间|邮箱|音乐|文档|会议|小程序|游戏|直播|阅读|运动|钱包|安全|帮助)$", re.I)


def _is_shell_window(title: str) -> bool:
    t = (title or "").strip().lower()
    return (not t) or t in _FLASH_SHELL_TITLES or bool(_FLASH_SHELL_RE.match(t))


def toast_launch(payload) -> str:
    """从 toast XML 里取出 launch 深链（没有则返回空串）。"""
    try:
        s = payload.decode("utf-8", "replace") if isinstance(payload, (bytes, bytearray)) else str(payload or "")
        m = _LAUNCH_RE.search(s)
        return html.unescape(m.group(1)).strip() if m else ""
    except Exception:  # noqa: BLE001
        return ""


class _ToastWake(threading.Thread):
    """订阅「推送通知平台」事件日志：有新 toast 时叫醒一次轮询，替代每秒查库。

    思路来自岛仔（notification_wake.rs）：EvtSubscribe 订阅
    Microsoft-Windows-PushNotification-Platform/Operational 的 3052/3054/3055/3056/3153，
    有事件就 SetEvent。订阅失败时保持原来的 1 秒轮询。
    """

    CHANNEL = "Microsoft-Windows-PushNotification-Platform/Operational"
    QUERY = ("*[System[(EventID=3052 or EventID=3054 or EventID=3055 "
             "or EventID=3056 or EventID=3153)]]")
    EVT_SUBSCRIBE_TO_FUTURE_EVENTS = 1

    def __init__(self, on_wake):
        super().__init__(daemon=True, name="wisland-toast-wake")
        self.on_wake = on_wake
        self.stopped = threading.Event()
        self._evt = None
        self._sub = None
        self._event = None

    def _drain(self) -> None:
        buf = (ctypes.c_void_p * 16)()
        n = wintypes.DWORD(0)
        for _ in range(8):
            if not self._evt.EvtNext(self._sub, 16, buf, 0, 0, ctypes.byref(n)) or not n.value:
                return
            for i in range(n.value):
                if buf[i]:
                    self._evt.EvtClose(buf[i])

    def run(self):
        try:
            evt = ctypes.WinDLL("wevtapi")
            k32 = ctypes.WinDLL("kernel32")
            evt.EvtSubscribe.restype = ctypes.c_void_p
            evt.EvtSubscribe.argtypes = [ctypes.c_void_p, wintypes.HANDLE, wintypes.LPCWSTR,
                                         wintypes.LPCWSTR, ctypes.c_void_p, ctypes.c_void_p,
                                         ctypes.c_void_p, wintypes.DWORD]
            evt.EvtNext.argtypes = [ctypes.c_void_p, wintypes.DWORD, ctypes.POINTER(ctypes.c_void_p),
                                    wintypes.DWORD, wintypes.DWORD, ctypes.POINTER(wintypes.DWORD)]
            evt.EvtClose.argtypes = [ctypes.c_void_p]
            k32.CreateEventW.restype = wintypes.HANDLE
            k32.CreateEventW.argtypes = [ctypes.c_void_p, wintypes.BOOL, wintypes.BOOL, wintypes.LPCWSTR]
            k32.WaitForSingleObject.argtypes = [wintypes.HANDLE, wintypes.DWORD]
            k32.ResetEvent.argtypes = [wintypes.HANDLE]
            self._event = k32.CreateEventW(None, True, False, None)
            self._sub = evt.EvtSubscribe(None, self._event, self.CHANNEL, self.QUERY,
                                         None, None, None, self.EVT_SUBSCRIBE_TO_FUTURE_EVENTS)
            if not self._sub:
                print("[wake] 事件日志订阅失败，继续用轮询", flush=True)
                return
            self._evt = evt
            self._drain()
            print("[wake] 已订阅推送通知事件", flush=True)
            while not self.stopped.wait(0.3):
                if k32.WaitForSingleObject(self._event, 0) != 0:
                    continue
                k32.ResetEvent(self._event)
                self._drain()
                try:
                    self.on_wake()
                except Exception:  # noqa: BLE001
                    pass
        except Exception as e:  # noqa: BLE001
            print(f"[wake] 订阅异常：{e}", flush=True)
        finally:
            try:
                if self._sub and self._evt:
                    self._evt.EvtClose(self._sub)
            except Exception:  # noqa: BLE001
                pass
            self._sub = None
            self._evt = None

    def stop(self):
        self.stopped.set()


def toast_first_text(payload) -> str:
    """从 toast XML 中提取最有意义的发送者 / 群名，跳过自闭合 <text/>、attribution 与泛化应用名。"""
    try:
        s = payload.decode("utf-8", "replace") if isinstance(payload, (bytes, bytearray)) else str(payload or "")
        candidates: list[str] = []
        for attrs, body in _TEXT_RE.findall(s):
            if re.search(r'\bplacement\s*=\s*["\']?attribution["\']?', attrs, re.I):
                continue
            t = html.unescape(re.sub(r"<[^>]+>", "", body)).strip()
            if t:
                candidates.append(t[:40])
        if not candidates:
            return ""
        for t in candidates:
            if t.lower() not in _SKIP_SENDER:
                return t
        # 只剩应用名（QQ / 微信 / 新消息…）说明这条 toast 没有真实会话内容，不能当成新消息
        return ""
    except Exception:  # noqa: BLE001
        return ""


# ---------------- hwnd -> exe ----------------

_user32 = ctypes.WinDLL("user32", use_last_error=True)
_kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
_user32.GetWindowThreadProcessId.argtypes = [wintypes.HWND, ctypes.POINTER(wintypes.DWORD)]
_user32.GetWindowThreadProcessId.restype = wintypes.DWORD
_kernel32.OpenProcess.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.DWORD]
_kernel32.OpenProcess.restype = wintypes.HANDLE
_kernel32.QueryFullProcessImageNameW.argtypes = [wintypes.HANDLE, wintypes.DWORD, wintypes.LPWSTR,
                                                  ctypes.POINTER(wintypes.DWORD)]
_kernel32.QueryFullProcessImageNameW.restype = wintypes.BOOL
_kernel32.CloseHandle.argtypes = [wintypes.HANDLE]
PROCESS_QUERY_LIMITED_INFORMATION = 0x1000


def exe_of_hwnd(hwnd: int) -> str:
    """窗口句柄 -> 小写 exe 文件名（失败返回空串）。"""
    try:
        pid = wintypes.DWORD(0)
        _user32.GetWindowThreadProcessId(wintypes.HWND(int(hwnd)), ctypes.byref(pid))
        if not pid.value:
            return ""
        h = _kernel32.OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, False, pid.value)
        if h:
            try:
                buf = ctypes.create_unicode_buffer(1024)
                size = wintypes.DWORD(1024)
                if _kernel32.QueryFullProcessImageNameW(h, 0, buf, ctypes.byref(size)):
                    return os.path.basename(buf.value).lower()
            finally:
                _kernel32.CloseHandle(h)
        try:
            import psutil
            return psutil.Process(pid.value).name().lower()
        except Exception:  # noqa: BLE001
            return ""
    except Exception:  # noqa: BLE001
        return ""


# ---------------- Thunderbird ----------------

def thunderbird_profile() -> Path | None:
    root = Path(os.path.expandvars(r"%APPDATA%\Thunderbird"))
    ini = root / "profiles.ini"
    if not ini.exists():
        return None
    cp = configparser.ConfigParser(interpolation=None)
    try:
        cp.read(ini, encoding="utf-8")
    except Exception:  # noqa: BLE001
        return None
    cand: list[tuple[str, bool]] = []
    for sec in cp.sections():
        if sec.lower().startswith("install") and cp[sec].get("default"):
            cand.append((cp[sec]["default"], True))
    for sec in cp.sections():
        s = cp[sec]
        if sec.lower().startswith("profile") and s.get("path") and s.get("default") == "1":
            cand.append((s["path"], s.get("isrelative", "1") == "1"))
    for sec in cp.sections():
        s = cp[sec]
        if sec.lower().startswith("profile") and s.get("path"):
            cand.append((s["path"], s.get("isrelative", "1") == "1"))
    for path, rel in cand:
        p = (root / path) if rel else Path(path)
        if (p / "ImapMail").is_dir() or (p / "Mail").is_dir():
            return p
    return None


def inbox_files(profile: Path) -> list[Path]:
    out = []
    for sub in ("ImapMail", "Mail"):
        base = profile / sub
        if not base.is_dir():
            continue
        for dirpath, _dirs, files in os.walk(base):
            for f in files:
                if f in ("INBOX", "Inbox"):
                    out.append(Path(dirpath) / f)
    return out


# ---------------- service ----------------

_BUILTIN_TOAST_APPS = {
    "QQ": {"name": "QQ", "kind": "qq"},
    "Tencent.QQ": {"name": "QQ", "kind": "qq"},
    "com.tencent.qq": {"name": "QQ", "kind": "qq"},
    "TIM": {"name": "TIM", "kind": "qq"},
    "Weixin": {"name": "微信", "kind": "wechat"},
    "WeChat": {"name": "微信", "kind": "wechat"},
    "Tencent.WeChat": {"name": "微信", "kind": "wechat"},
    "ThunderbirdToast": {"name": "邮件", "kind": "mail"},
    "MailMaster": {"name": "邮箱大师", "kind": "mail"},
    "Netease.MailMaster": {"name": "邮箱大师", "kind": "mail"},
    "网易邮箱": {"name": "网易邮箱", "kind": "mail"},
    "163邮箱": {"name": "网易邮箱", "kind": "mail"},
    "126邮箱": {"name": "网易邮箱", "kind": "mail"},
    "mail.163.com": {"name": "网易邮箱", "kind": "mail"},
    "mail.126.com": {"name": "网易邮箱", "kind": "mail"},
    "yeah.net": {"name": "网易邮箱", "kind": "mail"},
    "Foxmail": {"name": "Foxmail", "kind": "mail"},
    "Microsoft.Office.OUTLOOK": {"name": "Outlook", "kind": "mail"},
    "Microsoft.OutlookForWindows": {"name": "Outlook", "kind": "mail"},
    "Gmail": {"name": "Gmail", "kind": "mail"},
    "mail.google.com": {"name": "Gmail", "kind": "mail"},
    "163邮箱": {"name": "网易邮箱", "kind": "mail"},
    "mail.163.com": {"name": "网易邮箱", "kind": "mail"},
}

_BUILTIN_FLASH_PROCS = {
    "qq.exe": {"name": "QQ", "kind": "qq"},
    "qqnt.exe": {"name": "QQ", "kind": "qq"},
    "tim.exe": {"name": "QQ", "kind": "qq"},
    "weixin.exe": {"name": "微信", "kind": "wechat"},
    "wechat.exe": {"name": "微信", "kind": "wechat"},
    "thunderbird.exe": {"name": "邮件", "kind": "mail"},
    "mailmaster.exe": {"name": "邮箱大师", "kind": "mail"},
    "neteasemail.exe": {"name": "网易邮箱", "kind": "mail"},
    "foxmail.exe": {"name": "Foxmail", "kind": "mail"},
    "olk.exe": {"name": "Outlook", "kind": "mail"},
    "outlook.exe": {"name": "Outlook", "kind": "mail"},
}


class NotifyService(QtCore.QObject):
    notified = QtCore.Signal(dict)        # {kind, name, source:'toast'|'flash'|'file', time, [sender]}
    counts_changed = QtCore.Signal(dict)  # {kind: n}

    def __init__(self, parent=None):
        super().__init__(parent)
        ui(lambda: None)  # 让 bg 的 invoker 在主线程创建（否则 on_done 回调发不回来）
        self.counts: dict[str, int] = {}
        self.history: list[dict] = []
        self._last_by_kind: dict[str, float] = {}
        # kind -> (hwnd, 时间)：任务栏闪烁时记下是哪个窗口，点卡片时直接切回那个聊天窗口
        self._last_hwnd: dict[str, tuple[int, float]] = {}
        # kind -> (深链, 时间)：toast 里带的“打开这个会话”链接（QQ 的 ntqq-notification://）
        self._last_launch: dict[str, tuple[str, float]] = {}
        self._last_mail_toast = 0.0
        self._max_id: int | None = None
        self._seen: set[tuple[int, int]] | None = None
        self._busy = False
        self._mail_busy = False
        self._lock = threading.Lock()
        self._inbox_state: dict[str, tuple[int, float]] | None = None
        self._profile: Path | None = None
        self._running = False
        self._wake: _ToastWake | None = None
        self.winrt_access: int | None = None

        self._timer = QtCore.QTimer(self)
        self._timer.setInterval(POLL_MS)
        self._timer.timeout.connect(self._tick)
        self._mail_timer = QtCore.QTimer(self)
        self._mail_timer.setInterval(MAIL_FILE_MS)
        self._mail_timer.timeout.connect(self._mail_tick)

    # ---------- lifecycle ----------
    def start(self):
        self._running = True
        self._timer.start()
        self._mail_timer.start()
        self._probe_winrt()
        self._start_wake()
        self._tick()
        self._mail_tick()

    def _probe_winrt(self):
        """装了 winrt 就能用官方 API 查通知访问权限（0=未决定 1=允许 2=拒绝）。

        未决定时在后台发起一次授权申请；Windows 允许后（日志里 status=1）才能改用
        UserNotificationListener 读通知。未打包的桌面程序经常直接被拒，此时继续用通知库。
        """
        self.winrt_access = None
        self._winrt_listener = None
        try:
            from winrt.windows.ui.notifications.management import UserNotificationListener
            self._winrt_listener = UserNotificationListener.current
            self.winrt_access = int(self._winrt_listener.get_access_status())
            print(f"[winrt] 通知访问状态={self.winrt_access}（0=未决定 1=允许 2=拒绝）", flush=True)
            if self.winrt_access == 0:
                run_bg(self._request_winrt_access)
        except Exception as e:  # noqa: BLE001
            self._winrt_listener = None
            print(f"[winrt] 不可用：{e}", flush=True)

    def _request_winrt_access(self):
        try:
            status = int(self._winrt_listener.request_access_async().get())
            self.winrt_access = status
            print(f"[winrt] 授权申请结果={status}（1=允许）", flush=True)
        except Exception as e:  # noqa: BLE001
            print(f"[winrt] 授权申请失败：{e}", flush=True)

    def _start_wake(self):
        """有事件日志订阅时，把轮询降频到 4 秒兜底；订阅失败保持 1 秒。"""
        self._wake = None
        try:
            self._wake = _ToastWake(lambda: ui(self._tick))
            self._wake.start()
            self._timer.setInterval(max(POLL_MS, 4000))
        except Exception:  # noqa: BLE001
            self._wake = None

    def stop(self):
        self._running = False
        self._timer.stop()
        self._mail_timer.stop()
        w = getattr(self, "_wake", None)
        if w is not None:
            try:
                w.stop()
            except Exception:  # noqa: BLE001
                pass

    # ---------- public ----------
    def dnd_active(self, now: float | None = None) -> bool:
        """免打扰：显式开关、专注期间、或配置的免打扰时间段。"""
        now = time.time() if now is None else now
        if bool(cfg.get("notify.dnd", False)):
            return True
        if bool(cfg.get("focus.dnd", True)):
            focus = getattr(self, "focus", None)
            if focus is not None:
                try:
                    if focus.is_focusing():
                        return True
                except Exception:  # noqa: BLE001
                    pass
        s = str(cfg.get("notify.dnd_start") or "").strip()
        e = str(cfg.get("notify.dnd_end") or "").strip()
        if s and e:
            try:
                def minutes(v):
                    h, m = v.split(":", 1)
                    return int(h) * 60 + int(m)
                cur = time.localtime(now)
                cm = cur.tm_hour * 60 + cur.tm_min
                a, b = minutes(s), minutes(e)
                if a <= b:
                    return a <= cm < b
                return cm >= a or cm < b
            except Exception:  # noqa: BLE001
                pass
        return False

    def is_muted(self, kind: str) -> bool:
        return kind in [str(k) for k in (cfg.get("notify.muted_apps") or [])]

    def set_muted(self, kind: str, muted: bool):
        cur = [str(k) for k in (cfg.get("notify.muted_apps") or [])]
        if muted and kind not in cur:
            cur.append(kind)
        elif not muted:
            cur = [k for k in cur if k != kind]
        cfg.set("notify.muted_apps", cur)

    def clear_history(self):
        self.history.clear()
        self.counts = {k: 0 for k in self.counts}
        self.counts_changed.emit(dict(self.counts))

    def clear(self, kind: str):
        if self.counts.get(kind):
            self.counts[kind] = 0
            self.counts_changed.emit(dict(self.counts))

    @staticmethod
    def _procs() -> dict:
        procs = dict(_BUILTIN_FLASH_PROCS)
        procs.update({str(k).lower(): v for k, v in (cfg.get("notify.flash_processes") or {}).items()})
        return procs

    def _chat_window(self, kind: str, procs: dict | None = None) -> int | None:
        """最近一次闪动的窗口（就是新消息所在的聊天窗口）；失效时退回该应用最上面的可见窗口。"""
        procs = procs if procs is not None else self._procs()
        exes = {exe for exe, m in procs.items() if m.get("kind") == kind}
        if not exes:
            return None
        seen = self._last_hwnd.get(kind)
        if seen:
            hwnd, when = seen
            try:
                if (time.time() - when < 600 and bool(_user32.IsWindow(int(hwnd)))
                        and exe_of_hwnd(int(hwnd)) in exes):
                    return int(hwnd)
            except Exception:  # noqa: BLE001
                pass
        win = getattr(self, "windows", None)
        if win is None:
            return None
        try:
            h = win.find_any_window(exes)
            if h:
                return int(h)
        except Exception:  # noqa: BLE001
            pass
        return None

    def open(self, kind: str):
        """点消息卡片：优先切到刚才闪动的聊天窗口（效果等于点 Windows 通知），再退回普通打开。"""
        procs = self._procs()
        fallback_exe = next((exe for exe, m in procs.items() if m.get("kind") == kind), "")
        path = expand(cfg.get(f"notify.open.{kind}") or "") or fallback_exe
        exes = {exe for exe, m in procs.items() if m.get("kind") == kind}
        hwnd = self._chat_window(kind, procs)
        win = getattr(self, "windows", None)
        # 排查用：点卡片时把命中的窗口写进 data/wisland.log
        try:
            print(f"[notify] open({kind}) hwnd={hwnd} path={path}", flush=True)
        except Exception:  # noqa: BLE001
            pass
        # 1) toast 里带的深链最准：点通知打开的就是那个会话窗口（QQ: ntqq-notification://）
        uri, when = self._last_launch.get(kind, ("", 0.0))
        if uri and time.time() - when < 1800:
            try:
                os.startfile(uri)  # noqa: S606
                print(f"[notify] open({kind}) launch -> {uri[:100]}", flush=True)
                self.clear(kind)
                return
            except Exception:  # noqa: BLE001
                pass
        # 2) 微信没有系统通知/深链，UIA 也读不到会话项：切出主窗口后按布局点开最新会话
        if kind == "wechat" and win is not None:
            try:
                h = hwnd or win.hotkey_open_any(exes, "show")
                if h and win.open_latest_chat(h):
                    print(f"[notify] open(wechat) latest chat hwnd={h}", flush=True)
                    self.clear(kind)
                    return
            except Exception:  # noqa: BLE001
                pass
        if hwnd and win is not None and win.activate(hwnd):
            self.clear(kind)
            return
        # QQ「打开最新未读消息窗口」热键：原生弹出新消息所在的聊天窗口（不白屏、不用点托盘）
        if win is not None and kind in ("qq", "wechat"):
            try:
                h = win.hotkey_open_any(exes, "unread")
                if h and win.activate(h):
                    self.clear(kind)
                    return
            except Exception:  # noqa: BLE001
                pass
        # 收在托盘里（没有可见窗口）：模拟点一下托盘图标，QQ 自己会把主面板显示出来
        if win is not None and exes and kind in ("qq", "wechat"):
            try:
                h = win.tray_click(exes)
                if h and win.activate(h):
                    self.clear(kind)
                    return
            except Exception:  # noqa: BLE001
                pass
        if path:
            opener = getattr(self, "opener", None)     # app.py 注入：已打开则切换窗口
            if opener is not None:
                opener(path)
            else:
                launch(path)
        self.clear(kind)

    def on_flash(self, hwnd: int):
        try:
            ihwnd = int(hwnd)
            n = _user32.GetWindowTextLengthW(ihwnd)
            tb = ctypes.create_unicode_buffer(n + 1)
            _user32.GetWindowTextW(ihwnd, tb, n + 1)
            # 不可见或无标题的后台辅助窗口（如 Electron 离屏容器）不触发误报
            if not _user32.IsWindowVisible(ihwnd) or _user32.GetWindowTextLengthW(ihwnd) <= 0:
                return
            fg = int(_user32.GetForegroundWindow() or 0)
            exe = exe_of_hwnd(ihwnd)
            # 正在前台聊天查看的窗口自身闪烁不再重复弹“新消息”
            if ihwnd == fg or not exe:
                return
            if fg and exe_of_hwnd(fg) == exe.lower():
                return
            procs = dict(_BUILTIN_FLASH_PROCS)
            procs.update({str(k).lower(): v for k, v in (cfg.get("notify.flash_processes") or {}).items()})
            m = procs.get(exe.lower())
            if not m:
                return
            kind = m.get("kind", exe)
            # QQ 的托盘 / 天气 / 频道 / 更新器等壳窗口闪动不代表有新会话消息
            if kind in ("qq", "wechat") and _is_shell_window(tb.value):
                return
            now = time.time()
            # 记下闪动的窗口：QQ/微信 新消息通常会先闪对应的聊天窗口，点卡片时直接切回去
            self._last_hwnd[kind] = (ihwnd, now)
            if now - self._last_by_kind.get(kind, 0) < FLASH_DEDUPE_S:
                return
            self._emit({"kind": kind, "name": m.get("name", kind), "source": "flash", "time": now})
        except Exception:  # noqa: BLE001
            pass

    # ---------- internal ----------
    def _emit(self, d: dict):
        kind = d["kind"]
        now = time.time()
        if self.is_muted(kind):
            return
        d = dict(d)
        d.setdefault("event_id", f"{kind}:{d.get('source', '')}:{int(now * 1000)}")
        window = max(0.5, float(cfg.get("notify.dedupe_window_s") or 8.0))
        # 统一去重：同应用、同来源事件、同会话/发件人、在时间窗内只算一次。
        # 关键：不同应用（kind 不同）或不同会话（sender 不同）即使文字相同也不会合并。
        for item in self.history[:6]:
            if item.get("kind") != kind:
                continue
            age = now - float(item.get("time") or 0)
            if age > window:
                continue
            same_sender = (item.get("sender") or "") == (d.get("sender") or "")
            # toast 补全 2.5 秒内的 flash：保持原有行为，就地合并
            flash_to_toast = (d.get("source") == "toast" and item.get("source") == "flash" and age < 2.5)
            ids = (item.get("event_id"), d.get("event_id"))
            merge_win = max(0.5, float(cfg.get("notify.merge_window_s") or 4.0))
            if flash_to_toast:
                same_event = True
            elif ids[0] and ids[1]:
                # 两边都有明确事件标识时只认同一事件；同一发送者连续发来的不同事件不能误合并
                same_event = ids[0] == ids[1]
            else:
                # 没有 event_id 的渠道（部分闪屏/旧文件通知）按 来源应用 + 会话 + 较短合并窗口 聚合
                same_event = (same_sender and item.get("source") == d.get("source")
                              and age <= merge_win)
            if same_event:
                if d.get("sender") and not item.get("sender"):
                    item["sender"] = d["sender"]
                if d.get("launch"):
                    item["launch"] = d["launch"]
                if d.get("source") == "toast":
                    item["source"] = "toast"
                if bool(cfg.get("notify.merge", True)):
                    item["count"] = int(item.get("count") or 1) + 1
                item["time"] = now
                self._last_by_kind[kind] = now
                if not self.dnd_active(now):
                    self.notified.emit(dict(item))
                self.counts_changed.emit(dict(self.counts))
                return
        self._last_by_kind[kind] = now
        if kind == "mail":
            d.pop("sender", None)
            if d.get("source") == "toast":
                self._last_mail_toast = now
        d["count"] = 1
        self.history.insert(0, d)
        del self.history[HISTORY_MAX:]
        self.counts[kind] = self.counts.get(kind, 0) + 1
        if not self.dnd_active(now):
            self.notified.emit(d)
        self.counts_changed.emit(dict(self.counts))

    @staticmethod
    def _map_handler(primary: str, apps: dict):
        # 支持自定义配置与内置常见 IM / 邮件应用匹配（跳过 QQExtension 等扩展）
        if not primary:
            return None
        merged = dict(_BUILTIN_TOAST_APPS)
        merged.update(apps or {})
        base = os.path.splitext(os.path.basename(primary.replace("\\", "/")))[0]
        for candidate in (primary, base):
            low = candidate.lower()
            for prefix, m in merged.items():
                p_low = prefix.lower()
                if low.startswith(p_low):
                    rest = candidate[len(prefix):]
                    if not rest or not rest[0].isalnum():
                        return m
        return None

    def _tick(self):
        if self._busy or not self._running:
            return
        self._busy = True
        run_bg(self._poll_db, on_done=self._on_rows, on_error=lambda e: setattr(self, "_busy", False))

    def _query(self, sql: str, args=()):
        uri = "file:" + WPN_DB.replace("\\", "/") + "?mode=ro"
        last = None
        for _ in range(4):
            try:
                con = sqlite3.connect(uri, uri=True, timeout=1.0)
                try:
                    return con.execute(sql, args).fetchall()
                finally:
                    con.close()
            except sqlite3.OperationalError as e:
                last = e
                if "locked" in str(e).lower() or "busy" in str(e).lower():
                    time.sleep(0.15)
                    continue
                raise
        raise last  # type: ignore[misc]

    def _poll_db(self):
        if not os.path.exists(WPN_DB):
            return []
        rows = self._query(
            "SELECT n.Id, h.PrimaryId, n.ArrivalTime, n.Type, n.Payload FROM Notification n "
            "JOIN NotificationHandler h ON h.RecordId = n.HandlerId ORDER BY n.Id")
        keys = {(int(r[0]), int(r[2] or 0)) for r in rows}
        if self._seen is None:
            self._seen = keys
            self._max_id = max((k[0] for k in keys), default=0)
            return []
        fresh = [r for r in rows if (int(r[0]), int(r[2] or 0)) not in self._seen]
        self._seen = keys
        self._max_id = max((k[0] for k in keys), default=0)
        return fresh

    def _on_rows(self, rows):
        self._busy = False
        if not rows:
            return
        apps = cfg.get("notify.toast_apps") or {}
        for _id, primary, arrival, ntype, payload in rows:
            try:
                if str(ntype or "").lower() not in ("toast", ""):
                    continue
                m = self._map_handler(str(primary or ""), apps)
                if not m:
                    continue
                kind = m.get("kind", "other")
                sender = ""
                if kind in ("qq", "wechat"):
                    sender = toast_first_text(payload)
                    # 只有应用名、没有会话/发件人的 toast，多半是登录/更新/广告类系统通知
                    if not sender:
                        continue
                d = {"kind": kind, "name": m.get("name", kind), "source": "toast",
                     "time": filetime_to_epoch(arrival)}
                if kind in ("qq", "wechat"):
                    d["sender"] = sender
                    uri = toast_launch(payload)
                    if uri:
                        d["launch"] = uri
                        self._last_launch[kind] = (uri, time.time())
                self._emit(d)
            except Exception:  # noqa: BLE001
                continue

    # ---------- recent (debug / test) ----------
    def recent_mapped(self, n: int = 3) -> list[dict]:
        """数据库里最近 n 条已映射通知（阻塞，供测试；不含正文）。"""
        apps = cfg.get("notify.toast_apps") or {}
        rows = self._query(
            "SELECT n.Id, h.PrimaryId, n.ArrivalTime, n.Type, n.Payload FROM Notification n "
            "JOIN NotificationHandler h ON h.RecordId = n.HandlerId ORDER BY n.Id DESC LIMIT 500")
        out = []
        for _id, primary, arrival, ntype, payload in rows:
            m = self._map_handler(str(primary or ""), apps)
            if m and str(ntype or "").lower() == "toast":
                d = {"id": _id, "kind": m.get("kind"), "time": filetime_to_epoch(arrival),
                     "sender_len": len(toast_first_text(payload))}
                out.append(d)
                if len(out) >= n:
                    break
        return out

    # ---------- mail file fallback ----------
    def _mail_tick(self):
        if self._mail_busy or not self._running:
            return
        self._mail_busy = True
        run_bg(self._scan_inbox, on_done=self._on_inbox, on_error=lambda e: setattr(self, "_mail_busy", False))

    def _scan_inbox(self):
        if self._profile is None:
            self._profile = thunderbird_profile()
        if self._profile is None:
            return None
        st = {}
        for p in inbox_files(self._profile):
            try:
                s = p.stat()
                st[str(p)] = (s.st_size, s.st_mtime)
            except OSError:
                continue
        return st

    def _on_inbox(self, st):
        self._mail_busy = False
        if st is None:
            return
        prev = self._inbox_state
        self._inbox_state = st
        if prev is None:
            return
        grew = any(path in prev and size > prev[path][0] for path, (size, _m) in st.items())
        if grew and time.time() - self._last_mail_toast > MAIL_TOAST_GRACE_S:
            m = (cfg.get("notify.toast_apps") or {}).get("ThunderbirdToast") or {}
            self._emit({"kind": "mail", "name": m.get("name", "邮件"), "source": "file", "time": time.time()})
