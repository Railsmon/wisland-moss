# -*- coding: utf-8 -*-
"""独立 Dock 栏（Nexus / macOS 风格）。

特性：
- 默认不置顶（不会始终遮挡应用窗口），可选「普通层级 / 贴近桌面底层 / 始终置顶」及自动隐藏；
- 丰富自定义外观：多种背景样式（毛玻璃 / 纯色 / 极简胶囊 / Nexus 3D 底托 / 无背景），
  透明度 0%~100% 可调至全透明，可调圆角、描边、图标大小/间距、放大倍数、倒影与标签；
- 双向拖拽交互：支持从桌面/资源管理器拖入软件到指定位置，也支持把 Dock 图标拖出以移除或组内拖动排序。
"""
from __future__ import annotations

import ctypes
import math
import os
import subprocess
import time
from ctypes import wintypes

from PySide6 import QtCore, QtGui, QtWidgets

from ..core.bg import run_bg
from ..core.config import cfg, expand
from .anim import Spring, clamp
from .pages.launch import file_icon, make_launch_entry
from .pages.system import styled_menu
from .theme import G, W, icon_font, theme, ui_font


Qt = QtCore.Qt
_VK_LWIN = 0x5B
_u32 = ctypes.windll.user32
_HWND_BOTTOM = 1
_HWND_TOPMOST = -1
_HWND_NOTOPMOST = -2
_SWP_NOSIZE = 0x0001
_SWP_NOMOVE = 0x0002
_SWP_NOACTIVATE = 0x0010


def _open_start_menu():
    _u32.keybd_event(_VK_LWIN, 0, 0, 0)
    _u32.keybd_event(_VK_LWIN, 0, 2, 0)


def _open_recycle():
    os.startfile("shell:RecycleBinFolder")  # noqa: S606


class _SHQUERYRBINFO(ctypes.Structure):
    _fields_ = [("cbSize", wintypes.DWORD),
                ("i64Size", ctypes.c_longlong),
                ("i64NumItems", ctypes.c_longlong)]


_com_ready = False


def _ensure_com():
    """首次调用 Shell 回收站 API 前按文档要求初始化 COM（STA）。"""
    global _com_ready
    if _com_ready:
        return
    try:
        ctypes.windll.ole32.CoInitializeEx(None, 0x2)  # COINIT_APARTMENTTHREADED
    except Exception:  # noqa: BLE001
        pass
    _com_ready = True


def _recycle_info() -> tuple[int, int]:
    """查询当前用户回收站：(占用字节数, 项目数)。失败返回 (0, 0)。"""
    try:
        _ensure_com()
        shell32 = ctypes.windll.shell32
        shell32.SHQueryRecycleBinW.restype = ctypes.c_long
        shell32.SHQueryRecycleBinW.argtypes = [wintypes.LPCWSTR, ctypes.c_void_p]
        info = _SHQUERYRBINFO()
        info.cbSize = ctypes.sizeof(info)
        if shell32.SHQueryRecycleBinW(None, ctypes.byref(info)) != 0:
            return 0, 0
        return max(0, int(info.i64Size)), max(0, int(info.i64NumItems))
    except Exception:  # noqa: BLE001
        return 0, 0


def _empty_recycle_bin_now() -> bool:
    """调用系统 API 清空回收站（不再弹系统确认/进度框，也不播删除音效）。成功返回 True。"""
    try:
        _ensure_com()
        shell32 = ctypes.windll.shell32
        shell32.SHEmptyRecycleBinW.restype = ctypes.c_long
        shell32.SHEmptyRecycleBinW.argtypes = [wintypes.HWND, wintypes.LPCWSTR, wintypes.DWORD]
        flags = 0x1 | 0x2 | 0x4  # SHERB_NOCONFIRMATION | SHERB_NOPROGRESSUI | SHERB_NOSOUND
        rc = shell32.SHEmptyRecycleBinW(None, None, flags)
        return int(rc) >= 0  # S_OK / S_FALSE（本来就是空的）；负数才是 HRESULT 错误
    except Exception:  # noqa: BLE001
        return False


def _fmt_bytes(n: int) -> str:
    v = float(max(0, n))
    for unit in ("B", "KB", "MB", "GB"):
        if v < 1024 or unit == "GB":
            return f"{v:.0f} {unit}" if unit == "B" else f"{v:.1f} {unit}"
        v /= 1024
    return f"{n} B"


def _open_explorer():
    os.startfile("C:\\Windows\\explorer.exe")  # noqa: S606


def _open_control():
    try:
        subprocess.Popen(["control.exe"])
    except Exception:  # noqa: BLE001
        os.startfile("shell:ControlPanelFolder")  # noqa: S606


def _launch_as_admin(path: str) -> bool:
    """以管理员身份启动目标（弹 UAC）。返回是否成功发起。"""
    if not path:
        return False
    try:
        import ctypes
        folder = os.path.dirname(path) or None
        r = ctypes.windll.shell32.ShellExecuteW(None, "runas", path, None, folder, 1)
        return int(r) > 32
    except Exception:  # noqa: BLE001
        return False


def _draw_win_logo(p: QtGui.QPainter, r: QtCore.QRectF):
    """绘制定制 Win11 蓝色四格徽标。"""
    m = r.width() * 0.14
    ir = r.adjusted(m, m, -m, -m)
    gap = max(1.6, ir.width() * 0.065)
    cw = (ir.width() - gap) / 2
    ch = (ir.height() - gap) / 2
    rad = max(1.5, cw * 0.14)
    p.setPen(Qt.PenStyle.NoPen)
    colors = ("#4cc2ff", "#38bdf8", "#0284c7", "#0369a1")
    idx = 0
    for row in range(2):
        for col in range(2):
            cr = QtCore.QRectF(ir.x() + col * (cw + gap), ir.y() + row * (ch + gap), cw, ch)
            p.setBrush(QtGui.QColor(colors[idx]))
            p.drawRoundedRect(cr, rad, rad)
            idx += 1


class _DockIcon:
    __slots__ = ("name", "action", "src_pm", "glyph", "color", "kind",
                 "path", "exe", "launcher_idx", "sys_key", "normal", "reflect", "bounce_t",
                 "slide")

    def __init__(self, name, action, src_pm=None, glyph="", color=None, kind="app",
                 path="", exe="", launcher_idx=-1, sys_key=""):
        self.name = name
        self.action = action
        self.src_pm = src_pm
        self.glyph = glyph
        self.color = color
        self.kind = kind
        self.path = path
        self.exe = (exe or "").lower()
        self.launcher_idx = launcher_idx
        self.sys_key = sys_key
        self.normal: QtGui.QPixmap | None = None
        self.reflect: QtGui.QPixmap | None = None
        self.bounce_t = 0.0
        # 换位过渡：记住"上一帧中心 - 新中心"的差值，回落到 0，图标就平滑滑到新位置
        self.slide = Spring(0.0, 320, 0.82, 0.05)


class _DragGhost(QtWidgets.QWidget):
    """从 Dock 栏拖出图标时的跟随虚影（跨出 Dock 边界时显示「松手移除」提示）。"""

    def __init__(self, pm: QtGui.QPixmap | None, name: str):
        super().__init__(
            None,
            Qt.WindowType.FramelessWindowHint
            | Qt.WindowType.Tool
            | Qt.WindowType.WindowStaysOnTopHint
            | Qt.WindowType.NoDropShadowWindowHint,
        )
        self.setAttribute(Qt.WidgetAttribute.WA_TranslucentBackground)
        self.setAttribute(Qt.WidgetAttribute.WA_TransparentForMouseEvents)
        self.setAttribute(Qt.WidgetAttribute.WA_ShowWithoutActivating)
        self.pm = pm
        self.name = name
        self.remove_mode = False
        self.setFixedSize(128, 96)

    def set_remove_mode(self, on: bool):
        if on != self.remove_mode:
            self.remove_mode = on
            self.update()

    def move_center(self, gpos: QtCore.QPoint):
        self.move(gpos.x() - self.width() // 2, gpos.y() - 32)

    def paintEvent(self, e):
        p = QtGui.QPainter(self)
        p.setRenderHint(QtGui.QPainter.RenderHint.Antialiasing)
        p.setRenderHint(QtGui.QPainter.RenderHint.SmoothPixmapTransform)
        cx = self.width() / 2
        icon_r = QtCore.QRectF(cx - 24, 6, 48, 48)
        p.setOpacity(0.72 if self.remove_mode else 0.9)
        if self.pm is not None and not self.pm.isNull():
            p.drawPixmap(icon_r.toRect(), self.pm)
        p.setOpacity(1.0)
        if self.remove_mode:
            # 右上角红色删除圆徽章 + 底部「松手移除」胶囊
            badge = QtCore.QRectF(icon_r.right() - 14, icon_r.top() - 2, 18, 18)
            p.setPen(QtCore.Qt.PenStyle.NoPen)
            p.setBrush(theme.sem("danger"))
            p.drawEllipse(badge)
            p.setFont(icon_font(9))
            p.setPen(QtGui.QColor("#ffffff"))
            p.drawText(badge, Qt.AlignmentFlag.AlignCenter, G.CLOSE)

            pill = QtCore.QRectF(cx - 46, 60, 92, 22)
            p.setBrush(QtGui.QColor(220, 38, 38, 225))
            p.drawRoundedRect(pill, 11, 11)
            p.setFont(ui_font(11, W.DemiBold))
            p.drawText(pill, Qt.AlignmentFlag.AlignCenter, "松手从 Dock 移除")


class DockBar(QtWidgets.QWidget):
    enabled_changed = QtCore.Signal(bool)
    items_changed = QtCore.Signal()
    settings_requested = QtCore.Signal()

    PAD = 12
    REFLECT = 0.34
    LABEL_H = 30

    def __init__(self, ctx):
        super().__init__(
            None,
            Qt.WindowType.FramelessWindowHint
            | Qt.WindowType.Tool
            | Qt.WindowType.NoDropShadowWindowHint,
        )
        self.setWindowTitle("Dock")
        from .icon import app_icon
        self.setWindowIcon(app_icon())
        self.setAttribute(Qt.WidgetAttribute.WA_TranslucentBackground)
        self.setAttribute(Qt.WidgetAttribute.WA_ShowWithoutActivating)
        self.setMouseTracking(True)
        self.setAcceptDrops(True)
        self.ctx = ctx
        self.icons: list[_DockIcon] = []
        self._hover_idx = -1
        self._inside_band = False
        self._mouse_axis = -1.0
        self._smooth_axis = -1.0
        self._mag = 0.0
        self._mag_target = 0.0
        self._base_centers: list[float] = []
        self._cur_centers: list[float] = []
        self._cur_scales: list[float] = []
        self._cur_rects: list[QtCore.QRectF] = []
        self._shelf_rect = QtCore.QRectF()
        self._running_exes: set[str] = set()

        # 拖入 / 拖出交互状态
        self._drop_active = False
        self._drop_insert_slot = -1
        self._drop_feedback = ""
        self._drop_feedback_t = 0.0
        self._press_idx = -1
        self._press_pos = QtCore.QPointF()
        self._dragging = False
        self._dragging_out = False
        self._drag_ghost: _DragGhost | None = None

        # 自动隐藏状态
        self._hidden_by_auto = False
        self._auto_leave_at = 0.0
        self._island_expanded = False

        self._t = QtCore.QTimer(self, interval=8, timeout=self._tick)
        self._t.setTimerType(Qt.TimerType.PreciseTimer)
        self._last_t = time.perf_counter()
        # 波浪跟随用弹簧（按真实时间步进，帧率变化时手感不变）：
        #   _axis_sp 跟随鼠标轴向位置，_mag_sp 控制放大强度进出
        self._axis_sp = Spring(0.0, 900.0, 1.0, 0.15)
        self._mag_sp = Spring(0.0, 800.0, 1.0, 0.008)
        self._run_timer = QtCore.QTimer(self, interval=2500, timeout=self._poll_running)
        self._auto_timer = QtCore.QTimer(self, interval=90, timeout=self._poll_auto_hide)
        theme.changed.connect(self.update)
        self.rebuild()
        self.apply_window_mode()

    # ---------------------------------------------------------------- 配置读取（兼容 0 值）
    def _enabled(self) -> bool:
        return bool(cfg.get("dock.enabled", False))

    def _edge(self) -> str:
        e = cfg.get("dock.edge") or "bottom"
        return e if e in ("bottom", "left", "right") else "bottom"

    def _is_vertical(self) -> bool:
        return self._edge() in ("left", "right")

    def _z_mode(self) -> str:
        m = cfg.get("dock.z_mode")
        if m in ("normal", "bottom", "top"):
            return m
        return "top" if cfg.get("dock.always_on_top", False) else "normal"

    def _auto_hide(self) -> bool:
        return bool(cfg.get("dock.auto_hide", False))

    def _bg_style(self) -> str:
        s = cfg.get("dock.bg_style") or "glass"
        return s if s in ("glass", "solid", "pill", "shelf", "none") else "glass"

    def _bg_opacity(self) -> float:
        raw = cfg.get("dock.bg_opacity")
        val = 72.0 if raw is None else float(raw)
        return max(0.0, min(1.0, val / 100.0))

    def _corner_radius(self) -> float:
        raw = cfg.get("dock.corner_radius")
        return max(0.0, min(28.0, 16.0 if raw is None else float(raw)))

    def _show_border(self) -> bool:
        return bool(cfg.get("dock.show_border", True))

    def _icon_size(self) -> int:
        raw = cfg.get("dock.icon_size")
        return max(28, min(72, int(46 if raw is None else raw)))

    def _icon_gap(self) -> int:
        raw = cfg.get("dock.icon_gap")
        return max(4, min(28, int(14 if raw is None else raw)))

    def _max_scale(self) -> float:
        raw = cfg.get("dock.zoom_scale")
        return max(1.0, min(2.4, float(2.0 if raw is None else raw)))

    def _edge_margin(self) -> int:
        raw = cfg.get("dock.edge_margin")
        return max(0, min(48, int(6 if raw is None else raw)))

    def _show_reflection(self) -> bool:
        # 侧边 dock 不做倒影：竖排时那点镜像只会变成图标旁边一道重影，反而更脏
        if self._is_vertical():
            return False
        return bool(cfg.get("dock.show_reflection", True))

    def _show_label(self) -> bool:
        return bool(cfg.get("dock.hover_label", True))

    def _show_running_dot(self) -> bool:
        return bool(cfg.get("dock.show_running_dot", True))

    # ---------------------------------------------------------------- 窗口层级与自动隐藏
    def apply_window_mode(self):
        """应用置顶/普通/桌面底层层级，默认不强行置于窗口最前。"""
        zm = self._z_mode()
        want_top = (zm == "top") or (self._auto_hide() and not self._hidden_by_auto)
        cur_top = bool(self.windowFlags() & Qt.WindowType.WindowStaysOnTopHint)
        if want_top != cur_top:
            vis = self.isVisible()
            self.setWindowFlag(Qt.WindowType.WindowStaysOnTopHint, want_top)
            if vis:
                self.show()
        try:
            hwnd = int(self.winId())
            z_insert = _HWND_TOPMOST if want_top else (_HWND_BOTTOM if zm == "bottom" else _HWND_NOTOPMOST)
            _u32.SetWindowPos(
                wintypes.HWND(hwnd),
                wintypes.HWND(z_insert),
                0, 0, 0, 0,
                _SWP_NOMOVE | _SWP_NOSIZE | _SWP_NOACTIVATE,
            )
        except Exception:  # noqa: BLE001
            pass
        if self._enabled() and self._auto_hide():
            if not self._auto_timer.isActive():
                self._auto_timer.start()
        else:
            self._auto_timer.stop()
            if self._hidden_by_auto:
                self._hidden_by_auto = False
                if self._enabled():
                    self.show()

    def _sync_bottom_z(self):
        if self._z_mode() == "bottom" and not (self._auto_hide() and not self._hidden_by_auto):
            try:
                _u32.SetWindowPos(
                    wintypes.HWND(int(self.winId())),
                    wintypes.HWND(_HWND_BOTTOM),
                    0, 0, 0, 0,
                    _SWP_NOMOVE | _SWP_NOSIZE | _SWP_NOACTIVATE,
                )
            except Exception:  # noqa: BLE001
                pass

    def set_island_expanded(self, on: bool):
        """灵动岛展开期间暂停 Dock 自动隐藏，避免两个窗口抢鼠标/焦点；不改变 Dock 显示层级。"""
        self._island_expanded = bool(on)
        self._auto_leave_at = 0.0
        if not on and self._enabled() and self._auto_hide() and self._auto_timer.isActive():
            self._poll_auto_hide()

    def diagnose(self) -> dict:
        return {
            "state": "dragging" if self._dragging else ("drop_target" if self._drop_active else
                     ("hidden_auto" if self._hidden_by_auto else ("visible" if self.isVisible() else "hidden"))),
            "enabled": self._enabled(),
            "visible": bool(self.isVisible()),
            "auto_hide": self._auto_hide(),
            "hidden_by_auto": self._hidden_by_auto,
            "z_mode": self._z_mode(),
            "icons": len(self.icons),
            "island_expanded": self._island_expanded,
            "timers": {"run": self._run_timer.isActive(), "auto": self._auto_timer.isActive(),
                       "anim": self._t.isActive()},
        }

    def _poll_auto_hide(self):
        if not self._enabled() or not self._auto_hide() or self._drop_active or self._dragging or self._island_expanded:
            return
        scr = QtGui.QGuiApplication.primaryScreen()
        if not scr:
            return
        g = scr.availableGeometry()
        full = scr.geometry()
        cur = QtGui.QCursor.pos()
        edge = self._edge()
        # 判断光标是否停靠在唤醒边缘，或者已在本窗口内
        in_win = self.isVisible() and self._hit_band().translated(QtCore.QPointF(self.pos())).contains(QtCore.QPointF(cur))
        near_edge = False
        if edge == "bottom":
            near_edge = (cur.y() >= full.bottom() - 4) and (self.x() <= cur.x() <= self.x() + self.width())
        elif edge == "left":
            near_edge = (cur.x() <= full.left() + 4) and (self.y() <= cur.y() <= self.y() + self.height())
        else:
            near_edge = (cur.x() >= full.right() - 4) and (self.y() <= cur.y() <= self.y() + self.height())
        _ = g
        now = QtCore.QTime.currentTime().msecsSinceStartOfDay() / 1000.0
        if in_win or near_edge:
            self._auto_leave_at = 0.0
            if self._hidden_by_auto:
                self._hidden_by_auto = False
                self.show()
                self.apply_window_mode()
        else:
            if self._auto_leave_at == 0.0:
                self._auto_leave_at = now
            elif now - self._auto_leave_at > 0.55 and not self._hidden_by_auto:
                self._hidden_by_auto = True
                self.hide()

    def set_enabled(self, on: bool):
        on = bool(on)
        cfg.set("dock.enabled", on)
        self._hidden_by_auto = False
        self.setVisible(on)
        if on:
            self._poll_running()
            self._run_timer.start()
            self._position()
            self.apply_window_mode()
        else:
            self._run_timer.stop()
            self._auto_timer.stop()
        self.enabled_changed.emit(on)

    # ---------------------------------------------------------------- 构建
    def _system_icons(self) -> list[_DockIcon]:
        items = cfg.get("dock.items") or {}
        out: list[_DockIcon] = []
        if items.get("start", True):
            out.append(_DockIcon("开始菜单", _open_start_menu, kind="win_logo", sys_key="start"))
        if items.get("recycle", True):
            out.append(_DockIcon(
                "回收站", _open_recycle,
                src_pm=file_icon("::{645FF040-5081-101B-9F08-00AA002F954E}", size=128),
                glyph=G.TRASH, color="#93a5bd", sys_key="recycle",
            ))
        if items.get("explorer", True):
            out.append(_DockIcon(
                "资源管理器", _open_explorer,
                src_pm=file_icon("C:\\Windows\\explorer.exe", size=128),
                glyph=G.FOLDER, exe="explorer.exe", sys_key="explorer",
            ))
        if items.get("control", True):
            out.append(_DockIcon(
                "控制面板", _open_control,
                src_pm=file_icon("C:\\Windows\\System32\\control.exe", size=128),
                glyph=G.SLIDERS, sys_key="control",
            ))
        return out

    def _launch_action(self, path: str, exe, args, is_folder: bool):
        def act():
            if is_folder:
                if os.path.isdir(path):
                    os.startfile(path)  # noqa: S606
                return
            a = list(args) if isinstance(args, (list, tuple)) else (str(args).split() if args else [])
            windows = self.ctx.windows
            # 打开/唤醒窗口（尤其 QQ/TIM/微信收在托盘时的热键 + 托盘点击）会等待窗口出现，
            # 最长可达数秒，必须放到后台线程，否则会堵住 Dock 的鼠标事件循环，被系统判定「未响应」。
            if windows.prefers_login_window(exe or path):
                run_bg(windows.open_login, path, exe)
            else:
                run_bg(windows.open_or_focus, path, exe, a)
        return act

    @staticmethod
    def _icon_key(di) -> str:
        return (di.sys_key or "") + "|" + (di.path or di.exe or di.name or "")

    def _axis_center(self, r: QtCore.QRectF) -> float:
        return r.center().y() if self._is_vertical() else r.center().x()

    def _sync_slide(self, old_axis: dict[str, float]):
        """交换顺序后，让每个图标从旧位置滑到新位置，而不是瞬间跳过去。"""
        if not old_axis or not self._cur_rects:
            return
        moving = False
        for i, di in enumerate(self.icons):
            if i >= len(self._cur_rects):
                break
            if self._dragging and i == self._press_idx:
                continue                    # 正在拖的那个跟手走，不吃过渡
            key = self._icon_key(di)
            if key not in old_axis:
                continue
            d = old_axis[key] - self._axis_center(self._cur_rects[i])
            if abs(d) > 0.5:
                di.slide.snap(d)
                di.slide.to(0.0, 320, 0.82)
                moving = True
        if moving and not self._t.isActive():
            self._last_t = time.perf_counter()
            self._t.start()

    def rebuild(self):
        old_axis: dict[str, float] = {}
        try:
            for di, r in zip(self.icons, self._cur_rects or []):
                old_axis[self._icon_key(di)] = self._axis_center(r)
        except Exception:      # noqa: BLE001
            old_axis = {}
        self.icons = self._system_icons()
        if cfg.get("dock.show_apps", True):
            for i, it in enumerate(cfg.get("launcher") or []):
                path = expand(str(it.get("path") or ""))
                if not path or not os.path.exists(path):
                    continue
                name = it.get("name") or os.path.basename(path)
                is_folder = it.get("kind") == "folder" or os.path.isdir(path)
                pm = file_icon(expand(str(it.get("icon") or "")) or path, size=128)
                exe = it.get("exe") or (os.path.basename(path) if path.lower().endswith(".exe") else "")
                self.icons.append(_DockIcon(
                    name,
                    self._launch_action(path, exe, it.get("args") or [], is_folder),
                    src_pm=pm,
                    glyph=G.FOLDER if is_folder else G.APPS,
                    path=path,
                    exe=exe,
                    launcher_idx=i,
                ))
        self._render_icons()
        self._reflow()
        self._sync_slide(old_axis)
        self._position()
        on = self._enabled()
        self.setVisible(on and not self._hidden_by_auto)
        if on:
            self._poll_running()
            if not self._run_timer.isActive():
                self._run_timer.start()
            self.apply_window_mode()
        else:
            self._run_timer.stop()
            self._auto_timer.stop()
        self.update()

    def _poll_running(self):
        if not self._enabled() or not self._show_running_dot():
            if self._running_exes:
                self._running_exes = set()
                self.update()
            return
        try:
            wins = self.ctx.windows.list_windows()
            self._running_exes = {(w.get("exe") or "").lower() for w in wins if w.get("exe")}
            self.update()
        except Exception:  # noqa: BLE001
            pass

    def _render_icons(self):
        base = self._icon_size()
        render_sz = max(96, round(base * max(1.5, self._max_scale()) * 1.35))
        for di in self.icons:
            pm = QtGui.QPixmap(render_sz, render_sz)
            pm.fill(Qt.GlobalColor.transparent)
            p = QtGui.QPainter(pm)
            p.setRenderHint(QtGui.QPainter.RenderHint.Antialiasing)
            p.setRenderHint(QtGui.QPainter.RenderHint.SmoothPixmapTransform)
            r = QtCore.QRectF(2, 2, render_sz - 4, render_sz - 4)
            if di.kind == "win_logo":
                _draw_win_logo(p, r)
            elif di.src_pm is not None and not di.src_pm.isNull():
                p.drawPixmap(r.toRect(), di.src_pm.scaled(
                    render_sz - 4, render_sz - 4,
                    Qt.AspectRatioMode.KeepAspectRatio,
                    Qt.TransformationMode.SmoothTransformation,
                ))
            else:
                p.setFont(icon_font(round(render_sz * 0.6)))
                p.setPen(QtGui.QColor(di.color) if di.color else theme.text())
                p.drawText(r, Qt.AlignmentFlag.AlignCenter, di.glyph or G.APPS)
            p.end()
            di.normal = pm
            di.reflect = self._make_reflection(pm) if self._show_reflection() else None

    def _make_reflection(self, pm: QtGui.QPixmap) -> QtGui.QPixmap:
        """倒影：横向 dock 做上下镜像，竖向 dock 必须做左右镜像。

        原来不论方向都生成「下方倒影」，竖向 dock 里再把它塞进一个瘦高矩形，
        会被横向压成一条细竖条，看起来像每个图标边上多了道诡异的光带。
        """
        w, h = pm.width(), pm.height()
        rh = max(2, round((w if self._is_vertical() else h) * self.REFLECT))
        if self._is_vertical():
            flip = pm.transformed(QtGui.QTransform().scale(-1, 1))     # 左右镜像
            out = QtGui.QPixmap(rh, h)
            out.fill(Qt.GlobalColor.transparent)
            p = QtGui.QPainter(out)
            p.setRenderHint(QtGui.QPainter.RenderHint.Antialiasing)
            # 取镜像图靠图标的那一侧（右侧 rh 宽），贴着图标往外淡出
            p.drawPixmap(QtCore.QRectF(0, 0, rh, h), flip, QtCore.QRectF(w - rh, 0, rh, h))
            p.setCompositionMode(QtGui.QPainter.CompositionMode.CompositionMode_DestinationIn)
            grad = QtGui.QLinearGradient(0, 0, rh, 0)
            grad.setColorAt(0.0, QtGui.QColor(255, 255, 255, 92))
            grad.setColorAt(1.0, QtGui.QColor(255, 255, 255, 0))
            p.fillRect(QtCore.QRectF(0, 0, rh, h), grad)
            p.end()
            return out
        flip = pm.transformed(QtGui.QTransform().scale(1, -1))
        out = QtGui.QPixmap(w, rh)
        out.fill(Qt.GlobalColor.transparent)
        p = QtGui.QPainter(out)
        p.setRenderHint(QtGui.QPainter.RenderHint.Antialiasing)
        p.drawPixmap(QtCore.QRectF(0, 0, w, rh), flip, QtCore.QRectF(0, 0, w, rh))
        p.setCompositionMode(QtGui.QPainter.CompositionMode.CompositionMode_DestinationIn)
        grad = QtGui.QLinearGradient(0, 0, 0, rh)
        grad.setColorAt(0.0, QtGui.QColor(255, 255, 255, 92))
        grad.setColorAt(1.0, QtGui.QColor(255, 255, 255, 0))
        p.fillRect(QtCore.QRectF(0, 0, w, rh), grad)
        p.end()
        return out

    # ---------------------------------------------------------------- 几何（防裁切透明画布 + 波浪推开）
    def _headroom(self) -> int:
        icon = self._icon_size()
        return round(icon * max(0.2, self._max_scale() - 1.0)) + self.LABEL_H + 14

    def _side_pad(self) -> int:
        return max(36, round(self._icon_size() * (0.9 + 0.45 * self._max_scale())))

    def _reflow(self):
        icon = self._icon_size()
        gap = self._icon_gap()
        n = len(self.icons)
        head = self._headroom()
        side = self._side_pad()
        refl = round(icon * self.REFLECT) if self._show_reflection() else 8
        self._base_centers = []
        if n == 0:
            if self._is_vertical():
                w, h = head + self.PAD * 2 + icon + refl, side * 2 + 80
            else:
                w, h = side * 2 + 80, head + self.PAD * 2 + icon + refl
        elif self._is_vertical():
            content_span = n * icon + (n - 1) * gap
            w = head + self.PAD * 2 + icon + refl
            h = side * 2 + self.PAD * 2 + content_span
            y0 = side + self.PAD + icon / 2
            for i in range(n):
                self._base_centers.append(y0 + i * (icon + gap))
        else:
            content_span = n * icon + (n - 1) * gap
            w = side * 2 + self.PAD * 2 + content_span
            h = head + self.PAD * 2 + icon + refl
            x0 = side + self.PAD + icon / 2
            for i in range(n):
                self._base_centers.append(x0 + i * (icon + gap))
        self.setFixedSize(max(60, int(w)), max(60, int(h)))
        self._recompute_wave()

    def _position(self):
        scr = QtGui.QGuiApplication.primaryScreen()
        if not scr:
            return
        g = scr.availableGeometry()
        edge = self._edge()
        raw_off = cfg.get("dock.offset")
        off = max(0.0, min(1.0, 0.5 if raw_off is None else float(raw_off)))
        w, h = self.width(), self.height()
        margin = self._edge_margin()
        if edge == "bottom":
            x = g.x() + (g.width() - w) * off
            y = g.y() + g.height() - h - margin
        elif edge == "left":
            x = g.x() + margin
            y = g.y() + (g.height() - h) * off
        else:
            x = g.x() + g.width() - w - margin
            y = g.y() + (g.height() - h) * off
        self.move(round(x), round(y))

    # ---------------------------------------------------------------- 波浪放大算法
    def _sigma(self) -> float:
        # 波浪宽度：越窄，鼠标下的图标越接近满倍率、两侧衰减越快，放大观感更明显
        return self._icon_size() * 1.12

    def _scale_for(self, base_c: float, axis: float) -> float:
        ms = self._max_scale()
        if axis < 0 or self._mag <= 0.002 or ms <= 1.001:
            return 1.0
        d = base_c - axis
        s = self._sigma()
        wave = math.exp(-(d * d) / (2.0 * s * s))
        return 1.0 + (ms - 1.0) * self._mag * wave

    def _recompute_wave(self):
        n = len(self.icons)
        icon = self._icon_size()
        gap = self._icon_gap()
        show_refl = self._show_reflection()
        refl = round(icon * self.REFLECT) if show_refl else 8
        edge = self._edge()
        if n == 0:
            self._cur_centers = []
            self._cur_scales = []
            self._cur_rects = []
            side = self._side_pad()
            if edge == "bottom":
                self._shelf_rect = QtCore.QRectF(side, self.height() - self.PAD - icon - refl, self.width() - side * 2, icon + refl)
            elif edge == "left":
                self._shelf_rect = QtCore.QRectF(self.PAD, side, icon + refl, self.height() - side * 2)
            else:
                self._shelf_rect = QtCore.QRectF(self.width() - self.PAD - icon - refl, side, icon + refl, self.height() - side * 2)
            return

        axis = self._smooth_axis if (self._smooth_axis >= 0 and self._mag > 0.002) else -1.0
        scales = [self._scale_for(c, axis) for c in self._base_centers]

        centers = list(self._base_centers)
        if axis >= 0 and self._mag > 0.002:
            offsets = [0.0] * n
            for i in range(n):
                extra_i = (scales[i] - 1.0) * icon * 0.62
                for j in range(n):
                    if j < i:
                        offsets[j] -= extra_i * (0.6 ** abs(j - i))
                    elif j > i:
                        offsets[j] += extra_i * (0.6 ** abs(j - i))
            shifted = [self._base_centers[i] + offsets[i] for i in range(n)]
            min_gap = gap * 0.85
            for i in range(1, n):
                need = shifted[i - 1] + (scales[i - 1] + scales[i]) * icon * 0.5 + min_gap
                if shifted[i] < need:
                    diff = need - shifted[i]
                    for k in range(i, n):
                        shifted[k] += diff
                    for k in range(n):
                        shifted[k] -= diff * 0.5
            centers = shifted

        rects: list[QtCore.QRectF] = []
        now_t = QtCore.QTime.currentTime().msecsSinceStartOfDay() / 1000.0
        style = self._bg_style()
        shelf_pad = 8.0 if style == "pill" else float(self.PAD)
        if edge == "bottom":
            base_bottom = self.height() - self.PAD - refl
            for i, (cx, sc) in enumerate(zip(centers, scales)):
                sz = icon * sc
                bt = self.icons[i].bounce_t
                jump = 0.0
                if bt > 0:
                    elapsed = max(0.0, now_t - bt)
                    if elapsed < 0.68:
                        jump = abs(math.sin(elapsed / 0.68 * math.pi * 2.0)) * math.exp(-elapsed * 2.4) * (icon * 0.48)
                    else:
                        self.icons[i].bounce_t = 0.0
                lift = (sc - 1.0) * (icon * 0.22) + jump
                rects.append(QtCore.QRectF(cx - sz / 2, base_bottom - sz - lift, sz, sz))
            first_l = rects[0].left() - shelf_pad
            last_r = rects[-1].right() + shelf_pad
            if style == "pill":
                top_y = base_bottom - icon - 8
                sh_h = icon + (refl if show_refl else 0) + 14
            else:
                top_y = base_bottom - icon * 0.38
                sh_h = icon * 0.38 + refl + self.PAD - 2
            self._shelf_rect = QtCore.QRectF(first_l, top_y, last_r - first_l, sh_h)
        elif edge == "left":
            base_left = self.PAD + refl
            for cy, sc in zip(centers, scales):
                sz = icon * sc
                lift = (sc - 1.0) * (icon * 0.08)
                rects.append(QtCore.QRectF(base_left + lift, cy - sz / 2, sz, sz))
            first_t = rects[0].top() - shelf_pad
            last_b = rects[-1].bottom() + shelf_pad
            self._shelf_rect = QtCore.QRectF(
                2, first_t, base_left + icon * (0.95 if style == "pill" else 0.40), last_b - first_t,
            )
        else:
            base_right = self.width() - self.PAD - refl
            for cy, sc in zip(centers, scales):
                sz = icon * sc
                lift = (sc - 1.0) * (icon * 0.08)
                rects.append(QtCore.QRectF(base_right - sz - lift, cy - sz / 2, sz, sz))
            first_t = rects[0].top() - shelf_pad
            last_b = rects[-1].bottom() + shelf_pad
            sh_w = icon * (0.95 if style == "pill" else 0.40) + refl + self.PAD - 2
            self._shelf_rect = QtCore.QRectF(self.width() - sh_w - 2, first_t, sh_w, last_b - first_t)

        # 换位过渡：把滑动偏移叠加到实际绘制矩形上（逻辑中心不动，所以波浪放大不受影响）
        if any(abs(di.slide.x) > 0.01 for di in self.icons):
            vertical = edge != "bottom"
            for i, r in enumerate(rects):
                d = self.icons[i].slide.x
                if abs(d) <= 0.01:
                    continue
                if vertical:
                    rects[i] = QtCore.QRectF(r.x(), r.y() + d, r.width(), r.height())
                else:
                    rects[i] = QtCore.QRectF(r.x() + d, r.y(), r.width(), r.height())

        self._cur_centers = centers
        self._cur_scales = scales
        self._cur_rects = rects

    # ---------------------------------------------------------------- 交互（含拖出删除 & 组内调序）
    def _axis(self, pos: QtCore.QPointF) -> float:
        return pos.y() if self._is_vertical() else pos.x()

    def _hit_band(self) -> QtCore.QRectF:
        if not self._cur_rects:
            return self._shelf_rect
        u = QtCore.QRectF(self._shelf_rect)
        for r in self._cur_rects:
            u = u.united(r)
        return u.adjusted(-12, -10, 12, 10)

    def _hit_icon(self, pos: QtCore.QPointF) -> int:
        """命中图标：按静态基准中心取最近的一个，图标之间的缝隙也算命中。

        之前用当前（已被波浪推开的）图标矩形判定，鼠标划过两个图标之间的缝隙时
        会判成"没悬停"，名称气泡随之消失再重现，看起来就是划过去顿一下。
        """
        n = len(self.icons)
        if n == 0:
            return -1
        axis = self._axis(pos)
        centers = self._base_centers
        if len(centers) != n:
            centers = [
                (r.center().y() if self._is_vertical() else r.center().x())
                for r in self._cur_rects
            ]
            if len(centers) != n:
                return -1
        icon = self._icon_size()
        gap = self._icon_gap()
        lo, hi = min(centers), max(centers)
        # 最外侧再多给半个间距，超出才认为没有悬停
        if axis < lo - icon * 0.5 - gap * 0.5 - 2.0 or axis > hi + icon * 0.5 + gap * 0.5 + 2.0:
            return -1
        if not self._hit_band().contains(pos):
            return -1
        best = min(range(n), key=lambda i: abs(centers[i] - axis))
        cur = self._hover_idx
        if 0 <= cur < n and cur != best:
            # 迟滞：鼠标正好压在两个图标的交界处来回抖时，别让名称气泡来回闪
            if abs(centers[cur] - axis) - abs(centers[best] - axis) < 3.0:
                return cur
        return best

    def mousePressEvent(self, e):
        if e.button() == Qt.MouseButton.LeftButton:
            idx = self._hit_icon(e.position())
            self._press_idx = idx
            self._press_pos = e.position()
            self._dragging = False
            self._dragging_out = False

    def contextMenuEvent(self, e):
        # Dock 右键菜单统一由 mouseReleaseEvent → _show_menu 弹出一次；
        # 这里吃掉事件，避免 Qt 再弹一套旧菜单（之前会出现两个重叠的选项框）。
        e.accept()

    def _edit_launcher_item(self, launcher_idx: int):
        items = list(cfg.get("launcher") or [])
        if not (0 <= launcher_idx < len(items)):
            return
        it = dict(items[launcher_idx])
        dlg = QtWidgets.QDialog(self)
        dlg.setWindowTitle("自定义 Dock 图标")
        dlg.setMinimumWidth(440)
        lay = QtWidgets.QFormLayout(dlg)
        lay.setSpacing(10)

        ed_name = QtWidgets.QLineEdit(str(it.get("name") or ""))
        ed_path = QtWidgets.QLineEdit(str(it.get("path") or ""))
        ed_icon = QtWidgets.QLineEdit(str(it.get("icon") or ""))
        ed_icon.setPlaceholderText("留空则自动使用目标程序/文件夹图标")

        def _row_with_btn(edit: QtWidgets.QLineEdit, *btns):
            w = QtWidgets.QWidget()
            hl = QtWidgets.QHBoxLayout(w)
            hl.setContentsMargins(0, 0, 0, 0)
            hl.setSpacing(6)
            hl.addWidget(edit, 1)
            for b in btns:
                hl.addWidget(b)
            return w

        b_file = QtWidgets.QPushButton("文件...")
        b_dir = QtWidgets.QPushButton("文件夹...")
        b_file.clicked.connect(lambda: (
            p := QtWidgets.QFileDialog.getOpenFileName(dlg, "选择程序或文件", ed_path.text())[0],
            ed_path.setText(p) if p else None,
        ))
        b_dir.clicked.connect(lambda: (
            p := QtWidgets.QFileDialog.getExistingDirectory(dlg, "选择文件夹", ed_path.text()),
            ed_path.setText(p) if p else None,
        ))

        b_ico = QtWidgets.QPushButton("选择图标...")
        b_clr = QtWidgets.QPushButton("默认")
        b_ico.clicked.connect(lambda: (
            p := QtWidgets.QFileDialog.getOpenFileName(
                dlg, "选择图标或图片", ed_icon.text(),
                "图标与图片 (*.ico *.png *.jpg *.jpeg *.webp *.exe);;所有文件 (*.*)",
            )[0],
            ed_icon.setText(p) if p else None,
        ))
        b_clr.clicked.connect(lambda: ed_icon.clear())

        lay.addRow("名称：", ed_name)
        lay.addRow("目标路径：", _row_with_btn(ed_path, b_file, b_dir))
        lay.addRow("图标路径：", _row_with_btn(ed_icon, b_ico, b_clr))

        bb = QtWidgets.QDialogButtonBox(
            QtWidgets.QDialogButtonBox.StandardButton.Ok | QtWidgets.QDialogButtonBox.StandardButton.Cancel
        )
        bb.button(QtWidgets.QDialogButtonBox.StandardButton.Ok).setText("保存")
        bb.button(QtWidgets.QDialogButtonBox.StandardButton.Cancel).setText("取消")
        bb.accepted.connect(dlg.accept)
        bb.rejected.connect(dlg.reject)
        lay.addRow(bb)

        if dlg.exec() == QtWidgets.QDialog.DialogCode.Accepted:
            new_path = ed_path.text().strip()
            if new_path:
                it["path"] = new_path
                it["kind"] = "folder" if os.path.isdir(expand(new_path)) else "app"
                if new_path.lower().endswith(".exe"):
                    it["exe"] = os.path.basename(new_path)
            if ed_name.text().strip():
                it["name"] = ed_name.text().strip()
            new_icon = ed_icon.text().strip()
            if new_icon:
                it["icon"] = new_icon
            else:
                it.pop("icon", None)
            items[launcher_idx] = it
            cfg.set("launcher", items)
            self.rebuild()
            pg = self.ctx.pages.get("launch")
            if pg and pg.inner is not None:
                pg.inner.build_launcher()

    def _finish_drag_ghost(self):
        if self._drag_ghost is not None:
            self._drag_ghost.close()
            self._drag_ghost.deleteLater()
            self._drag_ghost = None

    def _reorder_launcher_step(self, dragged_idx: int, pos: QtCore.QPointF):
        """组内横向/纵向拖动时调整自定义应用顺序。"""
        if not (0 <= dragged_idx < len(self.icons)):
            return
        di = self.icons[dragged_idx]
        if di.launcher_idx < 0:
            return
        ax = self._axis(pos)
        for j, other in enumerate(self.icons):
            if j == dragged_idx or other.launcher_idx < 0:
                continue
            oc = self._base_centers[j]
            if (j > dragged_idx and ax > oc + 4) or (j < dragged_idx and ax < oc - 4):
                items = list(cfg.get("launcher") or [])
                if 0 <= di.launcher_idx < len(items) and 0 <= other.launcher_idx < len(items):
                    items[di.launcher_idx], items[other.launcher_idx] = items[other.launcher_idx], items[di.launcher_idx]
                    cfg.set("launcher", items)
                    self._press_idx = j
                    self.rebuild()
                    pg = self.ctx.pages.get("launch")
                    if pg and pg.inner is not None:
                        pg.inner.build_launcher()
                    break

    def mouseMoveEvent(self, e):
        pos = e.position()
        if (e.buttons() & Qt.MouseButton.LeftButton) and self._press_idx >= 0:
            if not self._dragging and (pos - self._press_pos).manhattanLength() >= 10:
                self._dragging = True
                di = self.icons[self._press_idx]
                self._finish_drag_ghost()
                self._drag_ghost = _DragGhost(di.normal, di.name)
                self._drag_ghost.show()
            if self._dragging and self._drag_ghost is not None:
                self._drag_ghost.move_center(e.globalPosition().toPoint())
                safe_band = self._hit_band().adjusted(-26, -34, 26, 34)
                out = not safe_band.contains(pos)
                self._dragging_out = out
                self._drag_ghost.set_remove_mode(out)
                if not out:
                    self._reorder_launcher_step(self._press_idx, pos)
                self.update()
                return

        in_band = self._hit_band().contains(pos)
        if in_band and not self._inside_band and self._z_mode() != "top":
            try:
                _u32.SetWindowPos(
                    wintypes.HWND(int(self.winId())),
                    wintypes.HWND(0),  # HWND_TOP：仅在鼠标移入可见 Dock 时提到最前，不锁死置顶
                    0, 0, 0, 0,
                    _SWP_NOMOVE | _SWP_NOSIZE | _SWP_NOACTIVATE,
                )
            except Exception:  # noqa: BLE001
                pass
        self._inside_band = in_band
        if in_band:
            self._mouse_axis = self._axis(pos)
            self._mag_target = 1.0
            self._hover_idx = self._hit_icon(pos)
        else:
            self._mag_target = 0.0
            self._hover_idx = -1
        self._wake()

    def _wake(self):
        """启动动画计时器（重新起算时间步，避免第一帧 dt 过大）。"""
        if not self._t.isActive():
            self._last_t = time.perf_counter()
            self._t.start()

    def leaveEvent(self, e):
        if self._dragging:
            return
        # 不要在这里立刻收起：窗口被重新置顶、图标放大重绘时，Windows 会发来"假" leaveEvent
        # （实测此时 widgetAt(光标) 仍然是 DockBar 自己），一收到就收放会让鼠标划过图标时顿一下。
        # 真正离开由 _tick 里的光标位置校验负责，这里只需要保证计时器在跑。
        self._wake()

    def _tick(self):
        now = time.perf_counter()
        dt = min(0.05, max(1 / 480, now - self._last_t))
        self._last_t = now
        # 防止快速划出或弹出新窗口漏掉 leaveEvent 导致 Dock 一直处于悬停放大状态
        if self._mag_target > 0 and not self._dragging:
            if not self.isVisible():
                # Dock 被隐藏（关闭/自动隐藏）时立刻收放，避免计时器空转
                self._mag_target = 0.0
                self._hover_idx = -1
                self._inside_band = False
            else:
                lpos = QtCore.QPointF(self.mapFromGlobal(QtGui.QCursor.pos()))
                if not self._hit_band().adjusted(-8, -8, 8, 8).contains(lpos):
                    self._mag_target = 0.0
                    self._hover_idx = -1
                    self._inside_band = False

        # 轴向跟随：刚进入时直接贴到鼠标位置，之后用弹簧平滑追（带一点惯性，滑动更跟手）
        if self._mouse_axis >= 0:
            if self._smooth_axis < 0:
                self._axis_sp.snap(self._mouse_axis)
                self._smooth_axis = self._mouse_axis
            self._axis_sp.to(self._mouse_axis)
        self._mag_sp.to(self._mag_target)

        self._axis_sp.step(dt)
        self._mag_sp.step(dt)
        for di in self.icons:
            di.slide.step(dt)
        mag = clamp(self._mag_sp.x, 0.0, 1.0)
        if self._mouse_axis >= 0:
            self._smooth_axis = self._axis_sp.x
        self._mag = mag

        changed = (not self._axis_sp.rest) or (not self._mag_sp.rest) \
            or abs(self._mag_target - self._mag) > 0.004 or any(di.bounce_t > 0 for di in self.icons) \
            or any(not di.slide.rest for di in self.icons)

        self._recompute_wave()
        self.update()
        if not changed:
            if self._mag_target == 0.0:
                self._mag = 0.0
                self._mag_sp.snap(0.0)
                self._smooth_axis = -1.0
                self._mouse_axis = -1.0
                self._recompute_wave()
                self.update()
            self._t.stop()

    def _remove_dock_index(self, idx: int):
        if not (0 <= idx < len(self.icons)):
            return
        di = self.icons[idx]
        if di.launcher_idx >= 0:
            items = list(cfg.get("launcher") or [])
            if 0 <= di.launcher_idx < len(items):
                items.pop(di.launcher_idx)
                cfg.set("launcher", items)
                self.rebuild()
                pg = self.ctx.pages.get("launch")
                if pg and pg.inner is not None:
                    pg.inner.build_launcher()
        elif di.sys_key:
            cur = dict(cfg.get("dock.items") or {})
            cur[di.sys_key] = False
            cfg.set("dock.items", cur)
            self.rebuild()
        self.items_changed.emit()

    def mouseReleaseEvent(self, e):
        if self._dragging:
            idx = self._press_idx
            do_remove = self._dragging_out
            self._press_idx = -1
            self._dragging = False
            self._dragging_out = False
            self._finish_drag_ghost()
            if do_remove:
                self._remove_dock_index(idx)
            self.update()
            return

        self._press_idx = -1
        pos = e.position()
        idx = self._hit_icon(pos)
        if e.button() == Qt.MouseButton.RightButton:
            self._show_menu(idx, e.globalPosition().toPoint())
            return
        if e.button() != Qt.MouseButton.LeftButton:
            return
        if 0 <= idx < len(self.icons):
            self.icons[idx].bounce_t = QtCore.QTime.currentTime().msecsSinceStartOfDay() / 1000.0
            self._wake()
            try:
                self.icons[idx].action()
            except Exception:  # noqa: BLE001
                pass
            QtCore.QTimer.singleShot(80, self._sync_bottom_z)

    def _confirm_empty_recycle(self, count: int, size: int) -> bool:
        box = QtWidgets.QMessageBox(self)
        box.setWindowTitle("清空回收站")
        box.setIcon(QtWidgets.QMessageBox.Icon.Warning)
        box.setText("要永久删除回收站中的所有项目吗？")
        box.setInformativeText(f"共 {count} 个项目（{_fmt_bytes(size)}），清空后无法恢复。")
        btn_yes = box.addButton("清空回收站", QtWidgets.QMessageBox.ButtonRole.DestructiveRole)
        btn_no = box.addButton("取消", QtWidgets.QMessageBox.ButtonRole.RejectRole)
        box.setDefaultButton(btn_no)
        box.setEscapeButton(btn_no)
        box.exec()
        return box.clickedButton() is btn_yes

    def _empty_recycle_bin(self):
        """Dock 回收站图标右键「清空回收站」：先确认，再调用系统 API 静默清空并给出反馈。"""
        size, count = _recycle_info()
        if count <= 0:
            QtWidgets.QToolTip.showText(QtGui.QCursor.pos(), "回收站已经是空的", self)
            return
        if not self._confirm_empty_recycle(count, size):
            return
        ok = _empty_recycle_bin_now()
        msg = "回收站已清空" if ok else "清空回收站失败，请稍后重试"
        QtWidgets.QToolTip.showText(QtGui.QCursor.pos(), msg, self)

    def _popup_z_menu(self, pos: QtCore.QPoint):
        """窗口层级二级菜单：只在点击「窗口层级」后弹出，不再随鼠标悬停自动展开。"""
        z = styled_menu(self)
        cur = self._z_mode()
        for k, label in (("normal", "普通窗口（不总在最前）"), ("bottom", "贴近桌面底层"), ("top", "始终置顶")):
            a = z.addAction(("✓  " if cur == k else "    ") + label)
            a.triggered.connect(lambda _=False, mode=k: (cfg.set("dock.z_mode", mode), cfg.set("dock.always_on_top", mode == "top"), self.apply_window_mode()))
        z.popup(pos)

    def _show_menu(self, idx: int, gpos: QtCore.QPoint):
        m = styled_menu(self)
        if 0 <= idx < len(self.icons):
            di = self.icons[idx]
            m.addAction(f"打开 {di.name}").triggered.connect(di.action)
            if di.sys_key == "recycle":
                _rsize, _rcnt = _recycle_info()
                if _rcnt > 0:
                    a_empty = m.addAction(f"清空回收站（{_rcnt} 项 · {_fmt_bytes(_rsize)}）")
                    a_empty.triggered.connect(lambda _=False: QtCore.QTimer.singleShot(0, self._empty_recycle_bin))
                else:
                    a_empty = m.addAction("清空回收站（回收站已是空的）")
                    a_empty.setEnabled(False)
            if di.launcher_idx >= 0:
                if di.path and di.kind != "folder":
                    m.addAction("以管理员身份打开").triggered.connect(
                        lambda _=False, p=di.path: _launch_as_admin(p))
                m.addAction("编辑图标与路径…").triggered.connect(
                    lambda _=False, i=di.launcher_idx: self._edit_launcher_item(i))
                m.addAction("从 Dock / 快速启动移除").triggered.connect(lambda _=False, i=idx: self._remove_dock_index(i))
            elif di.sys_key:
                m.addAction("在 Dock 中隐藏此图标").triggered.connect(lambda _=False, i=idx: self._remove_dock_index(i))
            m.addSeparator()

        cur_zm = self._z_mode()
        cur_label = {"normal": "普通", "bottom": "桌面底层", "top": "置顶"}.get(cur_zm, "普通")
        a_zm = m.addAction(f"窗口层级（{cur_label}）…")
        a_zm.triggered.connect(lambda: QtCore.QTimer.singleShot(
            0, lambda: self._popup_z_menu(QtGui.QCursor.pos())))

        a_hide = m.addAction("靠近边缘自动隐藏")
        a_hide.setCheckable(True)
        a_hide.setChecked(self._auto_hide())
        a_hide.triggered.connect(lambda on: (cfg.set("dock.auto_hide", bool(on)), self.apply_window_mode()))

        m.addAction("Dock 栏外观与设置…").triggered.connect(self.settings_requested.emit)
        m.addAction("管理快速启动应用…").triggered.connect(
            lambda: (self.ctx.island.expand("launch"), self.ctx.island.raise_()) if self.ctx.island else None
        )
        m.addSeparator()
        m.addAction("关闭 Dock 栏").triggered.connect(lambda: self.set_enabled(False))
        m.popup(gpos)

    # ---------------------------------------------------------------- 拖入添加应用（支持插入定位）
    @staticmethod
    def _drop_paths(mime: QtCore.QMimeData) -> list[str]:
        if not mime or not mime.hasUrls():
            return []
        return [u.toLocalFile() for u in mime.urls() if u.isLocalFile() and u.toLocalFile()]

    def _compute_drop_slot(self, pos: QtCore.QPointF) -> int:
        ax = self._axis(pos)
        # 在 launcher 区域内找插入序号
        launcher_positions = [(i, self._base_centers[i], self.icons[i].launcher_idx)
                              for i in range(len(self.icons)) if self.icons[i].launcher_idx >= 0]
        if not launcher_positions:
            return len(cfg.get("launcher") or [])
        for _idx, c, lidx in launcher_positions:
            if ax < c:
                return lidx
        return len(cfg.get("launcher") or [])

    SUPPORTED_DROP_EXTS = {".exe", ".lnk", ".url", ".bat", ".cmd"}

    @staticmethod
    def _validate_drop_paths(paths: list[str]) -> tuple[list[str], list[str]]:
        """区分可添加项与不支持项，返回 (accepted, reasons)。目录/应用/快捷方式可添加，其它给出原因。"""
        accepted: list[str] = []
        reasons: list[str] = []
        for p in paths:
            try:
                if not p or not os.path.exists(p):
                    reasons.append(f"{os.path.basename(p) or p}：路径不存在")
                    continue
                if os.path.isdir(p) or os.path.splitext(p)[1].lower() in SUPPORTED_DROP_EXTS:
                    accepted.append(p)
                else:
                    reasons.append(f"{os.path.basename(p)}：不支持的文件类型（仅支持应用、快捷方式、脚本和文件夹）")
            except Exception as e:  # noqa: BLE001
                reasons.append(f"{os.path.basename(p) or p}：{e}")
        return accepted, reasons

    def _show_drop_feedback(self, text: str):
        if not text:
            return
        self._drop_feedback = text
        self._drop_feedback_t = time.monotonic()
        QtWidgets.QToolTip.showText(QtGui.QCursor.pos(), text, self)

    def dragEnterEvent(self, e):
        paths = self._drop_paths(e.mimeData())
        accepted, reasons = self._validate_drop_paths(paths)
        if accepted:
            self._drop_active = True
            self._drop_insert_slot = self._compute_drop_slot(e.position())
            if reasons:
                self._show_drop_feedback(f"已忽略 {len(reasons)} 个不支持的项目")
            self.update()
            e.acceptProposedAction()
        else:
            if paths:
                self._show_drop_feedback(reasons[0] if reasons else "无法识别拖入的文件")
            e.ignore()

    def dragMoveEvent(self, e):
        accepted, _reasons = self._validate_drop_paths(self._drop_paths(e.mimeData()))
        if accepted:
            self._drop_active = True
            self._drop_insert_slot = self._compute_drop_slot(e.position())
            self.update()
            e.acceptProposedAction()
        else:
            self._drop_active = False
            e.ignore()

    def dragLeaveEvent(self, e):
        self._drop_active = False
        self._drop_insert_slot = -1
        self.update()

    def dropEvent(self, e):
        paths = self._drop_paths(e.mimeData())
        accepted, reasons = self._validate_drop_paths(paths)
        slot = self._drop_insert_slot
        self._drop_active = False
        self._drop_insert_slot = -1
        if not accepted:
            self._show_drop_feedback(reasons[0] if reasons else "没有可添加的项目")
            self.update()
            e.ignore()
            return
        items = list(cfg.get("launcher") or [])
        existing = {os.path.normcase(os.path.normpath(expand(str(it.get("path") or "")))) for it in items}
        new_entries = []
        dup = 0
        for p in accepted:
            norm = os.path.normcase(os.path.normpath(p))
            if norm in existing:
                dup += 1
                continue
            try:
                entry = make_launch_entry(p)
            except Exception as err:  # noqa: BLE001
                reasons.append(f"{os.path.basename(p)}：{err}")
                continue
            if not entry or not entry.get("path"):
                reasons.append(f"{os.path.basename(p)}：无法创建 Dock 项目")
                continue
            new_entries.append(entry)
            existing.add(norm)
        if new_entries:
            ins = len(items) if slot < 0 or slot > len(items) else slot
            items[ins:ins] = new_entries
            cfg.set("launcher", items)
            if not cfg.get("dock.show_apps", True):
                cfg.set("dock.show_apps", True)
            self.rebuild()
            pg = self.ctx.pages.get("launch")
            if pg and pg.inner is not None:
                pg.inner.build_launcher()
            self.items_changed.emit()
            msg = f"已添加 {len(new_entries)} 个项目"
            extra = []
            if dup:
                extra.append(f"{dup} 个已在 Dock 中")
            if reasons:
                extra.append(f"{len(reasons)} 个失败")
            if extra:
                msg += "；" + "，".join(extra)
            self._show_drop_feedback(msg)
            self.update()
            e.acceptProposedAction()
        else:
            if dup and not reasons:
                self._show_drop_feedback("这个项目已经在 Dock 中了")
            elif reasons:
                self._show_drop_feedback(reasons[0] if len(reasons) == 1 else
                                         f"{len(reasons)} 个项目无法添加：{reasons[0]}")
            self.update()
            e.ignore()

    # ---------------------------------------------------------------- 绘制（5种背景样式 + 0~100% 透明度）
    def _paint_shelf(self, p: QtGui.QPainter, shelf: QtCore.QRectF, edge: str):
        style = self._bg_style()
        op = self._bg_opacity()
        if style == "none" or op <= 0.004:
            return
        rad = self._corner_radius()
        if style == "pill":
            rad = min(shelf.width(), shelf.height()) / 2
        border_a = round((65 if theme.dark else 190) * op) if self._show_border() else 0

        if style == "shelf" and edge == "bottom":
            # Nexus 3D 透视玻璃台面
            tilt = min(14.0, shelf.width() * 0.04)
            poly = QtGui.QPainterPath()
            poly.moveTo(shelf.left() + tilt, shelf.top())
            poly.lineTo(shelf.right() - tilt, shelf.top())
            poly.lineTo(shelf.right(), shelf.bottom() - 2)
            poly.lineTo(shelf.left(), shelf.bottom() - 2)
            poly.closeSubpath()
            g = QtGui.QLinearGradient(shelf.topLeft(), shelf.bottomLeft())
            if theme.dark:
                g.setColorAt(0.0, QtGui.QColor(48, 56, 76, round(185 * op)))
                g.setColorAt(1.0, QtGui.QColor(18, 22, 32, round(225 * op)))
            else:
                g.setColorAt(0.0, QtGui.QColor(255, 255, 255, round(190 * op)))
                g.setColorAt(1.0, QtGui.QColor(218, 228, 244, round(220 * op)))
            p.setPen(QtGui.QPen(QtGui.QColor(255, 255, 255, border_a), 1.0) if border_a else Qt.PenStyle.NoPen)
            p.setBrush(g)
            p.drawPath(poly)
            if border_a:
                p.setPen(QtGui.QPen(QtGui.QColor(255, 255, 255, round(80 * op)), 1.2))
                p.drawLine(QtCore.QPointF(shelf.left() + 2, shelf.bottom() - 2),
                           QtCore.QPointF(shelf.right() - 2, shelf.bottom() - 2))
            return

        if style == "solid":
            bg = QtGui.QColor(24, 28, 38, round(240 * op)) if theme.dark else QtGui.QColor(248, 250, 254, round(242 * op))
            p.setPen(QtGui.QPen(QtGui.QColor(255, 255, 255, border_a), 1.0) if border_a else Qt.PenStyle.NoPen)
            p.setBrush(bg)
            p.drawRoundedRect(shelf, rad, rad)
            return

        # "glass"（默认毛玻璃）与 "pill"（悬浮胶囊）
        sg = QtGui.QLinearGradient(shelf.topLeft(), shelf.bottomLeft())
        if theme.dark:
            sg.setColorAt(0.0, QtGui.QColor(34, 40, 56, round(185 * op)))
            sg.setColorAt(0.4, QtGui.QColor(22, 26, 38, round(210 * op)))
            sg.setColorAt(1.0, QtGui.QColor(14, 17, 26, round(225 * op)))
        else:
            sg.setColorAt(0.0, QtGui.QColor(255, 255, 255, round(195 * op)))
            sg.setColorAt(0.4, QtGui.QColor(242, 246, 252, round(215 * op)))
            sg.setColorAt(1.0, QtGui.QColor(224, 232, 245, round(228 * op)))
        p.setPen(QtGui.QPen(QtGui.QColor(255, 255, 255, border_a), 1.0) if border_a else Qt.PenStyle.NoPen)
        p.setBrush(sg)
        p.drawRoundedRect(shelf, rad, rad)

        if edge == "bottom" and border_a:
            p.setPen(QtGui.QPen(QtGui.QColor(255, 255, 255, round((52 if theme.dark else 120) * op)), 1.0))
            inset = max(8.0, rad * 0.7)
            p.drawLine(
                QtCore.QPointF(shelf.x() + inset, shelf.y() + 1.0),
                QtCore.QPointF(shelf.right() - inset, shelf.y() + 1.0),
            )

    def paintEvent(self, e):
        p = QtGui.QPainter(self)
        p.setRenderHint(QtGui.QPainter.RenderHint.Antialiasing)
        p.setRenderHint(QtGui.QPainter.RenderHint.SmoothPixmapTransform)
        if not self._shelf_rect.isEmpty():
            edge = self._edge()
            self._paint_shelf(p, self._shelf_rect, edge)
        if not self.icons:
            if self._drop_active and not self._shelf_rect.isEmpty():
                p.setPen(QtGui.QPen(theme.on_color(), 2, Qt.PenStyle.DashLine))
                p.drawRoundedRect(self._shelf_rect, 12, 12)
            return

        icon = self._icon_size()
        edge = self._edge()
        show_refl = self._show_reflection()
        refl = round(icon * self.REFLECT) if show_refl else 0

        # 拖入外部文件时绘制提示边框 + 明确的插入目标线
        if self._drop_active:
            p.setPen(QtGui.QPen(theme.on_color(), 2, Qt.PenStyle.DashLine))
            fill = QtGui.QColor(theme.on_color())
            fill.setAlpha(36)
            p.setBrush(fill)
            p.drawRoundedRect(self._shelf_rect.adjusted(-4, -4, 4, 4), 14, 14)
            slot = self._drop_insert_slot
            cands = [(di.launcher_idx, r) for di, r in zip(self.icons, self._cur_rects)
                     if di.launcher_idx >= 0 and r is not None]
            if cands and slot >= 0:
                forward = [r for lid, r in cands if lid >= slot]
                ref = min(forward, key=lambda r: self._axis_center(r)) if forward else max(
                    cands, key=lambda x: self._axis_center(x[1]))[1]
                col = theme.sem("info")
                p.setPen(QtGui.QPen(col, 3, Qt.PenStyle.SolidLine, Qt.PenCapStyle.RoundCap))
                pad = 6.0
                if self._is_vertical():
                    y = ref.top() - 3 if forward else ref.bottom() + 3
                    x0 = self._shelf_rect.left() + 6
                    x1 = self._shelf_rect.right() - 6
                    p.drawLine(QtCore.QPointF(x0, y), QtCore.QPointF(x1, y))
                    p.setBrush(col)
                    p.setPen(Qt.PenStyle.NoPen)
                    p.drawEllipse(QtCore.QPointF(x0, y), 3.5, 3.5)
                    p.drawEllipse(QtCore.QPointF(x1, y), 3.5, 3.5)
                else:
                    x = ref.left() - 3 if forward else ref.right() + 3
                    y0 = self._shelf_rect.top() + 4
                    y1 = self._shelf_rect.bottom() - pad
                    p.drawLine(QtCore.QPointF(x, y0), QtCore.QPointF(x, y1))
                    p.setBrush(col)
                    p.setPen(Qt.PenStyle.NoPen)
                    p.drawEllipse(QtCore.QPointF(x, y0), 3.5, 3.5)
                    p.drawEllipse(QtCore.QPointF(x, y1), 3.5, 3.5)

        order = sorted(range(len(self.icons)), key=lambda i: self._cur_scales[i])
        for i in order:
            di = self.icons[i]
            dr = self._cur_rects[i]
            if di.normal is None:
                continue
            dim = 0.25 if (self._dragging and i == self._press_idx and self._dragging_out) else 1.0
            p.setOpacity(dim)

            if show_refl and di.reflect is not None:
                rw = dr.width()
                rh_scaled = max(4.0, refl * (0.85 + 0.15 * self._cur_scales[i]))
                if edge == "bottom":
                    p.drawPixmap(QtCore.QRectF(dr.x(), dr.bottom() + 2, rw, rh_scaled).toRect(), di.reflect)
                elif edge == "left":
                    p.drawPixmap(QtCore.QRectF(dr.x() - rh_scaled - 2, dr.y(), rh_scaled, dr.height()).toRect(), di.reflect)
                else:
                    p.drawPixmap(QtCore.QRectF(dr.right() + 2, dr.y(), rh_scaled, dr.height()).toRect(), di.reflect)

            p.drawPixmap(dr.toRect(), di.normal)
            p.setOpacity(1.0)

            if self._show_running_dot() and di.exe and di.exe in self._running_exes:
                if edge == "bottom":
                    dot_c = QtCore.QPointF(dr.center().x(), self._shelf_rect.bottom() - 5)
                elif edge == "left":
                    dot_c = QtCore.QPointF(self._shelf_rect.x() + 5, dr.center().y())
                else:
                    dot_c = QtCore.QPointF(self._shelf_rect.right() - 5, dr.center().y())
                p.setPen(Qt.PenStyle.NoPen)
                # 指示点统一用白色；浅色壁纸/浅色 Dock 上加一圈很淡的深色外晕，避免白点糊掉
                p.setBrush(QtGui.QColor(0, 0, 0, 70 if theme.dark else 110))
                p.drawEllipse(dot_c, 3.5, 3.5)
                p.setBrush(QtGui.QColor("#ffffff"))
                p.drawEllipse(dot_c, 2.3, 2.3)

        # 悬停应用名称气泡
        if (self._show_label() and not self._dragging and 0 <= self._hover_idx < len(self.icons)
                and self._mag > 0.25):
            di = self.icons[self._hover_idx]
            dr = self._cur_rects[self._hover_idx]
            f = ui_font(12, W.DemiBold)
            fm = QtGui.QFontMetrics(f)
            tw = fm.horizontalAdvance(di.name) + 20
            th = 24
            if edge == "bottom":
                bx = max(4.0, min(self.width() - tw - 4.0, dr.center().x() - tw / 2))
                by = max(2.0, dr.top() - th - 8)
            elif edge == "left":
                bx = min(self.width() - tw - 4.0, dr.right() + 10)
                by = max(4.0, min(self.height() - th - 4.0, dr.center().y() - th / 2))
            else:
                bx = max(4.0, dr.left() - tw - 10)
                by = max(4.0, min(self.height() - th - 4.0, dr.center().y() - th / 2))
            pill = QtCore.QRectF(bx, by, tw, th)
            alpha = min(1.0, self._mag)
            p.setPen(QtGui.QPen(QtGui.QColor(255, 255, 255, round(55 * alpha)), 1.0))
            p.setBrush(QtGui.QColor(18, 22, 32, round(220 * alpha)))
            p.drawRoundedRect(pill, th / 2, th / 2)
            p.setFont(f)
            p.setPen(QtGui.QColor(248, 250, 252, round(245 * alpha)))
            p.drawText(pill, Qt.AlignmentFlag.AlignCenter, di.name)
