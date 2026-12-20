# -*- coding: utf-8 -*-
"""摄像头开启提醒（隐私保护）。

只读取 Windows 系统自身的「摄像头使用记录」（CapabilityAccessManager ConsentStore\\webcam）：
- 通过 LastUsedTimeStart / LastUsedTimeStop 判断某应用当前是否正在使用摄像头；
- 非打包应用可从系统记录的应用路径还原 exe 名称，打包应用可得到包标识；
- 不打开摄像头、不采集画面、不保存图像、不上传任何信息、不猜测进程。

检测状态与提醒开关分离：即使关闭提醒，只要检测受支持仍会更新状态。
"""
from __future__ import annotations

import ctypes
import os
import threading
import time

from PySide6 import QtCore

from ..core.config import cfg

try:
    import winreg
except ImportError:  # pragma: no cover
    winreg = None

CONSENT_SUBKEY = r"Software\Microsoft\Windows\CurrentVersion\CapabilityAccessManager\ConsentStore\webcam"
BACKEND = r"Windows ConsentStore\webcam (LastUsedTimeStart/Stop)"
_NONPACKAGED = "NonPackaged"
_STOP_CONFIRM_MS = 800          # 停止使用需二次确认，避免切换应用瞬间闪烁
_SAFETY_POLL_MS = 15_000        # 注册表通知之外的兜底刷新（休眠唤醒等）

# 仅映射系统自带的已知包标识；其他包直接显示可靠的包名，不猜测
_PACKAGE_NAMES = {
    "Microsoft.WindowsCamera_8wekyb3d8bbwe": "Windows 相机",
    "Microsoft.ScreenSketch_8wekyb3d8bbwe": "截图工具",
    "Microsoft.Windows.Photos_8wekyb3d8bbwe": "照片",
    "Microsoft.ZuneVideo_8wekyb3d8bbwe": "媒体播放器",
    "Microsoft.GamingApp_8wekyb3d8bbwe": "Xbox",
    "Microsoft.XboxGamingOverlay_8wekyb3d8bbwe": "Xbox Game Bar",
    "Microsoft.Teams_8wekyb3d8bbwe": "Teams",
    "Microsoft.YourPhone_8wekyb3d8bbwe": "手机连接",
}

STATE_UNUSED = "unused"
STATE_IN_USE = "in_use"
STATE_UNKNOWN = "unknown"
STATE_UNAVAILABLE = "unavailable"

STATE_LABELS = {
    STATE_UNUSED: "摄像头未使用",
    STATE_IN_USE: "摄像头正在使用",
    STATE_UNKNOWN: "摄像头状态未知",
    STATE_UNAVAILABLE: "摄像头检测不可用",
}


def _app_label_from_nonpackaged(raw: str) -> str:
    """NonPackaged 子键名：路径分隔符被编码成 #。只返回可读应用名，不暴露完整路径。"""
    s = str(raw or "")
    if not s:
        return ""
    path = s.replace("#", "\\")
    base = path.rsplit("\\", 1)[-1].strip()
    low = base.lower()
    for ext in (".exe", ".com", ".bat", ".cmd", ".scr", ".msi"):
        if low.endswith(ext):
            base = base[:-len(ext)]
            break
    # 去掉常见架构后缀不处理（EMEET STUDIO 等保持原样）；截断异常长名称
    return base[:48]


def _app_label_from_package(family: str) -> str:
    fam = str(family or "").strip()
    if not fam:
        return ""
    if fam in _PACKAGE_NAMES:
        return _PACKAGE_NAMES[fam]
    # 包族名 = 包名_发布者ID：前半段是 Windows 提供的可靠包名
    name = fam.rsplit("_", 1)[0] if "_" in fam else fam
    return (name or fam)[:48]


def _is_currently_using(start: int, stop: int) -> bool:
    """Windows 隐私记录语义：Start>0 且（Stop 不存在/为 0 或 Stop 早于 Start）= 正在使用。"""
    try:
        st = int(start or 0)
        sp = int(stop or 0)
    except (TypeError, ValueError):
        return False
    if st <= 0:
        return False
    if sp <= 0:
        return True
    return sp < st


def _read_times(key) -> tuple[int, int]:
    start = stop = 0
    try:
        start = int(winreg.QueryValueEx(key, "LastUsedTimeStart")[0])
    except OSError:
        start = 0
    try:
        stop = int(winreg.QueryValueEx(key, "LastUsedTimeStop")[0])
    except OSError:
        stop = 0
    return start, stop


def _enum_keys(root) -> list[str]:
    """枚举子键。只有 ERROR_NO_MORE_ITEMS 才代表枚举结束，其它错误必须往上抛，
    否则一次权限错误会被当成「没有记录」，进而误报「摄像头未使用」。"""
    out: list[str] = []
    i = 0
    while True:
        try:
            out.append(winreg.EnumKey(root, i))
        except OSError as e:
            if getattr(e, "winerror", None) == 259:      # ERROR_NO_MORE_ITEMS
                break
            raise
        i += 1
    return out


def read_consent_store() -> dict:
    """读取当前用户摄像头隐私记录，返回状态字典（不抛出到 UI）。

    仅依赖受支持的 Windows 隐私记录；无法读取时返回 unknown / unavailable，绝不伪造 unused。
    """
    now = time.time()
    base = {
        "state": STATE_UNKNOWN, "supported": False, "app_name": "", "app_id": "",
        "active_count": 0, "reason": "", "last_check": now, "backend": BACKEND,
    }
    if os.name != "nt" or winreg is None:
        base.update(state=STATE_UNAVAILABLE, reason="当前系统不是 Windows，无法读取摄像头使用记录")
        return base
    try:
        root = winreg.OpenKey(winreg.HKEY_CURRENT_USER, CONSENT_SUBKEY, 0, winreg.KEY_READ)
    except FileNotFoundError:
        base.update(state=STATE_UNAVAILABLE,
                    reason="Windows 未提供摄像头使用记录（ConsentStore\\webcam 不存在）")
        return base
    except PermissionError as e:
        base.update(state=STATE_UNAVAILABLE, reason=f"无权读取摄像头使用记录：{e}")
        return base
    except OSError as e:
        base.update(state=STATE_UNAVAILABLE, reason=f"无法打开摄像头使用记录：{e}")
        return base

    base["supported"] = True
    active: list[tuple[int, str, str]] = []    # (start, app_name, app_id)
    entries = 0
    errors = 0
    try:
        with root:
            for name in _enum_keys(root):
                if name == _NONPACKAGED:
                    try:
                        with winreg.OpenKey(root, _NONPACKAGED, 0, winreg.KEY_READ) as np_root:
                            for sub in _enum_keys(np_root):
                                entries += 1
                                try:
                                    with winreg.OpenKey(np_root, sub, 0, winreg.KEY_READ) as sk:
                                        st, sp = _read_times(sk)
                                except FileNotFoundError:
                                    continue
                                except OSError:
                                    errors += 1
                                    continue
                                if _is_currently_using(st, sp):
                                    label = _app_label_from_nonpackaged(sub)
                                    active.append((st, label, label))
                    except FileNotFoundError:
                        continue
                    except OSError:
                        errors += 1
                    continue
                entries += 1
                try:
                    with winreg.OpenKey(root, name, 0, winreg.KEY_READ) as sk:
                        st, sp = _read_times(sk)
                except FileNotFoundError:
                    continue
                except OSError:
                    errors += 1
                    continue
                if _is_currently_using(st, sp):
                    label = _app_label_from_package(name)
                    active.append((st, label, name))
    except OSError as e:
        base.update(state=STATE_UNKNOWN, reason=f"读取摄像头使用记录失败：{e}")
        return base

    if active:
        active.sort(key=lambda x: x[0], reverse=True)
        st, label, app_id = active[0]
        base.update(state=STATE_IN_USE, app_name=label, app_id=app_id,
                    active_count=len(active), reason=("部分记录读取失败" if errors else ""))
        return base
    if errors and entries == errors:
        base.update(state=STATE_UNKNOWN, reason="摄像头使用记录读取失败")
        return base
    if errors:
        # 有记录无法读取时不能断言「未使用」
        base.update(state=STATE_UNKNOWN, reason="部分摄像头使用记录读取失败，无法确认是否未使用")
        return base
    # 不再根据相机应用进程是否运行来推断摄像头正在使用（进程存在不等于打开摄像头，会误报）；
    # 只信 Windows 隐私使用记录，读取失败时返回“未知”而不是“未使用”。
    base.update(state=STATE_UNUSED, reason="", active_count=0)
    return base


def _kernel32():
    return ctypes.windll.kernel32


def _advapi32():
    return ctypes.windll.advapi32


def _watch_registry(dirty_cb, stop_event: threading.Event) -> bool:
    """阻塞监听 webcam 注册表键变化；返回 False 表示不支持通知（调用方退回定时轮询）。"""
    if os.name != "nt" or winreg is None:
        return False
    try:
        key = winreg.OpenKey(winreg.HKEY_CURRENT_USER, CONSENT_SUBKEY, 0,
                             winreg.KEY_NOTIFY | winreg.KEY_READ)
    except OSError:
        return False
    try:
        k32 = _kernel32()
        adv = _advapi32()
        k32.CreateEventW.restype = ctypes.c_void_p
        k32.CreateEventW.argtypes = [ctypes.c_void_p, ctypes.c_bool, ctypes.c_bool, ctypes.c_wchar_p]
        k32.CloseHandle.argtypes = [ctypes.c_void_p]
        k32.WaitForMultipleObjects.restype = ctypes.c_uint
        k32.WaitForMultipleObjects.argtypes = [ctypes.c_uint, ctypes.POINTER(ctypes.c_void_p),
                                               ctypes.c_bool, ctypes.c_uint]
        adv.RegNotifyChangeKeyValue.restype = ctypes.c_long
        adv.RegNotifyChangeKeyValue.argtypes = [ctypes.c_void_p, ctypes.c_bool, ctypes.c_uint,
                                                ctypes.c_void_p, ctypes.c_bool]
        stop_handle = k32.CreateEventW(None, True, False, None)
        if not stop_handle:
            return False
        # 轮询 stop_event 每 200ms 唤醒，避免依赖跨线程 SetEvent 句柄管理
        try:
            while not stop_event.is_set():
                ev = k32.CreateEventW(None, False, False, None)
                if not ev:
                    return False
                try:
                    # REG_NOTIFY_CHANGE_NAME(1) | REG_NOTIFY_CHANGE_LAST_SET(4)，监听子树
                    rc = adv.RegNotifyChangeKeyValue(int(key.handle), True, 1 | 4, ev, True)
                    if rc != 0:
                        return False
                    arr = (ctypes.c_void_p * 2)(ev, stop_handle)
                    # 200ms 粒度：stop_event 只在这里被观察，等待太久会让 stop() 白等近 1 秒
                    r = k32.WaitForMultipleObjects(2, arr, False, 200)
                    if r == 0:                 # 有变更
                        dirty_cb("registry")
                    elif r == 0xFFFFFFFF:
                        return False
                    # r == 1 为 stop_handle，循环会因 stop_event 退出
                finally:
                    k32.CloseHandle(ev)
        finally:
            k32.CloseHandle(stop_handle)
    finally:
        try:
            key.Close()
        except OSError:
            pass
    return True


class CameraMonitorService(QtCore.QObject):
    """摄像头使用状态监控。changed(dict) 仅在对外状态发生变化时发出。"""

    changed = QtCore.Signal(dict)
    _dirty = QtCore.Signal(str)
    _mode = QtCore.Signal(str)          # 工作线程只发信号，快照统一在主线程改

    def __init__(self, parent=None):
        super().__init__(parent)
        self._snapshot = {
            "state": STATE_UNKNOWN, "supported": False, "app_name": "", "app_id": "",
            "active_count": 0, "reason": "尚未完成首次检测", "last_check": 0.0,
            "last_change": 0.0, "backend": BACKEND, "watch_mode": "未启动",
            "detect_enabled": True,
        }
        self._running = False
        self._thread: threading.Thread | None = None
        self._stop_ev = threading.Event()
        self._confirm_t = QtCore.QTimer(self)
        self._confirm_t.setSingleShot(True)
        self._confirm_t.timeout.connect(self._confirm_stop)
        self._poll_t = QtCore.QTimer(self)
        self._poll_t.timeout.connect(lambda: self._read_and_apply("poll"))
        self._safety_t = QtCore.QTimer(self)
        self._safety_t.timeout.connect(lambda: self._read_and_apply("safety"))
        self._dirty.connect(self._on_dirty, QtCore.Qt.ConnectionType.QueuedConnection)
        self._mode.connect(self._on_mode, QtCore.Qt.ConnectionType.QueuedConnection)
        self._pending_stop = False
        self._read_busy = False
        self._gen = 0
        self._pending_read: tuple[str, bool, bool] | None = None
        self._watch_started = False

    # ---------- 生命周期 ----------
    def start(self):
        if self._running:
            return
        self._running = True
        self._gen += 1
        self._read_busy = False
        self._pending_read = None
        self._watch_started = False
        self._read_and_apply("initial", force_emit=True)
        # 暂不支持的平台低频复查；首次读到支持后会在 _apply_raw 里自动开启通知+轮询
        self._safety_t.start(60_000)

    def _start_watch(self):
        if self._watch_started:
            return
        self._watch_started = True
        self._stop_ev = threading.Event()
        ev = self._stop_ev

        def run():
            ok = False
            try:
                ok = _watch_registry(lambda src: self._dirty.emit(src), ev)
            except Exception:  # noqa: BLE001
                ok = False
            if not ev.is_set():
                if ok:
                    self._mode.emit("注册表变更通知")
                else:
                    # 通知不可用：退回 1.5s 轻量轮询
                    self._mode.emit("轮询（1.5 秒）")
                    self._dirty.emit("fallback")

        self._snapshot["watch_mode"] = "注册表变更通知"
        self._thread = threading.Thread(target=run, name="CameraMonitorWatch", daemon=True)
        self._thread.start()

    def stop(self):
        if not self._running:
            return
        self._running = False
        self._gen += 1
        self._read_busy = False
        self._pending_read = None
        self._watch_started = False
        self._confirm_t.stop()
        self._safety_t.stop()
        self._poll_t.stop()
        self._stop_ev.set()
        th = self._thread
        self._thread = None
        if th is not None and th.is_alive():
            th.join(timeout=1.2)

    def _on_mode(self, text: str):
        """主线程：记录监听方式（工作线程不能直接改快照）。"""
        if not self._running:
            return
        if self._snapshot.get("watch_mode") != text:
            self._snapshot["watch_mode"] = text

    def _on_dirty(self, src):
        if not self._running:
            return
        if src == "fallback":
            # 注册表变更通知不可用：用轻量定时轮询兜底
            if not self._poll_t.isActive():
                self._poll_t.start(1500)
            self._snapshot["watch_mode"] = "轮询（1.5 秒）"
            self._read_and_apply("fallback")
            return
        self._read_and_apply(src)

    # ---------- 检测 ----------
    def _read_and_apply(self, source: str = "poll", force_emit: bool = False, confirming: bool = False):
        """异步读取摄像头使用记录（在工作线程读注册表），结果回主线程校验代次后再应用。"""
        if not self._running:
            return
        if self._read_busy:
            # 已有读取在执行：记住最新一次请求，结束后补读一次（合并重入，不堆积任务）
            self._pending_read = (source, force_emit, confirming)
            return
        self._read_busy = True
        gen = self._gen
        from ..core.bg import run_bg
        run_bg(read_consent_store,
               on_done=lambda raw: self._finish_read(gen, source, force_emit, confirming, raw, None),
               on_error=lambda e: self._finish_read(gen, source, force_emit, confirming, None, e),
               kind="io")

    def _finish_read(self, gen, source, force_emit, confirming, raw, err):
        if not self._running or gen != self._gen:
            return
        self._read_busy = False
        if raw is None:
            raw = {
                "state": STATE_UNKNOWN, "supported": self._snapshot.get("supported", False),
                "app_name": "", "app_id": "", "active_count": 0,
                "reason": f"检测异常：{err}", "last_check": time.time(), "backend": BACKEND,
            }
        self._apply_raw(raw, source, force_emit, confirming)
        pending, self._pending_read = self._pending_read, None
        if pending is not None and self._running:
            self._read_and_apply(*pending)

    def _apply_raw(self, raw: dict, source: str = "poll", force_emit: bool = False, confirming: bool = False):
        if not self._running:
            return
        if raw.get("supported") and not self._watch_started:
            self._start_watch()
            self._safety_t.start(_SAFETY_POLL_MS)
            # 定时刷新：注册表通知之外的低频兜底（每次读取都在后台线程执行）
            self._poll_t.start(800)
        new_state = raw.get("state")
        old = self._snapshot
        old_state = old.get("state")

        # 从「使用中」变为「未使用」：延迟确认，避免切换应用瞬间闪烁
        if new_state == STATE_UNUSED and old_state == STATE_IN_USE and not force_emit and not confirming:
            old["last_check"] = raw.get("last_check", time.time())
            if not self._pending_stop:
                self._pending_stop = True
                self._confirm_t.start(_STOP_CONFIRM_MS)
            return

        if new_state != STATE_UNUSED:
            self._pending_stop = False
            self._confirm_t.stop()

        key_new = (new_state, raw.get("app_name", ""), raw.get("app_id", ""),
                   int(raw.get("active_count") or 0), raw.get("reason", ""),
                   bool(raw.get("supported")))
        key_old = (old_state, old.get("app_name", ""), old.get("app_id", ""),
                   int(old.get("active_count") or 0), old.get("reason", ""),
                   bool(old.get("supported")))
        changed = key_new != key_old
        merged = dict(old)
        merged.update(raw)
        merged.setdefault("backend", BACKEND)
        merged["last_check"] = raw.get("last_check", time.time())
        merged["detect_enabled"] = True
        if changed:
            merged["last_change"] = time.time()
        self._snapshot = merged
        if changed or force_emit:
            self.changed.emit(dict(merged))

    def _confirm_stop(self):
        self._pending_stop = False
        if not self._running:
            return
        self._read_and_apply("confirm", confirming=True)

    def refresh_now(self):
        self._read_and_apply("manual")

    def reapply(self):
        """设置变化后重新推送一次快照，让 UI 按最新开关刷新展示。"""
        self.changed.emit(dict(self._snapshot))

    def snapshot(self) -> dict:
        return dict(self._snapshot)

    def diagnostics(self) -> dict:
        s = self._snapshot
        return {
            "state": s.get("state"), "supported": s.get("supported"),
            "backend": s.get("backend", BACKEND), "watch_mode": s.get("watch_mode", ""),
            "reason": s.get("reason", ""), "last_check": s.get("last_check", 0),
            "last_change": s.get("last_change", 0), "active_count": s.get("active_count", 0),
            "running": self._running,
        }


def ui_app_name(d: dict) -> str:
    """不显示占用摄像头的应用名（该选项已移除并固定关闭）。"""
    return ""


def state_text(d: dict, with_app: bool = True) -> str:
    """给设置中心 / 主页用的状态文本；无法确认时明确显示未知/不可用。"""
    d = d or {}
    st = d.get("state")
    if st == STATE_IN_USE:
        cnt = int(d.get("active_count") or 0)
        app = ui_app_name(d) if with_app else ""
        if app:
            return f"正在使用：{app}" + (f" 等 {cnt} 个应用" if cnt > 1 else "")
        return "有应用正在使用摄像头"
    if st == STATE_UNUSED:
        return "未使用"
    if st == STATE_UNAVAILABLE:
        reason = str(d.get("reason") or "系统未提供可用的检测接口")
        return f"检测不可用：{reason}"
    return "状态未知" + (f"：{d.get('reason')}" if d.get("reason") else "")