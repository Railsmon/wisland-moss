# -*- coding: utf-8 -*-
"""灵动岛主窗口。

几何有三种模式：
- anchored：吸附在某条屏幕边上，贴边一侧与屏幕边缘通过两侧"表面张力"内凹圆角相连；
- drag：长按后跟随鼠标（弹簧跟随产生拖拽惯性），本体按速度变成泪滴形；
         离开原边缘时液桥被拉长、变细，超过阈值后断开，边缘残留的小水滴缩回；
         靠近任意边缘时会重新"伸出"液桥；
- snap：松手后吸附到最近的边，垂直方向欠阻尼弹簧带回弹，冲过边缘时转化为挤压形变。

窗口本身是固定大小的透明分层窗口，跟着本体移动；透明区域不接收鼠标。
毛玻璃 = 截取身后画面（本窗口已排除在截图之外）-> 缩小模糊 -> 纹理画刷填充形状。
"""
from __future__ import annotations

import ctypes
import math
import time
from ctypes import wintypes

from PySide6 import QtCore, QtGui, QtWidgets

from ..core.config import DATA_DIR, cfg
from ..core.redact import redact
from .anim import Spring, clamp, lerp, smooth
from .captureguard import CaptureGuard, _log
from .hint import Hint
from .compact import CompactView
from .glass import Backdrop, exclude_from_capture
from .nav import NavBar
from .shape import anchored_path, body_path, body_points, deform, drip_path, edge_corners, neck_path, poly_path
from .theme import G, theme


def _hlog(msg: str):
    """调试：记录悬停展开/收起状态机的状态，排查「不展开 / 展开关不上」。"""
    try:
        path = DATA_DIR / "hover_debug.log"
        if path.exists() and path.stat().st_size > 200_000:
            path.write_text("", encoding="utf-8")
        with open(path, "a", encoding="utf-8") as f:
            f.write(time.strftime("%H:%M:%S ") + redact(str(msg)) + "\n")
    except Exception:  # noqa: BLE001
        pass

Qt = QtCore.Qt
user32 = ctypes.WinDLL("user32", use_last_error=True)
user32.RegisterHotKey.argtypes = [wintypes.HWND, ctypes.c_int, wintypes.UINT, wintypes.UINT]
user32.RegisterHotKey.restype = wintypes.BOOL
user32.UnregisterHotKey.argtypes = [wintypes.HWND, ctypes.c_int]
user32.UnregisterHotKey.restype = wintypes.BOOL

WIN_W, WIN_H = 900, 680          # 窗口（逻辑像素），需容纳展开尺寸 + 液桥 + 阴影
EXP_W = 540
PAD = 12
NAV_H = 36
FILLET = 13.0                    # 贴边两侧内凹圆角
BREAK = 64.0                     # 液桥拉断距离
JOIN = 30.0                      # 靠近到这个距离时液桥伸出
EDGE_MARGIN = 6
STRIP_LENGTH, STRIP_DEPTH = 96.0, 4.0

GWL_EXSTYLE = -20
GCL_STYLE = -26
CS_SAVEBITS = 0x00000800
SW_HIDE = 0
SW_SHOWNOACTIVATE = 4
WS_EX_NOACTIVATE = 0x08000000
WS_EX_TRANSPARENT = 0x00000020
WM_HOTKEY = 0x0312
HSHELL_FLASH = 0x8006
MOD = {"alt": 0x1, "ctrl": 0x2, "control": 0x2, "shift": 0x4, "win": 0x8}
MOD_NOREPEAT = 0x4000

user32.GetWindowLongPtrW.restype = ctypes.c_ssize_t
user32.GetWindowLongPtrW.argtypes = [wintypes.HWND, ctypes.c_int]
user32.SetWindowLongPtrW.restype = ctypes.c_ssize_t
user32.SetWindowLongPtrW.argtypes = [wintypes.HWND, ctypes.c_int, ctypes.c_ssize_t]
user32.GetClassLongPtrW.restype = ctypes.c_ssize_t
user32.GetClassLongPtrW.argtypes = [wintypes.HWND, ctypes.c_int]
user32.SetClassLongPtrW.restype = ctypes.c_ssize_t
user32.SetClassLongPtrW.argtypes = [wintypes.HWND, ctypes.c_int, ctypes.c_ssize_t]
user32.ShowWindow.restype = wintypes.BOOL
user32.ShowWindow.argtypes = [wintypes.HWND, ctypes.c_int]
user32.GetWindowThreadProcessId.argtypes = [wintypes.HWND, ctypes.POINTER(wintypes.DWORD)]
user32.GetWindowThreadProcessId.restype = wintypes.DWORD
user32.GetForegroundWindow.restype = wintypes.HWND
user32.RegisterWindowMessageW.restype = wintypes.UINT


def parse_hotkey(s: str) -> tuple[int, int] | None:
    """解析 'Ctrl+Alt+I' 一类快捷键；含未知按键、重复主键或越界 F 键时返回 None。"""
    parts = [x.strip().lower() for x in (s or "").split("+") if x.strip()]
    if not parts:
        return None
    mods = 0
    vk = 0
    for x in parts:
        if x in MOD:
            mods |= MOD[x]
        elif len(x) == 1 and x.isalnum():
            if vk:
                return None
            vk = ord(x.upper())
        elif x.startswith("f") and x[1:].isdigit():
            n = int(x[1:])
            if vk or not (1 <= n <= 24):
                return None
            vk = 0x70 + n - 1
        elif x == "space":
            if vk:
                return None
            vk = 0x20
        else:
            return None
    return (mods | MOD_NOREPEAT, vk) if vk else None


class _RightClickHook:
    """穿透模式下窗口对鼠标完全透明；用低级鼠标钩子只截获落在灵动岛上的右键。
    只在穿透模式开启时安装，回调对非右键消息立即放行。"""
    WM_RBUTTONDOWN, WM_RBUTTONUP = 0x0204, 0x0205

    def __init__(self, island):
        self.island = island
        self.handle = None
        self._proc = None

    def install(self):
        if self.handle:
            return
        u = ctypes.WinDLL("user32", use_last_error=True)
        k = ctypes.WinDLL("kernel32", use_last_error=True)

        class MSLLHOOKSTRUCT(ctypes.Structure):
            _fields_ = [("pt", wintypes.POINT), ("mouseData", wintypes.DWORD), ("flags", wintypes.DWORD),
                        ("time", wintypes.DWORD), ("dwExtraInfo", ctypes.c_size_t)]

        LRESULT = ctypes.c_ssize_t
        HOOKPROC = ctypes.WINFUNCTYPE(LRESULT, ctypes.c_int, wintypes.WPARAM, wintypes.LPARAM)
        u.SetWindowsHookExW.argtypes = [ctypes.c_int, HOOKPROC, wintypes.HINSTANCE, wintypes.DWORD]
        u.SetWindowsHookExW.restype = ctypes.c_void_p
        u.CallNextHookEx.argtypes = [ctypes.c_void_p, ctypes.c_int, wintypes.WPARAM, wintypes.LPARAM]
        u.CallNextHookEx.restype = LRESULT
        u.UnhookWindowsHookEx.argtypes = [ctypes.c_void_p]
        k.GetModuleHandleW.restype = wintypes.HMODULE
        self._u = u
        isl = self.island

        def proc(code, wparam, lparam):
            if code == 0 and wparam == 0x020A:        # WM_MOUSEWHEEL
                info = ctypes.cast(lparam, ctypes.POINTER(MSLLHOOKSTRUCT)).contents
                dpr = isl.scr.devicePixelRatio()
                sg = isl.scr.geometry()
                lx = sg.x() + (info.pt.x - sg.x()) / dpr
                ly = sg.y() + (info.pt.y - sg.y()) / dpr
                if isl.isVisible() and not isl.expanded and isl._inside(QtCore.QPoint(round(lx), round(ly))):
                    delta = ctypes.c_short((info.mouseData >> 16) & 0xFFFF).value
                    QtCore.QTimer.singleShot(0, lambda d=delta: isl.wheel_compact.emit(1 if d > 0 else -1))
                    return 1
            if code == 0 and wparam in (self.WM_RBUTTONDOWN, self.WM_RBUTTONUP):
                info = ctypes.cast(lparam, ctypes.POINTER(MSLLHOOKSTRUCT)).contents
                # 钩子坐标是物理像素，换算成 Qt 逻辑坐标
                dpr = isl.scr.devicePixelRatio()
                sg = isl.scr.geometry()
                lx = sg.x() + (info.pt.x - sg.x()) / dpr
                ly = sg.y() + (info.pt.y - sg.y()) / dpr
                if isl.isVisible() and isl._inside(QtCore.QPoint(round(lx), round(ly))):
                    if wparam == self.WM_RBUTTONUP:
                        pos = QtCore.QPoint(round(lx), round(ly))
                        QtCore.QTimer.singleShot(0, lambda: isl.menu_requested.emit(pos))
                    return 1          # 吞掉右键，不传给下面的窗口
            return u.CallNextHookEx(self.handle, code, wparam, lparam)

        self._proc = HOOKPROC(proc)
        self.handle = u.SetWindowsHookExW(14, self._proc, k.GetModuleHandleW(None), 0)

    def remove(self):
        if self.handle:
            self._u.UnhookWindowsHookEx(self.handle)
        self.handle = None
        self._proc = None


class _Veil(QtWidgets.QWidget):
    """内容渐显用的"玻璃面纱"：盖在内容上，画和灵动岛完全相同的玻璃，不透明度从 1 降到 0。
    普通子控件、与灵动岛同一次绘制，不会像 QGraphicsOpacityEffect 那样出现没有玻璃底的帧。"""

    def __init__(self, island):
        super().__init__(island)
        self.island = island
        self.alpha = 0.0
        self.setAttribute(Qt.WidgetAttribute.WA_TransparentForMouseEvents)
        self.hide()

    def paintEvent(self, e):
        if self.alpha <= 0.002:
            return
        p = QtGui.QPainter(self)
        p.setRenderHint(QtGui.QPainter.RenderHint.Antialiasing)
        p.setRenderHint(QtGui.QPainter.RenderHint.SmoothPixmapTransform)
        p.setOpacity(self.alpha)
        p.translate(-self.x(), -self.y())
        self.island._paint_glass(p, self.island.path, crossfade=False)
        p.end()


class _FullRepaintFilter(QtCore.QObject):
    """透明分层窗口必须整窗刷新。

    Windows 对带逐像素透明的分层窗口只提交“脏矩形”时，会把半透明像素和屏幕原有结果再叠一次；
    子控件（按钮悬停、分段控件、小形象、导航栏等）每调用一次 update()，它自己的矩形就会被重复叠色，
    很快显出一块比周围更亮的直角矩形底。这里在任意 UpdateRequest 到达灵动岛时把整窗标脏，
    让 Qt 始终整窗刷新（同一轮事件里的重复请求会被 Qt 合并，不增加正常动画的帧数）。
    """

    def __init__(self, island):
        super().__init__(island)
        self.island = island

    def eventFilter(self, obj, ev):
        if obj is self.island and ev.type() == QtCore.QEvent.Type.UpdateRequest:
            self.island.update()
        return False


class _BlankDoubleClick(QtCore.QObject):
    """灵动岛展开后，双击空白区域（不是按钮 / 输入框等控件）也切换 悬停展开 ↔ 长关。"""

    def __init__(self, island):
        super().__init__(island)
        self.island = island

    def eventFilter(self, obj, ev):
        if ev.type() != QtCore.QEvent.Type.MouseButtonDblClick or not isinstance(obj, QtWidgets.QWidget):
            return False
        isl = self.island
        if obj is isl or obj.window() is not isl or ev.button() != Qt.MouseButton.LeftButton:
            return False
        if self._blank(obj, ev):
            isl.toggle_long_off(ev.globalPosition().toPoint())
            return True
        return False

    @staticmethod
    def _blank(w, ev) -> bool:
        from .nav import NavBar
        from .pages.base import Page
        from .widgets import Card
        if isinstance(w, NavBar):
            return w._hit(ev.position()) < 0
        if isinstance(w, (Page, Card, QtWidgets.QStackedWidget)):
            return True
        if type(w) is QtWidgets.QWidget:                 # 普通容器（内容区、滚动区内层等）
            return True
        p = w.parentWidget()
        if isinstance(p, QtWidgets.QAbstractScrollArea) and w is p.viewport():
            return True
        return False


class _ContentLongDrag(QtCore.QObject):
    """展开时在任意页面内容区域（非按钮 / 输入框 / 可拖控件）长按，也可以拖动整个灵动岛。
    导航栏空白处由 NavBar 自己处理；这里只接管页面正文里的非交互区域。"""

    HOLD_MS = 420
    MOVE_TOL = 8

    def __init__(self, island):
        super().__init__(island)
        self.island = island
        self._obj: QtWidgets.QWidget | None = None
        self._press = QtCore.QPointF()
        self._fired = False
        self._t = QtCore.QTimer(self, singleShot=True, interval=self.HOLD_MS, timeout=self._fire)

    def _cancel(self):
        self._t.stop()
        self._obj = None
        self._fired = False

    @staticmethod
    def _blocked(w: QtWidgets.QWidget, content: QtWidgets.QWidget) -> bool:
        """交互控件不参与长按拖动：按钮 / 滑条 / 输入框 / 自绘可点击行 / 滚动条等。"""
        from .nav import NavBar
        from .widgets import Hoverable, Label, Slider, Switch, Segmented, LineEdit, TextEdit
        cur = w
        while cur is not None:
            if isinstance(cur, NavBar):
                return True
            if isinstance(cur, (Hoverable, Slider, Switch, Segmented, LineEdit, TextEdit)):
                return True
            if isinstance(cur, (QtWidgets.QAbstractButton, QtWidgets.QLineEdit, QtWidgets.QTextEdit,
                                QtWidgets.QPlainTextEdit, QtWidgets.QAbstractSlider, QtWidgets.QScrollBar,
                                QtWidgets.QComboBox, QtWidgets.QAbstractSpinBox,
                                QtWidgets.QAbstractItemView, QtWidgets.QTabBar)):
                return True
            cls = type(cur)
            if (not isinstance(cur, Label) and cls.__module__.startswith("wisland.")
                    and ("mousePressEvent" in cls.__dict__ or "mouseReleaseEvent" in cls.__dict__)):
                return True     # 日历格子 / 自绘拖拽行等；纯文字 Label 仍允许长按
            if cur is content:
                break
            cur = cur.parentWidget()
        return False

    def eventFilter(self, obj, ev):
        t = ev.type()
        isl = self.island
        if t == QtCore.QEvent.Type.MouseButtonRelease and ev.button() == Qt.MouseButton.LeftButton:
            # 左键松开落在子控件上时，岛自己的 mouseReleaseEvent 不会再被调用（不少控件会自己消费 release），
            # 这里兜底清掉岛上残留的按压记录。落在岛本身上则交给 mouseReleaseEvent 正常处理（单击展开要用到 _press）。
            if obj is not isl and isl._press is not None:
                isl._press = None
            if getattr(isl, "nav", None) is not None:
                isl.nav.reset_press()
        if t == QtCore.QEvent.Type.MouseButtonPress:
            if ev.button() != Qt.MouseButton.LeftButton:
                return False
            if not (isinstance(obj, QtWidgets.QWidget) and isl.expanded and isl.mode == "anchored"
                    and isl.content.isVisible() and obj.window() is isl):
                return False
            if not (obj is isl.content or isl.content.isAncestorOf(obj)):
                return False
            if self._blocked(obj, isl.content):
                return False
            self._obj = obj
            self._press = QtCore.QPointF(ev.globalPosition())
            self._fired = False
            self._t.start()
            return False
        if t == QtCore.QEvent.Type.MouseMove:
            if self._obj is not None and not self._fired:
                if not (ev.buttons() & Qt.MouseButton.LeftButton):
                    self._cancel()          # 左键已松开但松开事件没送到：别等 420ms 再误拖
                elif (QtCore.QPointF(ev.globalPosition()) - self._press).manhattanLength() > self.MOVE_TOL:
                    self._cancel()
            return False
        if t == QtCore.QEvent.Type.MouseButtonRelease and ev.button() == Qt.MouseButton.LeftButton:
            if self._obj is not None:
                fired = self._fired
                self._cancel()
                if fired:
                    return True          # 已经进入拖动了，别再让原控件收到一次点击
            return False
        return False

    def _fire(self):
        if self._obj is None or self._fired:
            return
        isl = self.island
        if not (isl.expanded and isl.mode == "anchored" and isl.content.isVisible()):
            self._cancel()
            return
        if not (user32.GetAsyncKeyState(0x01) & 0x8000):
            self._cancel()
            return
        cur = QtGui.QCursor.pos()
        origin = isl.content.mapToGlobal(QtCore.QPoint(0, 0))
        if not QtCore.QRect(origin, isl.content.size()).contains(cur):
            self._cancel()
            return
        self._fired = True
        isl.begin_drag(cur)


class Island(QtWidgets.QWidget):
    expanded_changed = QtCore.Signal(bool)
    hotkey = QtCore.Signal(str)
    hotkeys_failed = QtCore.Signal(list)      # [{name, spec, reason}]
    flash = QtCore.Signal(int)
    wheel_compact = QtCore.Signal(int)
    menu_requested = QtCore.Signal(QtCore.QPoint)
    lock_changed = QtCore.Signal(bool)
    passthrough_changed = QtCore.Signal(bool)
    pin_changed = QtCore.Signal(bool)
    mode_changed = QtCore.Signal(str)

    play_pause_requested = QtCore.Signal()      # 收起态音乐视图的播放 / 暂停键

    def __init__(self, pages: list, peak_fn=None):
        super().__init__(None, Qt.WindowType.FramelessWindowHint | Qt.WindowType.Tool
                         | Qt.WindowType.WindowStaysOnTopHint | Qt.WindowType.NoDropShadowWindowHint)
        self.setWindowTitle("灵动moss")
        from .icon import app_icon
        self.setWindowIcon(app_icon())
        self.setAttribute(Qt.WidgetAttribute.WA_TranslucentBackground)
        self.setAttribute(Qt.WidgetAttribute.WA_ShowWithoutActivating)
        self.setMouseTracking(True)
        self.setAcceptDrops(True)
        self.resize(WIN_W, WIN_H)
        self.peak_fn = peak_fn or (lambda: 0.0)
        self._wipe: QtGui.QRegion | None = None     # 窗口缩小前要清成透明的区域（本地坐标）
        self._drop_savebits()

        self.backdrop = Backdrop()
        self._glass_enabled = bool(cfg.get("island.glass_enabled", True))
        self.backdrop.set_enabled(self._glass_enabled)
        self.compact = CompactView()
        self.pages = pages
        self.page_by_key = {pg.key: pg for pg in pages}

        # ---- 几何状态 ----
        self.edge: str = cfg.get("island.edge", "top")
        if self.edge not in ("top", "bottom", "left", "right"):
            self.edge = "top"
        self.pos_frac: float = float(cfg.get("island.pos", 0.5))
        self.scr: QtGui.QScreen = self._pick_screen()
        self.mode = "anchored"
        self.expanded = False
        cw, ch = self.target_size()
        self.sw = Spring(cw, 300, 0.62, 0.2)
        self.sh = Spring(ch, 300, 0.62, 0.2)
        self.fx = Spring(0, 900, 0.78, 0.2)
        self.fy = Spring(0, 900, 0.78, 0.2)
        self.along = Spring(0, 260, 0.72, 0.2)
        self.gap = Spring(0, 320, 0.40, 0.2)
        self.neck_edge: str | None = self.edge
        self.neck_s = Spring(1, 520, 1.0, 0.01)
        self.drips: list[dict] = []
        self.content_a = Spring(0, 700, 1.0, 0.01)
        self.compact_a = Spring(1, 700, 1.0, 0.01)
        self.drag_off = QtCore.QPointF()
        self.locks: set[str] = set()
        self._t0 = time.perf_counter()
        self._last = self._t0
        self._last_cap = 0.0
        self._win_origin = QtCore.QPoint(0, 0)
        self.path = QtGui.QPainterPath()
        self.body = QtCore.QRectF()
        self._hover_since = None
        self._out_since = None
        self._press: QtCore.QPointF | None = None
        self._fs_hidden = False
        self._capture_hidden = False          # 截图工具抓屏期间被临时藏起来（见 captureguard）
        self._prev_fg = None
        self._registered_hotkeys: dict[int, str] = {}
        self._rhook = _RightClickHook(self)
        self._guard = CaptureGuard(self)
        self._hint = Hint()
        self._tips_done = False
        self._navtip_label = ""
        # 悬停提示延迟 420ms 才冒头：手快的人一划而过、或者直接点图标，就不会被气泡打扰
        self._navtip_t = QtCore.QTimer(self, singleShot=True, interval=420, timeout=self._show_nav_tip)
        self._mask_rect = None
        self._floor_t: dict = {}
        self.poke = Spring(0, 380, 0.55, 0.004)
        # 形状过渡量：0 = 胶囊，1 = 刘海。切换时平滑插值圆角与贴边间距，
        # 避免老实现里"8px 硬跳 + 圆角突变"那一帧的闪烁观感。
        self.shape_mix = Spring(1.0 if self.shape == "notch" else 0.0, 430, 0.92, 0.004)
        self.hover_anim = Spring(0, 150, 0.82, 0.001)   # 鼠标滑入的缓冲过渡动画（柔光高亮 + 预膨胀）
        self._hover_on = False
        self._poke_pt = QtCore.QPointF()
        self._poke_sm = QtCore.QPointF()          # 平滑后的按压位置（凹陷跟着鼠标滑动）
        self._floor_on: dict = {}
        self._bd_shown = None
        self._bd_prev = None
        self._bd_fade_t0 = 0.0
        self._bd_dirty = True                  # 需要重新取一次背景（切页 / 换形状等）
        self._shell_msg = 0
        self._dirty = QtCore.QRect()
        # ---- 绘制缓存 / 脏标记 ----
        self._paint_dirty = True
        self._geom_t = 0.0
        self._shadow_pm: QtGui.QPixmap | None = None
        self._shadow_key = None
        self._gloss_key = None
        self._gloss_brush: QtGui.QBrush | None = None
        self._tint_key = None
        self._tint_brush: QtGui.QBrush | None = None
        self._rim_key = None
        self._rim_brush: QtGui.QBrush | None = None
        # 静态底（阴影 + 毛玻璃 + 色调 + 光泽 + 轮廓）整块烘焙成离屏位图：
        # 形状不变时每帧只贴图，不再逐帧做 3 次 fillPath + 2 次 strokePath。
        self._chrome_cur: tuple | None = None
        self._chrome_prev: tuple | None = None
        self._chrome_key = None
        self._chrome_geom_key = None
        self._plain_path: QtGui.QPainterPath | None = None
        self._path_plain = False
        # 尺寸提示缓存：收起态不必每帧重算（内含字体度量，开销不小）
        self._size_hint: tuple[float, float] | None = None
        self._size_t = 0.0
        # HSHELL_FLASH 去重：同一窗口句柄 1.5s 内只处理一次
        self._flash_seen: dict[int, float] = {}

        # ---- 展开内容 ----
        self.content = QtWidgets.QWidget(self)
        self.nav = NavBar(self._nav_items(), self.content, NAV_H)
        self.stack = QtWidgets.QStackedWidget(self.content)
        for pg in pages:
            self.stack.addWidget(pg)
            pg.island = self
        lay = QtWidgets.QVBoxLayout(self.content)
        lay.setSpacing(8)
        self._content_lay = lay
        self._nav_bottom = None
        self._place_nav()
        self.nav.changed.connect(self.show_page)
        self.nav.drag_requested.connect(self.begin_drag)
        self.nav.order_changed.connect(self.set_page_order)
        self.nav.reset_requested.connect(self.reset_page_order)
        self.nav.hint_requested.connect(self._on_nav_hint)
        self.content.hide()
        self.veil = _Veil(self)
        self._opacity: QtWidgets.QGraphicsOpacityEffect | None = None
        default = cfg.get("island.last_tab") or cfg.get("island.default_tab", "home")
        self._page_key = default if default in self.nav.keys() else self.nav.keys()[0]
        self.nav.set_current(self._page_key)
        self.stack.setCurrentWidget(self.page_by_key[self._page_key])

        # ---- 计时器 ----
        self.timer = QtCore.QTimer(self)
        self.timer.setTimerType(Qt.TimerType.PreciseTimer)
        self.timer.setInterval(16)
        self.timer.timeout.connect(self._tick)
        # 收起静止时停掉帧定时器，只在眨眼 / 整秒刷新时单次唤醒，避免 24fps 空转
        self._wake_timer = QtCore.QTimer(self)
        self._wake_timer.setSingleShot(True)
        self._wake_timer.timeout.connect(self._on_idle_wake)
        # 毛玻璃刷新节拍：只负责按当前形态/可见性更新后台采样间隔，实际截屏在 Backdrop 线程
        self._bd_refresh_timer = QtCore.QTimer(self)
        self._bd_refresh_timer.setInterval(500)
        self._bd_refresh_timer.timeout.connect(self._on_bd_refresh)
        self.poll = QtCore.QTimer(self, interval=80, timeout=self._poll_hover)
        self.lp_timer = QtCore.QTimer(self, singleShot=True, interval=420, timeout=self._long_press)
        self._click_timer = QtCore.QTimer(self, singleShot=True, timeout=self._single_click)
        self._dbl_filter = _BlankDoubleClick(self)
        QtWidgets.QApplication.instance().installEventFilter(self._dbl_filter)
        self._full_filter = _FullRepaintFilter(self)
        QtWidgets.QApplication.instance().installEventFilter(self._full_filter)
        self._content_drag = _ContentLongDrag(self)
        QtWidgets.QApplication.instance().installEventFilter(self._content_drag)
        self.backdrop.ready.connect(self._on_backdrop)
        theme.changed.connect(self._on_theme_changed)

        self._place_initial()
        self.refresh_pages()
        QtGui.QGuiApplication.instance().screenRemoved.connect(self._screen_removed)

    # ================================================================ 屏幕 / 位置
    def _pick_screen(self) -> QtGui.QScreen:
        screens = QtGui.QGuiApplication.screens()
        name = cfg.get("island.screen_name")
        if name:
            return next((s for s in screens if s.name() == name), QtGui.QGuiApplication.primaryScreen())
        i = int(cfg.get("island.screen", 0) or 0)
        return screens[i] if 0 <= i < len(screens) else QtGui.QGuiApplication.primaryScreen()

    def set_placement(self, edge: str | None = None, pos_frac: float | None = None, screen_name: str | None = None):
        """从设置界面即时切换显示器、停靠边或沿边位置。"""
        if screen_name is not None:
            cfg.set("island.screen_name", screen_name, save=False)
            screens = QtGui.QGuiApplication.screens()
            if screen_name:
                self.scr = next((s for s in screens if s.name() == screen_name), QtGui.QGuiApplication.primaryScreen())
            else:
                self.scr = QtGui.QGuiApplication.primaryScreen()
            cfg.set("island.screen", screens.index(self.scr) if self.scr in screens else 0, save=False)
        if edge in ("top", "bottom", "left", "right"):
            self.edge = edge
            self.neck_edge = edge
            cfg.set("island.edge", edge, save=False)
            self._place_nav()
        if pos_frac is not None:
            self.pos_frac = clamp(float(pos_frac), 0.0, 1.0)
            cfg.set("island.pos", round(self.pos_frac, 4), save=False)
        cfg.save()
        self.mode = "anchored"
        self.compact.edge = self.edge
        if not self.expanded:
            cw, ch = self.target_size()
            self.sw.snap(cw)
            self.sh.snap(ch)
        self._update_geometry(force=True)
        self._kick()

    def _screen_removed(self, screen):
        if screen == self.scr:
            self.scr = QtGui.QGuiApplication.primaryScreen()
            if self.mode == "drag":
                QtWidgets.QApplication.restoreOverrideCursor()
            self.mode = "anchored"
            self.drips.clear()
            self._update_geometry(force=True)
            self._kick()

    def _screen(self) -> QtGui.QScreen:
        """取仍然有效的屏幕对象：显示器重排 / 休眠唤醒 / 改缩放后，缓存的 QScreen 会被销毁。"""
        try:
            self.scr.availableGeometry()
            return self.scr
        except RuntimeError:
            self.scr = self._pick_screen()
            _hlog("屏幕对象已失效，重新绑定：%s" % (self.scr.name() if self.scr else "None"))
            return self.scr

    def _avail(self) -> QtCore.QRectF:
        return QtCore.QRectF(self._screen().availableGeometry())

    def _line(self, edge: str, R: QtCore.QRectF | None = None) -> float:
        R = R or self._avail()
        return {"top": R.top(), "bottom": R.bottom() + 1, "left": R.left(), "right": R.right() + 1}[edge]

    def _along_range(self, edge: str, w: float, h: float) -> tuple[float, float]:
        R = self._avail()
        if edge in ("top", "bottom"):
            half = w / 2 + FILLET + EDGE_MARGIN
            return R.left() + half, R.right() + 1 - half
        half = h / 2 + FILLET + EDGE_MARGIN
        return R.top() + half, R.bottom() + 1 - half

    def _anchor_along(self, w: float, h: float) -> float:
        R = self._avail()
        if self.edge in ("top", "bottom"):
            a = R.left() + self.pos_frac * R.width()
        else:
            a = R.top() + self.pos_frac * R.height()
        lo, hi = self._along_range(self.edge, w, h)
        return clamp(a, lo, hi) if lo <= hi else (lo + hi) / 2

    def _center_on_edge(self, edge: str, along: float, gap: float, w: float, h: float) -> QtCore.QPointF:
        line = self._line(edge)
        if edge == "top":
            return QtCore.QPointF(along, line + gap + h / 2)
        if edge == "bottom":
            return QtCore.QPointF(along, line - gap - h / 2)
        if edge == "left":
            return QtCore.QPointF(line + gap + w / 2, along)
        return QtCore.QPointF(line - gap - w / 2, along)

    def _place_initial(self):
        self._update_geometry(force=True)

    # ================================================================ 展开 / 收起
    def expanded_size(self) -> tuple[float, float]:
        """打开时的尺寸（按上次停留的页面的高度）。"""
        pg = self.pages[self.stack.currentIndex()]
        return EXP_W, PAD - 2 + NAV_H + 8 + pg.preferred_height() + PAD

    def target_size(self) -> tuple[float, float]:
        if self.expanded:
            return self.expanded_size()
        if self.edge_strip and self.mode != "drag":
            if self.edge in ("top", "bottom"):
                return STRIP_LENGTH, STRIP_DEPTH
            return STRIP_DEPTH, STRIP_LENGTH
        self.compact.edge = self.edge if self.mode != "drag" else "top"
        w, h = self.compact.size_hint()
        s = clamp(float(cfg.get("island.scale") or 1.0), 0.7, 1.5)
        return w * s, h * s

    @property
    def shape(self) -> str:
        return cfg.get("island.shape", "capsule") or "capsule"

    @property
    def shape_t(self) -> float:
        """0 = 胶囊，1 = 刘海；形状切换过程中取两者之间的插值。"""
        mix = getattr(self, "shape_mix", None)
        return clamp(mix.x, 0.0, 1.0) if mix is not None else (1.0 if self.shape == "notch" else 0.0)

    def _anchored_gap(self, strip: bool = False) -> float:
        """悬浮胶囊与屏幕边缘留 8px 间距；刘海与贴边细线贴紧屏幕边。"""
        if strip:
            return 0.0
        return 8.0 * (1.0 - self.shape_t)

    def set_shape(self, shape: str):
        cfg.set("island.shape", shape)
        self.shape_mix.to(1.0 if shape == "notch" else 0.0)
        self._geom_t = 0.0
        self._kick()

    def set_scale(self, scale: float):
        cfg.set("island.scale", round(clamp(float(scale), 0.7, 1.5), 2))
        self._kick()

    @property
    def edge_strip(self) -> bool:
        return bool(cfg.get("island.edge_strip", False))

    def set_edge_strip(self, enabled: bool):
        cfg.set("island.edge_strip", enabled)
        self.poke.snap(0)
        self._kick()

    def expand(self, page: str | None = None):
        if self.mode != "anchored" or self._fs_hidden:
            _hlog("expand 被拒 mode=%s fs_hidden=%s" % (self.mode, self._fs_hidden))
            return
        if not self.expanded:
            # 打开时停留在上次收起前的页面（热键 / 托盘等指定了页面的除外）
            self.show_page(page or self._page_key)
        elif page:
            self.show_page(page)
        if not self.expanded:
            if not self.edge_strip and self.hover_anim.x > 0.001:
                hv = self.hover_anim.x
                if self.edge in ("top", "bottom"):
                    self.sw.x *= 1.0 + 0.075 * hv
                    self.sh.x *= 1.0 + 0.11 * hv
                else:
                    self.sw.x *= 1.0 + 0.11 * hv
                    self.sh.x *= 1.0 + 0.075 * hv
            self.hover_anim.snap(0.0)
            self._hover_on = False
            self._hover_since = None
            self._out_since = None
            self.expanded = True
            self.compact_a.to(0, 280, 1.0)
            self.poke.snap(0.0)                       # 展开时清掉按压形变
            w, h = self.target_size()
            self.sw.to(w, 165, 0.80)
            self.sh.to(h, 150, 0.80)
            self.content_a.snap(0)
            tw, th = self.target_size()
            self.content.setGeometry(self._content_rect(tw, th))   # 先隐藏，形状长大后再显示
            if self.passthrough():
                self._apply_passthrough()
            self._defer_show(self.pages[self.stack.currentIndex()])
            self.expanded_changed.emit(True)
        self._kick()

    def collapse(self):
        if not self.expanded or self.pinned():     # 图钉：保持展开
            if self.expanded and self.pinned():
                _hlog("collapse 被拒：常驻展开(pinned)")
            return
        self._hint.hide_text()                    # 面板收起，挂在图标上的名称提示也要消失
        self._navtip_t.stop()
        self._navtip_label = ""
        self.expanded = False
        self._hover_since = None
        self._out_since = None
        self._press = None
        self.content_a.snap(0)
        self.content.hide()                   # 立即隐藏内容，玻璃形状再缓冲收回胶囊
        self.veil.hide()
        self.release_focus()
        if self.passthrough():
            self._apply_passthrough()
        self.locks.discard("pin")
        self.pages[self.stack.currentIndex()].on_hide()
        if cfg.get("island.last_tab") != self._page_key:
            cfg.set("island.last_tab", self._page_key)          # 下次（包括重启后）打开仍是这一页
        cw, ch = self.target_size()
        self.sw.to(cw, 200, 0.86)
        self.sh.to(ch, 200, 0.86)
        self.compact_a.to(1, 240, 1.0)
        self.expanded_changed.emit(False)
        self._kick()

    def toggle(self, page: str | None = None):
        if page and page not in self.nav.keys():
            return
        if self.expanded and (page is None or page == self._page_key):
            if self.pinned():
                self.set_pinned(False)
            self.collapse()
        else:
            self.expand(page)
            self.locks.add("pin")

    # ---------------- 导航栏顺序 ----------------
    def page_order(self) -> list[str]:
        """当前标签顺序：配置里有的按配置，新增页面排在后面；主页始终第一个。"""
        keys = [pg.key for pg in self.pages]
        order = [str(k) for k in (cfg.get("island.tab_order") or []) if str(k) in keys]
        order += [k for k in keys if k not in order]
        if "home" in order:
            order.remove("home")
            order.insert(0, "home")
        return order

    def _nav_items(self):
        hidden = cfg.get("island.hidden_pages") or []
        by_key = {pg.key: pg for pg in self.pages}
        return [(k, by_key[k].glyph, by_key[k].title) for k in self.page_order()
                if k in by_key and (k == "home" or k not in hidden)]

    def set_page_order(self, keys):
        clean = [str(k) for k in (keys or [])]
        cfg.set("island.tab_order", clean)
        self.refresh_pages()

    def reset_page_order(self):
        cfg.set("island.tab_order", [pg.key for pg in self.pages])
        self.refresh_pages()

    def refresh_pages(self):
        items = self._nav_items()
        current = self._page_key if any(key == self._page_key for key, _, _ in items) else "home"
        self.nav.set_items(items, current)
        self.show_page(current)

    def interaction_state(self) -> str:
        """统一窗口状态：退出中 / 全屏隐藏 / 拖动中 / 鼠标穿透 / 展开 / 收起。"""
        if getattr(self, "_exiting", False):
            return "exiting"
        if self._fs_hidden:
            return "fullscreen_hidden"
        if self.mode == "drag":
            return "dragging"
        if self.mode == "snap":
            return "snapping"
        if self.passthrough() and not self.expanded:
            return "passthrough"
        return "expanded" if self.expanded else "collapsed"

    def show_page(self, key: str):
        keys = self.nav.keys()
        if key not in keys:
            return
        old = self.stack.currentIndex()
        i = self.stack.indexOf(self.page_by_key[key])
        self._page_key = key
        self.nav.set_current(key)
        if i != old:
            if self.expanded:
                self.pages[old].on_hide()
            self.stack.setCurrentIndex(i)
            if self.expanded:
                self._defer_show(self.pages[i])
        if self.expanded:
            w, h = self.target_size()
            size_changed = (abs(self.sw.x - w) > 0.5 or abs(self.sh.x - h) > 0.5
                            or abs(self.sh.target - h) > 0.5)
            self.sw.snap(w)
            if abs(self.sh.x - h) <= 0.5:
                self.sh.snap(h)
            else:
                # 切换不同高度的页面时，外壳高度用短促柔和的无回弹阻尼过渡，
                # 短页面 → 长页面像抽屉一样平滑展开，避免整块面板瞬间跳高。
                self.sh.to(h, 420, 0.96)
            if size_changed:
                self._paint_dirty = True
                # 新页面先按最终高度完成布局，再随外壳高度用遮罩渐进露出，
                # 避免首帧在旧高度里被挤压一次再跳到新高度。
                self._update_geometry(repaint=True)
        self._kick()

    def _defer_show(self, pg):
        """页面数据刷新放到本轮事件处理完之后执行，先把新页画出来。"""
        def go():
            if not (self.expanded and self.pages[self.stack.currentIndex()] is pg):
                return
            pg.on_show()
            # 懒加载页面在 on_show 里才真正构建，真实高度可能和声明的不一样：同步一次。
            self.page_size_changed()
        QtCore.QTimer.singleShot(0, go)

    def page_size_changed(self):
        """页面内容高度变化时由页面调用。"""
        if self.expanded:
            w, h = self.target_size()
            if abs(self.sh.target - h) <= 0.5 and not self.sh.rest:
                return                       # 展开/收起动画进行中且目标未变，不要打断弹簧
            if self.sh.rest and abs(self.sh.x - h) <= 0.5 and abs(self.sh.v) <= 0.5:
                return
            if not self.sh.rest:
                # 懒加载页在展开途中才确定真实高度：平滑改目标，不把展开动画一刀切断
                self.sh.to(h, 520, 1.0)
            else:
                # 已完全展开时的页面高度变化（切页后的懒加载同步、列表项增减）直接到位，
                # 避免每次数据变化都触发一轮 300ms 的整窗重绘
                self.sh.snap(h)
                self._paint_dirty = True
            self._kick()

    def activity(self, act: dict, duration: float = 2.4):
        self.compact.show_activity(act, duration)
        self._kick()

    def _set_content_opacity(self, a: float):
        """不再使用 QGraphicsOpacityEffect：在透明分层窗口里，带效果的子控件会单独重绘，
        偶尔出现"有内容、没有玻璃底"的帧。内容改为：形状长到约 70% 后直接显示（被形状裁剪），收起时立即隐藏。"""
        return

    # ================================================================ 拖动
    def begin_drag(self, gpos: QtCore.QPoint | None = None):
        if self.mode == "drag" or self.passthrough():
            return
        self.clear_hint()               # 拖动时把所有气泡收掉，别跟着鼠标飘
        gpos = QtCore.QPointF(gpos or QtGui.QCursor.pos())
        c = self.body.center() + QtCore.QPointF(self._win_origin)
        if self.expanded:
            self.expanded = False
            self.content_a.snap(0)
            self._set_content_opacity(0)
            self.content.hide()
            self.release_focus()
            self.locks.discard("pin")
            self.pages[self.stack.currentIndex()].on_hide()
            self.expanded_changed.emit(False)
            # 收成胶囊，中心向鼠标靠拢
            c = QtCore.QPointF(gpos)
        self.compact_a.to(1, 500, 1.0)
        cw, ch = self.compact.size_hint()
        self.sw.to(cw, 300, 0.55)
        self.sh.to(ch, 300, 0.55)
        self.mode = "drag"
        self.fx.snap(c.x())
        self.fy.snap(c.y())
        self.drag_off = c - gpos
        if not (self.body.contains(QtCore.QPointF(gpos) - QtCore.QPointF(self._win_origin))):
            self.drag_off = QtCore.QPointF(0, 0)
        QtWidgets.QApplication.setOverrideCursor(Qt.CursorShape.ClosedHandCursor)
        self._kick()

    def _drag_target(self):
        cursor = QtGui.QCursor.pos()
        target = QtCore.QPointF(cursor) + self.drag_off
        screen = QtGui.QGuiApplication.screenAt(cursor)
        if screen and screen != self.scr:
            self.scr = screen
            self.neck_edge = None
            self.neck_s.snap(0)
            self.drips.clear()
            # 不让弹簧穿过不同 DPI 的屏幕之间没有逻辑坐标的区域。
            self.fx.snap(target.x())
            self.fy.snap(target.y())
        return target

    def _end_drag(self):
        QtWidgets.QApplication.restoreOverrideCursor()
        c = self._drag_target()
        R = self._avail()
        w, h = self.sw.target, self.sh.target
        body = QtCore.QRectF(c.x() - w / 2, c.y() - h / 2, w, h)
        gaps = {
            "top": body.top() - R.top(),
            "bottom": R.bottom() + 1 - body.bottom(),
            "left": body.left() - R.left(),
            "right": R.right() + 1 - body.right(),
        }
        # 横向的边更"吸"一点（胶囊横放时贴左右边比较少见）
        weights = {"top": 1.0, "bottom": 1.0, "left": 1.35, "right": 1.35}
        edge = min(gaps, key=lambda k: gaps[k] * weights[k])
        self.edge = edge
        horiz = edge in ("top", "bottom")
        along0 = c.x() if horiz else c.y()
        v_along = self.fx.v if horiz else self.fy.v
        # 速度投影：朝边缘运动 => gap 减小
        v_toward = (-self.fy.v if edge == "top" else self.fy.v if edge == "bottom"
                    else -self.fx.v if edge == "left" else self.fx.v)
        self.along.snap(along0)
        self.along.v = v_along
        lo, hi = self._along_range(edge, w, h)
        self.along.to(clamp(along0, lo, hi), 240, 0.74)
        self.gap.snap(max(-4.0, gaps[edge]))
        self.gap.v = -v_toward
        self.gap.to(0.0 if self.edge_strip else self._anchored_gap(strip=False), 300, 0.38)
        self._end_drag_state_cleanup()
        self.mode = "snap"
        if self.neck_edge and self.neck_edge != edge:
            self._break_neck()
        self._kick()

    def _end_drag_state_cleanup(self):
        """拖动结束 / 被打断：清掉按压、双击计时和提示，避免误触按钮或残留状态。"""
        self._press = None
        if hasattr(self, "_click_timer"):
            self._click_timer.stop()
        self.clear_hint()

    def _break_neck(self):
        if not self.neck_edge:
            return
        e = self.neck_edge
        horiz = e in ("top", "bottom")
        c = self.body.center() + QtCore.QPointF(self._win_origin)
        s = Spring(7.5, 160, 0.45, 0.05)
        s.to(0)
        self.drips.append({"edge": e, "line": self._line(e), "c": c.x() if horiz else c.y(), "r": s})
        self.neck_edge = None
        self.neck_s.snap(0)

    # ================================================================ 每帧
    def _set_frame_interval(self, interval: int) -> None:
        # 活跃 QTimer 即使设置相同间隔也会重启；只在切换帧率时调整。
        if self.timer.interval() != interval:
            self.timer.setInterval(interval)

    def _active_ms(self) -> int:
        fps = clamp(float(cfg.get("island.fps_active", 60) or 60), 15.0, 144.0)
        return max(4, round(1000.0 / fps))

    def _idle_ms(self) -> int:
        fps = clamp(float(cfg.get("island.fps_idle", 24) or 24), 5.0, 60.0)
        return max(15, round(1000.0 / fps))

    def _media_ms(self) -> int:
        """仅因播放 / 字幕 / 提醒而需要重绘时的帧率（默认 30，够顺且省一半 CPU）。"""
        fps = clamp(float(cfg.get("island.fps_media", 30) or 30), 5.0, 144.0)
        return max(8, round(1000.0 / fps))

    def retune_fps(self):
        """设置页改帧率后立即生效。"""
        if self.timer.isActive():
            self._set_frame_interval(self._frame_ms())
        self._paint_dirty = True

    def _frame_ms(self) -> int:
        if self._wants_active_fps():
            return self._active_ms()
        if self.compact.busy():
            return self._media_ms()
        return self._idle_ms()

    def _wants_active_fps(self) -> bool:
        if self.expanded or self.mode != "anchored":
            return True
        if self._hover_on or abs(self.hover_anim.x) > 0.01 or abs(self.poke.x) > 0.01:
            return True
        if self.drips or self._bd_prev is not None:
            return True
        for s in (self.sw, self.sh, self.content_a, self.compact_a, self.neck_s):
            if not s.rest:
                return True
        return False

    def _size_target(self) -> tuple[float, float]:
        """收起态的尺寸提示：内含字体度量，0.15s 内复用上次结果。"""
        if self.expanded or self.mode != "anchored":
            return self.target_size()
        now = time.perf_counter()
        if self._size_hint is None or now - self._size_t >= 0.15:
            self._size_hint = self.target_size()
            self._size_t = now
        return self._size_hint

    def _on_idle_wake(self):
        self._kick()

    def _kick(self):
        self._wake_timer.stop()
        self._paint_dirty = True
        if not self.timer.isActive():
            self._set_frame_interval(self._active_ms())
            self._last = time.perf_counter()
            self.timer.start()
        elif self.mode != "anchored" or not (self.sw.rest and self.sh.rest and self.poke.rest and self.hover_anim.rest):
            # 从空闲态进入展开、拖动、悬停缓冲或按压时，立即恢复活跃帧率。
            self._set_frame_interval(self._active_ms())

    def _needs_frames(self) -> bool:
        if self.mode != "anchored" or self.drips or self._bd_prev is not None:
            return True
        for s in (self.sw, self.sh, self.content_a, self.compact_a, self.neck_s, self.hover_anim,
                  self.shape_mix):
            if not s.rest:
                return True
        if not self.expanded and self.compact_a.x > 0.01 and self.compact.needs_frame():
            return True
        return False

    def _schedule_idle_wake(self):
        """帧定时器停止后，安排下一次确实需要重绘的唤醒（小形象眨眼 / 时钟整秒）。"""
        if self.mode != "anchored" or self.expanded or self._fs_hidden:
            return
        delay = self.compact.next_wake_delay() if self.compact_a.x > 0.01 else 1.0
        if delay <= 0.001:
            self._kick()
        else:
            self._wake_timer.start(max(15, int(delay * 1000)))

    def _tick(self):
        now = time.perf_counter()
        dt = min(1 / 30, max(1 / 240, now - self._last))
        self._last = now

        if self.mode == "drag":
            if not (user32.GetAsyncKeyState(0x01) & 0x8000):
                self._end_drag()
            else:
                cp = self._drag_target()
                self.fx.to(cp.x())
                self.fy.to(cp.y())
        if not self.expanded:
            cw, ch = self._size_target()
            if abs(self.sw.target - cw) > 0.5 or abs(self.sh.target - ch) > 0.5:
                if self.content_a.x < 0.12:
                    self.sw.to(cw, 220, 0.88)
                    self.sh.to(ch, 220, 0.88)
                    if self.compact_a.target < 1:
                        self.compact_a.to(1, 240, 1.0)
        else:
            w, h = self.target_size()
            # 形状长大到 78% 时开始淡出玻璃面纱、显露内容，形成顺滑的过渡感
            if self.sh.x >= h * 0.78 and self.sw.x >= w * 0.78 and self.content_a.target < 1:
                self.content_a.snap(0)
                self.content_a.to(1, 180, 1.0)
                tw, th = self.target_size()
                self.content.setGeometry(self._content_rect(tw, th, self.body))
                self.content.show()
                self.veil.setGeometry(self.content.geometry())
                self.veil.alpha = 1.0
                self.veil.show()
                self.veil.raise_()

        for s in (self.sw, self.sh, self.fx, self.fy, self.along, self.gap, self.neck_s,
                  self.content_a, self.compact_a, self.poke, self.hover_anim, self.shape_mix):
            s.step(dt)
        if abs(self.poke.x) > 0.01 or self.poke.target:
            if self._poke_sm.isNull():
                self._poke_sm = QtCore.QPointF(self._poke_pt)
            self._poke_sm += (self._poke_pt - self._poke_sm) * 0.3
        if self.expanded:
            # 展开态：越过目标后不再回落到目标以下（保留过冲回弹，但不会比内容小）
            for sp, key in ((self.sw, "w"), (self.sh, "h")):
                if self._floor_t.get(key) != sp.target:
                    self._floor_t[key] = sp.target
                    self._floor_on[key] = sp.x >= sp.target
                if sp.x >= sp.target:
                    self._floor_on[key] = True
                elif self._floor_on.get(key):
                    sp.x, sp.v = sp.target, 0.0
        for d in self.drips:
            d["r"].step(dt)
        self.drips = [d for d in self.drips if not (d["r"].rest or d["r"].x < 0.3 and d["r"].v < 0)]

        if self.mode == "snap" and self.along.rest and self.gap.rest:
            self.mode = "anchored"
            self._place_nav()
            if self.pinned():
                QtCore.QTimer.singleShot(80, self.expand)
            R = self._avail()
            horiz = self.edge in ("top", "bottom")
            self.pos_frac = clamp(((self.along.x - R.left()) / R.width()) if horiz
                                  else ((self.along.x - R.top()) / R.height()), 0, 1)
            cfg.set("island.edge", self.edge, save=False)
            cfg.set("island.pos", round(self.pos_frac, 4), save=False)
            screens = QtGui.QGuiApplication.screens()
            cfg.set("island.screen_name", self.scr.name(), save=False)
            cfg.set("island.screen", screens.index(self.scr) if self.scr in screens else 0)
            self.neck_edge = self.edge
            self.neck_s.to(1)

        # 收起时：内容淡出完成后隐藏
        if not self.expanded and self.content.isVisible() and self.content_a.x < 0.05:
            self.content.hide()
            self._set_content_opacity(0)
        if self.veil.isVisible():
            a = clamp(1.0 - self.content_a.x, 0.0, 1.0)
            if a <= 0.01 or not self.content.isVisible():
                self.veil.hide()
            else:
                self.veil.alpha = a
                if self.veil.geometry() != self.content.geometry():
                    self.veil.setGeometry(self.content.geometry())
                self.veil.update()

        settled = (self.mode == "anchored" and self.sw.rest and self.sh.rest
                   and self.poke.rest and self.hover_anim.rest and not self._hover_on
                   and not self.drips and self._bd_prev is None
                   and self.content_a.rest and self.compact_a.rest and self.neck_s.rest
                   and self.shape_mix.rest)
        repaint = bool(self._paint_dirty or not settled)
        if not self.expanded and self.compact_a.x > 0.01 and self.compact.needs_frame():
            repaint = True
        # 几何只在形状 / 位置真的可能变化时重算：背景交叉淡入期间只需要重绘，不必重算轮廓
        shape_moving = (self.mode != "anchored" or self.expanded or not (self.sw.rest and self.sh.rest)
                        or not self.poke.rest or not self.hover_anim.rest or bool(self.drips)
                        or not self.shape_mix.rest or abs(self.sw.target - self.sw.x) > 0.4
                        or abs(self.sh.target - self.sh.x) > 0.4)
        wave_on = (self.mode == "anchored" and not self.expanded
                   and self.compact.mode() == "media" and self.compact.playing())
        geom_due = shape_moving or wave_on or (not settled and now - self._geom_t >= 0.25)
        if repaint and geom_due:
            self._geom_t = now
            self._update_geometry(repaint=True)
        elif repaint:
            self.update()
        if repaint:
            self._paint_dirty = False
        if not self._needs_frames() and self.mode == "anchored":
            self.timer.stop()
            self._set_frame_interval(self._active_ms())
            self._schedule_idle_wake()
        elif self.mode == "anchored" and self.sw.rest and self.sh.rest and self.poke.rest and self.hover_anim.rest and not self.expanded:
            # 收起空闲：默认 24fps；仅播放 / 字幕时 30fps；悬停 / 展开 / 拖动才回到活跃帧率
            self._set_frame_interval(self._frame_ms())
        else:
            self._set_frame_interval(self._active_ms())

    # ================================================================ 形状计算
    def _nearest_edge(self, body: QtCore.QRectF) -> tuple[str, float]:
        R = self._avail()
        gaps = {
            "top": body.top() - R.top(),
            "bottom": R.bottom() + 1 - body.bottom(),
            "left": body.left() - R.left(),
            "right": R.right() + 1 - body.right(),
        }
        e = min(gaps, key=gaps.get)
        return e, gaps[e]

    @staticmethod
    def _gap_to(edge: str, body: QtCore.QRectF, line: float) -> float:
        return {"top": body.top() - line, "bottom": line - body.bottom(),
                "left": body.left() - line, "right": line - body.right()}[edge]

    def _update_geometry(self, force: bool = False, repaint: bool = True):
        strip = self.edge_strip and self.mode == "anchored" and not self.expanded
        w = max(STRIP_DEPTH if self.edge_strip else 40.0, self.sw.x)
        h = max(STRIP_DEPTH if self.edge_strip else 24.0, self.sh.x)
        vx = vy = 0.0
        squash = 0.0
        if self.mode == "anchored":
            pk = clamp(self.poke.x, -0.5, 1.2)
            if abs(pk) > 0.002 and not self.expanded and not strip:
                # 可穿透时被鼠标"按住"：整颗水滴朝屏幕边压扁、略微变宽，松开后带回弹
                if self.edge in ("top", "bottom"):
                    h, w = h * (1 - 0.16 * pk), w * (1 + 0.05 * pk)
                else:
                    w, h = w * (1 - 0.16 * pk), h * (1 + 0.05 * pk)
            if not self.expanded and not strip and self.hover_anim.x > 0.001:
                # 鼠标滑入缓冲：在等待展开前先柔顺膨大（水滴蓄势感），配合流光自然衔接展开
                hv = self.hover_anim.x
                if self.edge in ("top", "bottom"):
                    w *= 1.0 + 0.075 * hv
                    h *= 1.0 + 0.11 * hv
                else:
                    w *= 1.0 + 0.11 * hv
                    h *= 1.0 + 0.075 * hv
            a = self._anchor_along(w, h)
            c = self._center_on_edge(self.edge, a, self._anchored_gap(strip), w, h)
            if strip and self.edge == "bottom":
                c.setY(c.y() - 1)
            elif strip and self.edge == "right":
                c.setX(c.x() - 1)
            self.neck_edge = self.edge if (self.shape_t > 0.6 and not strip) else None
        elif self.mode == "snap":
            g = self.gap.x
            if g < 0:                       # 冲过边缘 -> 挤压
                squash = -g
                g = 0.0
            horiz = self.edge in ("top", "bottom")
            if horiz:
                h2 = max(h * 0.62, h - squash)
                w = w + squash * 1.1
                h = h2
            else:
                w2 = max(w * 0.62, w - squash)
                h = h + squash * 1.1
                w = w2
            c = self._center_on_edge(self.edge, self.along.x, g, w, h)
            va, vg = self.along.v, self.gap.v
            vx, vy = {"top": (va, vg), "bottom": (va, -vg), "left": (vg, va), "right": (-vg, va)}[self.edge]
            if self.neck_edge is None and g < JOIN:
                self.neck_edge = self.edge
                self.neck_s.snap(0)
                self.neck_s.to(1, 520, 1.0)
        else:  # drag
            c = QtCore.QPointF(self.fx.x, self.fy.x)
            vx, vy = self.fx.v, self.fy.v
        body = QtCore.QRectF(c.x() - w / 2, c.y() - h / 2, w, h)

        if self.mode == "drag":
            if self.neck_edge:
                gn = self._gap_to(self.neck_edge, body, self._line(self.neck_edge))
                if gn > BREAK:
                    self._break_neck()
            if not self.neck_edge:
                e, g = self._nearest_edge(body)
                if g < JOIN:
                    self.neck_edge = e
                    self.neck_s.snap(0)
                    self.neck_s.to(1, 520, 1.0)

        # ---- 窗口尺寸与位置：收起静止时缩小分层窗口以大幅减少显存/内存；展开与拖动时用完整画布 ----
        sg = self._screen().geometry()
        compact_settled = (self.mode == "anchored" and not self.expanded and self.sw.rest and self.sh.rest
                           and not self._hover_on and self.hover_anim.rest and self.hover_anim.x < 0.01
                           and self.content_a.x < 0.01 and not self.content.isVisible() and not self.drips)
        if compact_settled:
            win_w = min(WIN_W, max(120 if self.edge in ("left", "right") else 240, math.ceil(w) + 84))
            win_h = min(WIN_H, max(88, math.ceil(h) + 64))
        else:
            win_w, win_h = WIN_W, WIN_H
        full_refresh = False
        if self.width() != win_w or self.height() != win_h:
            if (win_w < self.width() or win_h < self.height()) and self.isVisible():
                # 窗口要缩小：先把即将被裁掉的那一圈（当前窗口内、新窗口外）整块刷成透明，
                # 否则那一圈桌面会保留上一帧的玻璃 / 阴影像素 —— 拖动、吸附结束时看到的"残影"。
                cur = self.rect()
                keep = QtCore.QRect(0, 0, win_w, win_h)
                self._wipe = QtGui.QRegion(cur).subtracted(QtGui.QRegion(keep))
                self.repaint()
                self._wipe = None
            self.resize(win_w, win_h)
            force = True
            full_refresh = True
        if self.mode == "anchored":
            # 吸附时窗口贴住吸附边、位置固定：展开 / 收起 / 切页都不移动窗口
            # （移动分层窗口与重绘不是原子操作，会出现内容错位、没有玻璃底的帧）
            R = self._avail()
            line = self._line(self.edge)
            if self.edge in ("top", "bottom"):
                a = R.left() + self.pos_frac * R.width()
                cx_, cy_ = a, (line - 4 + win_h / 2) if self.edge == "top" else (line + 4 - win_h / 2)
            else:
                a = R.top() + self.pos_frac * R.height()
                cx_, cy_ = ((line - 4 + win_w / 2) if self.edge == "left" else (line + 4 - win_w / 2)), a
            wx = int(clamp(round(cx_ - win_w / 2), sg.left(), sg.right() + 1 - win_w))
            wy = int(clamp(round(cy_ - win_h / 2), sg.top(), sg.bottom() + 1 - win_h))
        else:
            wx = int(clamp(round(c.x() - win_w / 2), sg.left(), sg.right() + 1 - win_w))
            wy = int(clamp(round(c.y() - win_h / 2), sg.top(), sg.bottom() + 1 - win_h))
        origin = QtCore.QPoint(wx, wy)
        if origin != self._win_origin or force:
            self._win_origin = origin
            self.move(origin)
            full_refresh = True
        off = QtCore.QPointF(-wx, -wy)
        lbody = body.translated(off)

        # ---- 半径 ----
        # 两种形状各自的端点值，按 shape_t 插值：切换时圆角与间距同步渐变，不再单帧突跳。
        st = self.shape_t
        big = self.expanded or h > 60
        cap = lerp(26.0 if big else 30.0, 13.0 if big else 7.5, st)
        fillet = lerp(FILLET, 6.5 if not self.expanded else 9.0, st)
        base_r = min(h / 2, w / 2, cap)
        if self.expanded or h > 60:
            base_r = min(cap, h / 2, w / 2)
        t_now = time.perf_counter() - self._t0
        if self.mode == "anchored" and not self.expanded:
            fillet *= 1.0 + 0.07 * math.sin(t_now * 1.7)            # 常态：圆角轻微"呼吸"
        fillet += min(12.0, (abs(self.sw.v) + abs(self.sh.v)) * 0.012)   # 形变越快，液面拉得越开

        path = QtGui.QPainterPath()
        neck = None
        gap_n = 0.0
        if self.neck_edge and not strip:
            ne = self.neck_edge
            line = self._line(ne)
            gap_n = max(0.0, self._gap_to(ne, body, line))
            t = clamp(gap_n / BREAK, 0, 1)
            corner_r = base_r * smooth(t * 1.8)
            corner_r = lerp(base_r, corner_r, self.neck_s.x)
            radii = tuple(corner_r if flag else base_r for flag in edge_corners(ne))
            horiz = ne in ("top", "bottom")
            along_c = body.center().x() if horiz else body.center().y()
            length = w if horiz else h
            lline = line + (-wy if horiz else -wx)
            neck = neck_path(ne, lline, along_c + (-wx if horiz else -wy), length, gap_n, t,
                             self.neck_s.x, fillet, corner_r)
        else:
            radii = (base_r,) * 4

        speed = math.hypot(vx, vy)
        playing_wave = (self.mode == "anchored" and not strip and not self.expanded and self.compact.mode() == "media"
                        and self.compact.playing())
        poking = self.mode == "anchored" and not strip and abs(self.poke.x) > 0.01
        if speed > 30 or playing_wave or poking:
            pts = body_points(lbody, radii, 4.0)
            wave = None
            poke_params = None
            if poking:
                # 按压：沿"远离屏幕边"的方向整体位移（不是沿中心放射方向），外侧半边（含两端圆角）都参与
                ppt = self._poke_sm - QtCore.QPointF(wx, wy)
                amp = clamp(self.poke.x, -0.6, 1.2) * 8.0
                farv = {"top": (0, 1), "bottom": (0, -1), "left": (1, 0), "right": (-1, 0)}[self.edge]
                horiz = farv[0] == 0
                c_u = lbody.center().x() if horiz else lbody.center().y()
                half = max(20.0, (lbody.width() if horiz else lbody.height()) / 2)
                depth = lbody.height() if horiz else lbody.width()
                u0 = clamp((ppt.x() if horiz else ppt.y()), c_u - half, c_u + half)
                sig = half * 0.5
                near_line = {"top": lbody.top(), "bottom": lbody.bottom(), "left": lbody.left(), "right": lbody.right()}[self.edge]
                poke_params = (amp, farv, horiz, u0, sig, near_line, depth)
            else:
                poke_params = None
            if playing_wave:
                pk = clamp(self.peak_fn() * 1.5, 0, 1)
                far = {"top": (0, 1), "bottom": (0, -1), "left": (1, 0), "right": (-1, 0)}[self.edge]
                tt = t_now

                prev = wave

                def wave(px, py, nx, ny, pk=pk, far=far, tt=tt, prev=prev):
                    extra = prev(px, py, nx, ny) if prev else 0.0
                    wgt = max(0.0, nx * far[0] + ny * far[1])
                    if wgt < 0.3:
                        return extra
                    u = px if far[0] == 0 else py
                    return extra + pk * 2.4 * wgt * wgt * math.sin(u * 0.09 - tt * 7.0)
            pts = deform(pts, lbody.center().x(), lbody.center().y(), vx, vy,
                         min(w, h) / 2 + 12, wave)
            if poke_params is not None:
                amp, farv, horiz, u0, sig, near_line, depth = poke_params
                out = []
                for px, py in pts:
                    v = abs((py if horiz else px) - near_line)          # 离屏幕边的距离
                    wgt = clamp((v - depth * 0.3) / (depth * 0.7), 0.0, 1.0)
                    if wgt > 0:
                        d = ((px if horiz else py) - u0) / sig
                        g = math.exp(-0.5 * d * d)
                        disp = amp * wgt * wgt * (-g + 0.35 * (1.0 - g))   # 光标处凹进，其余略鼓（体积守恒）
                        px += farv[0] * disp
                        py += farv[1] * disp
                    out.append((px, py))
                pts = out
            body_p = poly_path(pts)
        else:
            body_p = body_path(lbody, radii)
        path = body_p
        depth = h if self.edge in ("top", "bottom") else w
        if (self.mode == "anchored" and self.neck_edge == self.edge and gap_n < 1e-6
                and self.neck_s.rest and abs(self.neck_s.x - 1) < 1e-6
                and speed <= 30 and not playing_wave and not poking
                and depth >= base_r + fillet):
            path = anchored_path(lbody, self.edge, fillet, base_r)
        elif neck is not None and not neck.isEmpty():
            path = path.united(neck)
        for d in self.drips:
            e = d["edge"]
            horiz = e in ("top", "bottom")
            lline = d["line"] + (-wy if horiz else -wx)
            dp = drip_path(e, lline, d["c"] + (-wx if horiz else -wy), max(0.0, d["r"].x))
            if not dp.isEmpty():
                path = path.united(dp)
        path.setFillRule(Qt.FillRule.WindingFill)

        # 朴素轮廓（不含波动 / 按压 / 颈部 / 水滴）始终记一份：静态底按它烘焙，
        # 真实轮廓在波动时只需"裁剪 + 贴图"，不必每帧重画毛玻璃与阴影。
        self._plain_path = body_path(lbody, radii)
        self._path_plain = (path is body_p)
        self._anchored_fillet = fillet

        old = self.path.boundingRect().toAlignedRect()
        self.path = path
        self.body = lbody
        new = path.boundingRect().toAlignedRect()
        dirty = old.united(new).adjusted(-16, -16, 16, 16)

        # ---- 内容区 ----
        if self.content.isVisible() and self.expanded:   # 收起淡出时保持原尺寸，不再挤压内容
            tw, th = self.target_size()
            cr = self._content_rect(tw, th, lbody)
            if cr != self.content.geometry():
                self.content.setGeometry(cr)
            vis = lbody.toAlignedRect().intersected(cr).translated(-cr.topLeft())
            # 只在遮罩真正变化时设置：每帧 setMask/clearMask 会让内容单独重绘一遍，出现没有玻璃底的帧
            want = vis if vis.size() != cr.size() else None
            if want != self._mask_rect:
                self._mask_rect = want
                if want is None:
                    self.content.clearMask()
                else:
                    self.content.setMask(QtGui.QRegion(want))

        # ---- 毛玻璃采样（后台线程）：覆盖当前形状 + 目标形状，一次截图够整段展开动画用 ----
        self._request_backdrop()
        if repaint:
            if self.mode != "anchored" or full_refresh:
                # 拖动 / 吸附 / 窗口缩放或位移：轮廓每帧大幅位移，只刷脏矩形容易漏掉液桥、阴影
                # 或旧帧留在窗口内的像素，留在画布里就成了"残影/黏滞"。这些状态整窗刷新即可。
                self.update()
            else:
                self.update(dirty)

    def _content_rect(self, tw, th, lbody: QtCore.QRectF | None = None) -> QtCore.QRect:
        """内容区：贴着吸附边、沿边居中（窗口坐标）。"""
        if lbody is None:
            c = (self._center_on_edge(self.edge, self._anchor_along(tw, th), self._anchored_gap(strip=False), tw, th)
                 - QtCore.QPointF(self._win_origin))
            return QtCore.QRect(round(c.x() - tw / 2), round(c.y() - th / 2), round(tw), round(th))
        cr = QtCore.QRect(round(lbody.center().x() - tw / 2), round(lbody.top()), round(tw), round(th))
        if self.edge == "bottom" and self.mode == "anchored":
            cr.moveBottom(round(lbody.bottom()))
        return cr

    def _place_nav(self):
        """吸附在屏幕底边时，导航栏放到面板最下方（靠近吸附边），其余位置放在最上方。"""
        bottom = self.edge == "bottom"
        if bottom == self._nav_bottom:
            return
        self._nav_bottom = bottom
        lay = self._content_lay
        lay.removeWidget(self.nav)
        lay.removeWidget(self.stack)
        if bottom:
            lay.setContentsMargins(PAD, PAD, PAD, PAD - 2)
            lay.addWidget(self.stack, 1)
            lay.addWidget(self.nav)
        else:
            lay.setContentsMargins(PAD, PAD - 2, PAD, PAD)
            lay.addWidget(self.nav)
            lay.addWidget(self.stack, 1)

    def glass_enabled(self) -> bool:
        return bool(getattr(self, "_glass_enabled", True))

    def set_glass_enabled(self, on: bool, save: bool = True):
        """毛玻璃总开关：开启时实时采样并模糊身后画面（更美观）；关闭时用轻量半透明底（更省性能）。"""
        on = bool(on)
        changed = on != self.glass_enabled()
        self._glass_enabled = on
        if save:
            cfg.set("island.glass_enabled", on)
        self.backdrop.set_enabled(on)
        if changed:
            self._bd_dirty = True
            self._bd_prev = None
            self._bd_shown = None
            self._chrome_cur = None
            self._chrome_prev = None
            self._chrome_key = None
            self._chrome_geom_key = None
            self._paint_dirty = True
        if on and float(theme.glass_alpha()) > 0.002:
            self.backdrop.start()
            if self.isVisible() and not self._fs_hidden and not self._capture_hidden:
                if not self._bd_refresh_timer.isActive():
                    self._bd_refresh_timer.start()
                self._request_backdrop()
                if changed:
                    self._kick()
        else:
            self._bd_refresh_timer.stop()
            self.backdrop.pause()
            self.update()

    def set_glass_dynamic(self, on: bool, save: bool = True):
        """毛玻璃动态刷新开关：关闭时仅在展开/切页/换形状等布局变化时采样一次。"""
        on = bool(on)
        if save:
            cfg.set("island.glass_dynamic", on)
        if not on:
            self._bd_dirty = True
        if not self.glass_enabled():
            return
        self.backdrop.start()
        if self.isVisible() and not self._fs_hidden and not self._capture_hidden:
            if not self._bd_refresh_timer.isActive():
                self._bd_refresh_timer.start()
            self._request_backdrop()
        if on:
            self._kick()

    def _on_bd_refresh(self):
        """按当前状态刷新采样间隔；不可见或关闭毛玻璃时保持后台线程休眠。"""
        if not self.glass_enabled() or not self.isVisible() or self._fs_hidden or self._capture_hidden:
            self.backdrop.pause()
            return
        self._request_backdrop()

    def _request_backdrop(self):
        if not self.glass_enabled() or float(theme.glass_alpha()) <= 0.002:
            self.backdrop.pause()
            return
        if not self.isVisible() or self._fs_hidden or self._capture_hidden:
            self.backdrop.pause()
            return
        moving = self.mode != "anchored" or not (self.sw.rest and self.sh.rest)
        pad = 40
        if self.mode == "anchored":
            tw, th = self._size_target()
            strip = self.edge_strip and not self.expanded
            tc = self._center_on_edge(self.edge, self._anchor_along(tw, th), self._anchored_gap(strip), tw, th)
            g = QtCore.QRectF(tc.x() - tw / 2, tc.y() - th / 2, tw, th).toAlignedRect()
            if not self.expanded:
                # 只有鼠标已经悬停/预展开时才顺带截取展开尺寸（悬停延迟期间够后台完成，打开第一帧不闪）。
                # 收起静止时只截取岛体自身的小区域，不再每帧都截 540×大面板，空闲开销大幅下降。
                prewarm = bool(self._hover_on or self._hover_since is not None
                               or not self.sw.rest or not self.sh.rest)
                if prewarm:
                    ew, eh = self.expanded_size()
                    ec = self._center_on_edge(self.edge, self._anchor_along(ew, eh), self._anchored_gap(strip=False), ew, eh)
                    g = g.united(QtCore.QRectF(ec.x() - ew / 2, ec.y() - eh / 2, ew, eh).toAlignedRect())
                else:
                    pad = 28
            if not (self.sw.rest and self.sh.rest):
                g = g.united(self.body.toAlignedRect().translated(self._win_origin))
        else:
            g = self.path.boundingRect().toAlignedRect().translated(self._win_origin)
            pad = 90
        g = g.adjusted(-pad, -pad, pad, pad)
        q = 16                            # 对齐网格：区域不随轮廓的细微变化而抖动
        x0, y0 = (g.left() // q) * q, (g.top() // q) * q
        x1, y1 = -((-(g.right() + 1)) // q) * q, -((-(g.bottom() + 1)) // q) * q
        g = QtCore.QRect(x0, y0, x1 - x0, y1 - y0)
        need = self.path.boundingRect().toAlignedRect().translated(self._win_origin).intersected(self._screen().geometry())
        # 背景区域已覆盖时也不再永久 pause：按当前模式维持低帧率刷新，
        # 否则身后的网页/视频变化后毛玻璃仍停在旧画面，观感像一块不透明的死色块。
        dirty = self._bd_dirty
        self._bd_dirty = False
        try:
            dynamic = bool(cfg.get("island.glass_dynamic", True))
        except Exception:  # noqa: BLE001
            dynamic = True
        if not dynamic:
            # 关闭动态刷新：只在区域未覆盖（展开/切页/换形状）时采一帧，采完后台线程自动休眠
            if dirty or not self.backdrop.covers(need):
                self.backdrop.request(self._screen(), g, 60.0, urgent=True, once=True)
            return
        # 设置里的“毛玻璃背景刷新帧率”（默认 8）决定展开态帧率；收起态只盖一小块，
        # 按 0.6 倍折算并夹在 3~6fps，既能跟手又不会长期空转。
        try:
            fps = float(cfg.get("island.blur_fps", 8) or 8)
        except Exception:  # noqa: BLE001
            fps = 8.0
        fps = min(30.0, max(1.0, fps))
        idle_expanded = min(10.0, max(4.0, fps))
        idle_compact = min(6.0, max(3.0, round(fps * 0.6)))
        if moving:
            # 拖动 / 吸附 / 动画期间：模糊底图本来就柔，降频即可跟住观感
            interval = 1 / (18 if self.capture_visible() else 45)
        else:
            if self.expanded:
                # 展开面板大面积盖住内容：背景变化最明显，保持较高刷新率
                interval = 1 / (idle_expanded if self.capture_visible() else min(14.0, idle_expanded * 1.6))
            else:
                # 收起态只覆盖一小块：实测单次采样约 5~11ms，5fps 足够跟手
                interval = 1 / (idle_compact if self.capture_visible() else min(8.0, idle_compact * 1.6))
        self.backdrop.request(self._screen(), g, interval, urgent=not self.backdrop.covers(need))

    def _on_backdrop(self, changed: bool):
        if not self.glass_enabled():
            return
        theme.feed_luminance(self.backdrop.luminance)
        if not changed:
            return
        if self._bd_shown is not None and self._bd_shown[0] is not self.backdrop.state[0]:
            self._bd_prev = self._bd_shown            # 旧背景淡出、新背景淡入
            self._bd_fade_t0 = time.perf_counter()
        self._kick()

    def _on_theme_changed(self):
        self._shadow_key = None
        self._gloss_key = None
        self._tint_key = None
        self._rim_key = None
        self._chrome_key = None
        self._chrome_geom_key = None
        self._chrome_prev = None
        self._paint_dirty = True
        if self.glass_enabled() and float(theme.glass_alpha()) > 0.002:
            if self.isVisible() and not self._fs_hidden and not self._capture_hidden:
                self.backdrop.start()
                if not self._bd_refresh_timer.isActive():
                    self._bd_refresh_timer.start()
                self._request_backdrop()
        else:
            self._bd_refresh_timer.stop()
            self.backdrop.pause()
        self.update()

    # ---------------------------------------------------------------- 静态底缓存
    CHROME_PAD = 14          # 位图四周留白：够放阴影与轮廓描边

    def _chrome_geom(self) -> tuple:
        bb = self.body
        # 贴边刘海 / 液桥的轮廓取决于 edge 与 fillet（耳朵弧度），缓存键必须包含，
        # 否则会拿旧形状的位图贴到新轮廓里，看起来像一层擦不掉的黏滞残影。
        fillet_q = round(float(getattr(self, "_anchored_fillet", 0.0)) * 2.0) / 2.0
        return (round(bb.left(), 1), round(bb.top(), 1), round(bb.width(), 1), round(bb.height(), 1),
                self.edge, self.shape, round(self.shape_t, 2), fillet_q,
                bool(self.expanded), bool(self.edge_strip), theme.dark,
                self._win_origin.x(), self._win_origin.y())

    def _chrome_signature(self) -> tuple:
        return self._chrome_geom() + (id(self.backdrop.state[0]), self.glass_enabled(),
                                      round(float(theme.glass_alpha()), 3))

    def _bake_chrome(self, path: QtGui.QPainterPath):
        """按本帧真实轮廓烘焙「阴影 + 毛玻璃 + 色调 + 光泽 + 轮廓」。

        关键点：必须烘焙最终路径（含贴边耳朵 / 液桥），不能只烘焙圆角矩形再补一块；
        否则耳朵会因二次叠色、纹理错位而比本体浅一截，看起来像残影。
        """
        bb = path.boundingRect()
        pad = self.CHROME_PAD
        rect = bb.adjusted(-pad, -pad, pad, pad)
        w = max(1, math.ceil(rect.width()))
        h = max(1, math.ceil(rect.height()))

        pm = QtGui.QPixmap(w, h)
        pm.fill(Qt.GlobalColor.transparent)
        cp = QtGui.QPainter(pm)
        cp.setRenderHint(QtGui.QPainter.RenderHint.Antialiasing)
        cp.setRenderHint(QtGui.QPainter.RenderHint.SmoothPixmapTransform)
        cp.translate(-rect.left(), -rect.top())
        ga = max(0.0, min(1.0, float(theme.glass_alpha())))
        if ga > 0.002:
            sp = path.translated(0, 1.5)
            cp.save()
            cp.setOpacity(ga)
            for wdt, a in ((14, 5), (8, 9), (4, 14)):
                cp.strokePath(sp, QtGui.QPen(QtGui.QColor(0, 0, 0, a), wdt))
            cp.restore()
        self._fill_glass(cp, path, crossfade=False)
        if ga > 0.002:
            cp.save()
            cp.setOpacity(ga)
            cp.strokePath(path, QtGui.QPen(theme.outline(), 1.6))
            cp.strokePath(path, QtGui.QPen(self._rim_for(bb), 1.0))
            cp.restore()
        cp.end()
        return pm, rect

    def _blit_chrome(self, p: QtGui.QPainter, pack) -> None:
        chrome_pm, rect = pack
        p.drawPixmap(rect.topLeft(), chrome_pm)

    def _paint_chrome(self, p: QtGui.QPainter, path: QtGui.QPainterPath) -> bool:
        """静态底能走缓存就贴图并返回 True；否则返回 False 交给逐帧绘制。"""
        if self.drips or not (self.sw.rest and self.sh.rest and self.poke.rest and self.hover_anim.rest
                              and self.neck_s.rest and self.shape_mix.rest):
            self._chrome_prev = None   # 过渡帧不叠旧底图，杜绝轮廓"粘"在上一帧
            return False                     # 形状还在动：重建位图反而更贵
        key = self._chrome_signature()
        if self._chrome_cur is None or key != self._chrome_key:
            geom = self._chrome_geom()
            same_geom = self._chrome_cur is not None and geom == getattr(self, "_chrome_geom_key", None)
            if same_geom and self._bd_prev is not None:
                # 只是背景换新：上一张留作淡出层，交叉淡入期间两层叠画
                self._chrome_prev = self._chrome_cur
            else:
                # 尺寸 / 形状变了（比如从高页面切到矮页面）：直接换新图，
                # 否则会把上一张"更大一圈"的位图叠到新轮廓里，看起来抽搐一下
                self._chrome_prev = None
                self._bd_prev = None
            self._chrome_cur = self._bake_chrome(path)
            self._chrome_key = key
            self._chrome_geom_key = geom
        self._bd_shown = self.backdrop.state
        fade = (time.perf_counter() - self._bd_fade_t0) / 0.18 if self._bd_prev is not None else 1.0
        if fade < 1.0 and self._chrome_prev is not None:
            self._blit_chrome(p, self._chrome_prev)
            p.setOpacity(max(0.0, fade))
            self._blit_chrome(p, self._chrome_cur)
            p.setOpacity(1.0)
        else:
            self._blit_chrome(p, self._chrome_cur)
            if self._bd_prev is not None and fade >= 1.0:
                self._bd_prev = None
                self._chrome_prev = None
        return True

    def _paint_shadow(self, p: QtGui.QPainter, path: QtGui.QPainterPath):
        """固定阴影缓存：形状静止时复用离屏位图，避免每帧 3 次 strokePath。"""
        ga = max(0.0, min(1.0, float(theme.glass_alpha())))
        if ga <= 0.002:
            return
        # 展开 / 拖动 / 按压时形状每帧都在变，重建位图反而更贵，直接用描边。
        static = (self.sw.rest and self.sh.rest and self.poke.rest and self.hover_anim.rest
                  and not self.drips)
        if not static:
            sp = path.translated(0, 1.5)
            p.save()
            p.setOpacity(p.opacity() * ga)
            for wdt, a in ((14, 5), (8, 9), (4, 14)):
                p.strokePath(sp, QtGui.QPen(QtGui.QColor(0, 0, 0, a), wdt))
            p.restore()
            return
        # 阴影也按真实轮廓缓存；贴边耳朵与液体颈部同样有阴影，不能只拿圆角矩形糊过去
        src = path
        bb = src.boundingRect()
        key = (int(round(bb.width())), int(round(bb.height())), self.edge,
               self.shape, round(self.shape_t, 2), bool(self.expanded), bool(self.edge_strip))
        if self._shadow_pm is None or key != self._shadow_key:
            rect = bb.adjusted(-12, -12, 12, 12)
            pm = QtGui.QPixmap(max(1, math.ceil(rect.width())), max(1, math.ceil(rect.height())))
            pm.fill(Qt.GlobalColor.transparent)
            pp = QtGui.QPainter(pm)
            pp.setRenderHint(QtGui.QPainter.RenderHint.Antialiasing)
            pp.translate(-rect.left(), -rect.top())
            sp = src.translated(0, 1.5)
            for wdt, a in ((14, 5), (8, 9), (4, 14)):
                pp.strokePath(sp, QtGui.QPen(QtGui.QColor(0, 0, 0, a), wdt))
            pp.end()
            self._shadow_pm = pm
            self._shadow_key = key
        p.save()
        p.setOpacity(p.opacity() * ga)
        p.drawPixmap(QtCore.QPointF(bb.left() - 12, bb.top() - 12), self._shadow_pm)
        p.restore()

    def _tint_for(self, bb: QtCore.QRectF) -> QtGui.QBrush:
        key = (round(bb.left(), 1), round(bb.top(), 1), round(bb.right(), 1),
               round(bb.bottom(), 1), theme.dark)
        if self._tint_brush is None or key != self._tint_key:
            self._tint_brush = theme.tint_brush(bb)
            self._tint_key = key
        return self._tint_brush

    def _gloss_for(self, bb: QtCore.QRectF) -> QtGui.QBrush:
        key = (round(bb.top(), 1), round(bb.bottom(), 1), theme.dark)
        if self._gloss_brush is None or key != self._gloss_key:
            g = QtGui.QLinearGradient(0, bb.top(), 0, bb.bottom())
            g.setColorAt(0, QtGui.QColor(255, 255, 255, 26 if not theme.dark else 14))
            g.setColorAt(0.5, QtGui.QColor(255, 255, 255, 0))
            g.setColorAt(1, QtGui.QColor(255, 255, 255, 10))
            self._gloss_brush = QtGui.QBrush(g)
            self._gloss_key = key
        return self._gloss_brush

    def _rim_for(self, bb: QtCore.QRectF) -> QtGui.QBrush:
        key = (round(bb.top(), 1), round(bb.bottom(), 1), theme.dark)
        if self._rim_brush is None or key != self._rim_key:
            g = QtGui.QLinearGradient(0, bb.top(), 0, bb.bottom())
            g.setColorAt(0, theme.rim_top())
            g.setColorAt(1, theme.rim_bottom())
            self._rim_brush = QtGui.QBrush(g)
            self._rim_key = key
        return self._rim_brush

    # ================================================================ 绘制
    def paintEvent(self, e):
        p = QtGui.QPainter(self)
        p.setRenderHint(QtGui.QPainter.RenderHint.Antialiasing)
        p.setRenderHint(QtGui.QPainter.RenderHint.SmoothPixmapTransform)
        # 半透明分层窗口在局部重绘 / 缩放后不会自动擦除旧像素；先整块清透明再重画，
        # 避免上一帧遗留的轮廓、阴影或颈部曲线形成"黏滞残影"。
        p.save()
        p.setCompositionMode(QtGui.QPainter.CompositionMode.CompositionMode_Clear)
        p.fillRect(self.rect(), Qt.GlobalColor.transparent)
        p.restore()
        if self._wipe is not None and not self._wipe.isEmpty():
            # 缩小窗口前把要被裁掉的那一圈擦成全透明，之后缩掉它就只剩桌面本来该有的样子
            p.save()
            p.setClipRegion(self._wipe)
            p.setCompositionMode(QtGui.QPainter.CompositionMode.CompositionMode_Clear)
            p.fillRect(self.rect(), Qt.GlobalColor.transparent)
            p.restore()
        path = self.path
        if path.isEmpty():
            return
        if self.edge_strip and not self.expanded and self.mode == "anchored" and min(
                self.body.width(), self.body.height()) <= STRIP_DEPTH:
            # 极简细边与主体保持一致：同样用毛玻璃材质，而不是纯色强调色
            self._paint_glass(p, path, crossfade=False)
            ga = max(0.0, min(1.0, float(theme.glass_alpha())))
            if ga > 0.002:
                p.save()
                p.setOpacity(ga)
                p.strokePath(path, QtGui.QPen(theme.outline(), 1.0))
                p.strokePath(path, QtGui.QPen(theme.rim_top(), 0.8))
                p.restore()
            self._bd_prev = None
            return
        # 1) 静态底：能走离屏缓存就只贴图（阴影 / 毛玻璃 / 色调 / 光泽 / 轮廓一次搞定）
        if not self._paint_chrome(p, path):
            self._paint_shadow(p, path)
            self._paint_glass(p, path)
            bb = self.body
            # 4) 轮廓：外侧极淡暗线 + 内侧高光边
            ga = max(0.0, min(1.0, float(theme.glass_alpha())))
            if ga > 0.002:
                p.save()
                p.setOpacity(ga)
                p.strokePath(path, QtGui.QPen(theme.outline(), 1.6))
                p.strokePath(path, QtGui.QPen(self._rim_for(bb), 1.0))
                p.restore()
        self._paint_rest(p, path, self.body)

    def _fill_glass(self, p: QtGui.QPainter, path: QtGui.QPainterPath, crossfade: bool = True):
        """毛玻璃底 + 色调 + 光泽（灵动岛本体、内容渐显面纱与离屏烘焙共用）。"""
        base_opacity = p.opacity()
        bb = self.body
        ga = max(0.0, min(1.0, float(theme.glass_alpha())))
        if ga <= 0.002:
            # 玻璃透明度拉到 0：完全透明，不铺任何底色、毛玻璃或光泽（只保留内容绘制）
            self._bd_prev = None
            self._bd_shown = None
            return
        if not self.glass_enabled():
            # 关闭毛玻璃：不取背景、不做模糊，单层轻量半透明底（比三层叠加更省性能）
            self._bd_prev = None
            self._bd_shown = None
            p.save()
            p.setOpacity(base_opacity * ga)
            p.fillPath(path, theme.glass_solid())
            p.fillPath(path, self._gloss_for(bb))
            p.restore()
            return
        # 2) 毛玻璃底（新截图与上一张交叉淡入，避免跳变）
        state = self.backdrop.state
        br = self.backdrop.brush_for(state, self._win_origin)
        if br is None:
            # 首帧 / 截图尚未返回：用轻量半透明底，不再铺不透明灰块（会让人觉得玻璃不透）
            if crossfade:
                self._bd_shown = state
            p.save()
            p.setOpacity(base_opacity * ga)
            p.fillPath(path, theme.glass_solid())
            p.fillPath(path, self._gloss_for(bb))
            p.restore()
            return
        fade = (time.perf_counter() - self._bd_fade_t0) / 0.18 if self._bd_prev is not None else 1.0
        p.save()
        p.setOpacity(base_opacity * ga)
        if fade < 1.0:
            prev = self.backdrop.brush_for(self._bd_prev, self._win_origin)
            if prev is not None:
                p.fillPath(path, prev)
            p.setOpacity(base_opacity * ga * max(0.0, fade))
            p.fillPath(path, br)
            p.setOpacity(base_opacity * ga)
        else:
            if crossfade:
                self._bd_prev = None
            p.fillPath(path, br)
        if crossfade:
            self._bd_shown = state
        # 3) 色调 + 纵向光泽（同一尺寸下复用画刷）
        p.fillPath(path, self._tint_for(bb))
        p.fillPath(path, self._gloss_for(bb))
        p.restore()

    # 兼容旧调用点
    def _paint_glass(self, p: QtGui.QPainter, path: QtGui.QPainterPath, crossfade: bool = True):
        self._fill_glass(p, path, crossfade)

    def _sheen_phase(self) -> float:
        """沿边流光的相位（0..1）。只在连续出帧的动画期间推进。

        空闲时灵动岛停帧，每秒只为刷新时钟醒一帧；若直接用 perf_counter 取相位，
        高光点会在边框上每秒瞬移一次，观感就是边框在闪。这里用"上一帧时间差"
        判断是否处于连续动画：帧间隔 > 0.12s 视为停帧，相位冻结不动。
        """
        now = time.perf_counter()
        last = getattr(self, "_sheen_last_t", None)
        adv = getattr(self, "_sheen_v", 0.0)
        if last is not None:
            gap = now - last
            if 0.0 <= gap <= 0.12:
                adv = (adv + gap * 0.55) % (2 * math.pi)
        self._sheen_last_t = now
        self._sheen_v = adv
        return math.sin(adv) * 0.5 + 0.5

    def _paint_rest(self, p: QtGui.QPainter, path: QtGui.QPainterPath, bb: QtCore.QRectF):
        ga = max(0.0, min(1.0, float(theme.glass_alpha())))
        # 5) 常态动画：沿边缘缓慢游走的流光（停帧时相位冻结，见 _sheen_phase）
        if not self.expanded and ga > 0.002:
            ph = self._sheen_phase()
            far_y = bb.bottom() if self.edge != "bottom" else bb.top()
            pt = QtCore.QPointF(bb.left() + bb.width() * ph, far_y)
            if self.edge in ("left", "right"):
                pt = QtCore.QPointF(bb.right() if self.edge == "left" else bb.left(), bb.top() + bb.height() * ph)
            rad = QtGui.QRadialGradient(pt, max(60.0, bb.width() * 0.35))
            rad.setColorAt(0, QtGui.QColor(255, 255, 255, round((80 if not theme.dark else 55) * ga)))
            rad.setColorAt(1, QtGui.QColor(255, 255, 255, 0))
            p.strokePath(path, QtGui.QPen(QtGui.QBrush(rad), 1.0))
        # 5.5) 悬停过渡动画：鼠标进入时从光标处晕开一圈柔光，移开后淡出
        if not self.expanded and ga > 0.002 and self.hover_anim.x > 0.004:
            hl = self.hover_anim.x
            gp = QtCore.QPointF(QtGui.QCursor.pos())
            lp = gp - QtCore.QPointF(self._win_origin)
            c = bb.center()
            cc = QtCore.QPointF(c.x() + (lp.x() - c.x()) * 0.5, c.y() + (lp.y() - c.y()) * 0.5)
            rad = QtGui.QRadialGradient(cc, max(60.0, bb.width() * 0.5))
            rad.setColorAt(0, QtGui.QColor(255, 255, 255, int((80 if not theme.dark else 58) * hl * ga)))
            rad.setColorAt(1, QtGui.QColor(255, 255, 255, 0))
            p.strokePath(path, QtGui.QPen(QtGui.QBrush(rad), 1.4))
        # 6) 收起状态内容
        if self.compact_a.x > 0.01 and (not self.edge_strip or self.mode == "drag"):
            pk = clamp(self.poke.x, -0.5, 1.2) if (self.mode == "anchored" and not self.expanded) else 0.0
            _horiz = self.edge in ("top", "bottom")
            _cu = bb.center().x() if _horiz else bb.center().y()
            _half = max(1.0, (bb.width() if _horiz else bb.height()) / 2)
            _pp = self._poke_sm - QtCore.QPointF(self._win_origin)
            _rel = clamp(((_pp.x() if _horiz else _pp.y()) - _cu) / _half, -1.0, 1.0) if pk > 0.005 else 0.0
            self.compact.press = (max(0.0, pk), _rel)
            horiz = self.edge in ("top", "bottom")
            self.compact.squash = ((1 + 0.05 * pk, 1 - 0.16 * pk) if horiz else (1 - 0.16 * pk, 1 + 0.05 * pk))
            p.save()
            p.setClipPath(path)               # 内容（含表情）不超出灵动岛
            self.compact.paint(p, bb, self.compact_a.x, self.peak_fn() if self.compact.mode() == "media" else 0.0)
            p.restore()
        p.end()

    # ================================================================ 鼠标
    def _inside(self, gp: QtCore.QPoint) -> bool:
        lp = QtCore.QPointF(gp - self._win_origin)
        if self.edge_strip and not self.expanded and self.mode == "anchored":
            return self.path.contains(lp + QtCore.QPointF(0.5, 0.5))
        if self.path.contains(lp):
            return True
        return self.body.adjusted(-4, -4, 4, 4).contains(lp)

    def _adapt_poll_interval(self):
        if self._fs_hidden or self.mode != "anchored":
            want = 150
        elif self.expanded or self._hover_on or self._hover_since is not None:
            want = 16
        else:
            c = self.body.center() + QtCore.QPointF(self._win_origin)
            gp = QtCore.QPointF(QtGui.QCursor.pos())
            dx = max(0.0, abs(gp.x() - c.x()) - self.body.width() / 2)
            dy = max(0.0, abs(gp.y() - c.y()) - self.body.height() / 2)
            dist = math.hypot(dx, dy)
            want = 16 if dist < 60 else (40 if dist < 220 else 80)
        if self.poll.interval() != want:
            self.poll.setInterval(want)

    def _poll_hover(self):
        # 根据光标是否靠近/正在交互自适应轮询频率：远处低频，靠近后 16ms 保持跟手
        try:
            self._adapt_poll_interval()
        except Exception:  # noqa: BLE001
            pass
        # 按压状态自愈：左键早已松开却还挂着 _press（释放事件被某个子控件吃掉了），
        # 立刻清掉，谁也别想靠一条陈旧的按压记录把灵动岛拖走。
        if self._press is not None and not (user32.GetAsyncKeyState(0x01) & 0x8000):
            self._press = None
        # 截图隐藏标志若残留但窗口其实是可见的（截图工具异常退出等），自动复位，避免永久不响应悬停
        if self._capture_hidden and user32.IsWindowVisible(int(self.winId())):
            _hlog("capture_hidden 标志残留但窗口可见，自动复位")
            self._capture_hidden = False
        # 输入框的键盘焦点：切到别的窗口后释放，否则会一直保持展开。
        # 但刚 request_focus 时前台切换可能是异步的，给 450ms 宽限，避免刚点开就被误判释放。
        if "focus" in self.locks and user32.GetForegroundWindow() != int(self.winId()):
            now_f = time.monotonic()
            if getattr(self, "_focus_lost_at", None) is None:
                self._focus_lost_at = now_f
            elif now_f - self._focus_lost_at > 0.45:
                self._focus_lost_at = None
                self._prev_fg = None
                self.release_focus()
        else:
            self._focus_lost_at = None
        if self._fs_hidden or self._capture_hidden or self.mode != "anchored":
            self._hover_since = self._out_since = None
            if self._hover_on:
                self._hover_on = False
                self.hover_anim.to(0.0)
                self._kick()
            return
        inside = self._inside(QtGui.QCursor.pos())
        if not self.expanded and self.compact_a.x > 0.01:
            # 小形象看向光标；靠近时开心（放在轮询里，空闲停帧时也能跟手）
            c = self.body.center() + QtCore.QPointF(self._win_origin)
            rel = QtCore.QPointF(QtGui.QCursor.pos()) - c
            near = abs(rel.x()) < self.body.width() / 2 + 40 and abs(rel.y()) < self.body.height() / 2 + 40
            old = self.compact.look
            if (abs(rel.x() - old.x()) > 0.6 or abs(rel.y() - old.y()) > 0.6
                    or self.compact.near != near):
                self._kick()
            self.compact.look = rel
            self.compact.near = near
        now = time.monotonic()
        # 状态有变化时才记一条（平时不写盘），出问题时能还原卡住的环节
        sig = (self.expanded, inside, self.expand_mode(), tuple(sorted(self.locks)),
               self.passthrough(), self._fs_hidden, self._capture_hidden)
        if sig != getattr(self, "_hlog_sig", None):
            self._hlog_sig = sig
            gp = QtGui.QCursor.pos()
            _hlog("state exp=%s inside=%s mode=%s locks=%s pt=%s fs=%s cap=%s hs=%s os=%s cur=%d,%d org=%d,%d body=%.0f,%.0f,%.0f,%.0f geo=%d,%d"
                  % (self.expanded, inside, self.expand_mode(), sorted(self.locks), self.passthrough(),
                     self._fs_hidden, self._capture_hidden, self._hover_since is not None,
                     self._out_since is not None, gp.x(), gp.y(),
                     self._win_origin.x(), self._win_origin.y(),
                     self.body.x(), self.body.y(), self.body.width(), self.body.height(),
                     self.x(), self.y()))
        if not self.expanded and not self.edge_strip:
            # 收起时（任何展开方式）：鼠标靠近就把水滴"挤"一下，离开后带回弹地恢复
            # 只有鼠标进入灵动岛范围才挤压；越靠近中心挤压越强（边缘处几乎不变形）。
            # 靠近但没碰到时只有表情变化（由小形象自己处理），不挤压。
            gp = QtCore.QPointF(QtGui.QCursor.pos())
            lp = gp - QtCore.QPointF(self._win_origin)
            b = self.body
            if b.contains(lp):
                nx = (lp.x() - b.center().x()) / max(1.0, b.width() / 2)
                ny = (lp.y() - b.center().y()) / max(1.0, b.height() / 2)
                depth = 1.0 - min(1.0, math.hypot(nx, ny))           # 0 = 边缘，1 = 中心
                target = depth ** 1.4
                self._poke_pt = gp
                if abs(self.poke.target - target) > 0.01:
                    self.poke.to(target, 260, 0.75)
                    self._kick()
            elif self.poke.target != 0.0:
                self.poke.to(0.0, 300, 0.22)          # 欠阻尼：弹回时会外鼓几下
                self._kick()
        # 悬停缓冲过渡动画：鼠标滑入即先预扩窗口画布 + 柔光蓄势膨大，展开第一帧零卡顿
        want_hover = (bool(cfg.get("island.hover_anim", True)) and inside
                      and not self.expanded and not self.edge_strip and not self.passthrough())
        if want_hover != self._hover_on:
            self._hover_on = want_hover
            self.hover_anim.to(1.0 if want_hover else 0.0, 140 if want_hover else 190, 0.82)
            self._kick()
        on_btn = inside and self._on_play_button(QtCore.QPointF(QtGui.QCursor.pos()) - QtCore.QPointF(self._win_origin))
        hv = 1.0 if on_btn and not self.passthrough() else 0.0
        if abs(self.compact.play_hover - hv) > 0.01:
            self.compact.play_hover += (hv - self.compact.play_hover) * 0.5
            self._kick()
        if on_btn and not self.expanded:
            self._hover_since = None              # 在播放键上停留不展开
            return
        if inside and self.passthrough():
            inside = False                        # 可穿透：鼠标视为不在灵动岛上（只响应右键）
            self._hover_since = None
            if not self.expanded:
                return
        if inside:
            self._out_since = None
            if not self.expanded and self.expand_mode() != "never":
                raw_delay = cfg.get("island.hover_expand_ms")
                delay_ms = max(0, int(raw_delay if raw_delay is not None else 200))
                if self._hover_since is None:
                    self._hover_since = now
                held = (now - self._hover_since) * 1000
                # 鼠标一直停在岛上却迟迟不展开（左键状态读错、动画卡住等），3 秒后强制展开兜底
                if held >= delay_ms and held > 3000:
                    _hlog("兜底展开：悬停 %.0fms 仍未展开 locks=%s" % (held, sorted(self.locks)))
                    self._hover_since = None
                    self.expand()
                elif held >= delay_ms and not (user32.GetAsyncKeyState(0x01) & 0x8000):
                    self._hover_since = None
                    self.expand()
        else:
            self._hover_since = None
            if self.expanded:
                if self.locks or self.pinned():
                    # 锁没释放就永不收起。记下离开时刻，锁一直不解就超时兜底
                    if self._out_since is None:
                        self._out_since = now
                    elif not self.pinned() and (now - self._out_since) * 1000 > 4000:
                        _hlog("兜底收起：锁超时未释放 locks=%s" % (sorted(self.locks),))
                        self.locks.clear()
                        self._out_since = None
                        self.collapse()
                    return
                if self._out_since is None:
                    self._out_since = now
                elif (now - self._out_since) * 1000 >= cfg.get("island.collapse_delay_ms", 450):
                    self._out_since = None
                    self.collapse()

    def mousePressEvent(self, e):
        if self.mode == "drag":
            e.accept()
            return
        if not self._inside(e.globalPosition().toPoint()):
            e.ignore()
            return
        if e.button() == Qt.MouseButton.LeftButton:
            self._press = e.position()
        elif e.button() == Qt.MouseButton.RightButton:
            self.menu_requested.emit(e.globalPosition().toPoint())

    def mouseMoveEvent(self, e):
        # 按住并移动即开始拖动（不需要长按）；固定时不允许拖动。
        # 必须确认左键此刻真的按着：有些控件（Label / Segmented 等）按下时事件冒泡到岛上，
        # 松开却被控件自己吃掉，岛上会残留「按过」的记录；以前只比距离不查按键，
        # 之后鼠标只是悬停划过灵动岛也会误触发拖动，岛就跟着鼠标跑了。
        if self._press is None:
            return
        if not (e.buttons() & Qt.MouseButton.LeftButton):
            self._press = None
            return
        if (e.position() - self._press).manhattanLength() > 4:
            self.lp_timer.stop()
            self._press = None
            self.begin_drag(QtGui.QCursor.pos())

    def _on_play_button(self, local: QtCore.QPointF) -> bool:
        r = self.compact.play_rect
        return (not self.edge_strip and r is not None and not self.expanded and self.compact.mode() == "media"
                and r.adjusted(-6, -8, 6, 8).contains(local))

    def mouseReleaseEvent(self, e):
        if self.mode == "drag":
            e.accept()
            return
        self.lp_timer.stop()
        if self._press is not None and self._on_play_button(e.position()) and self._on_play_button(self._press):
            self._press = None
            self.play_pause_requested.emit()
            return
        if self._press is not None and self.mode == "anchored" and not self.expanded \
                and self.expand_mode() != "never":
            self._click_timer.start(QtWidgets.QApplication.doubleClickInterval())
        elif self._press is not None and self.mode == "anchored" and not self.expanded:
            # 长关模式下点不动：顺手说明一下怎么解开，避免又以为坏了
            self.show_hint("当前是长关模式 · 双击灵动岛恢复悬停展开", 2600, e.globalPosition().toPoint())
        self._press = None

    def _single_click(self):
        if self.mode == "anchored" and not self.expanded and self.expand_mode() != "never":
            self.expand()
            self.locks.add("pin")
            QtCore.QTimer.singleShot(600, lambda: self.locks.discard("pin"))

    def mouseDoubleClickEvent(self, e):
        if self.mode == "drag":
            e.accept()
            return
        if e.button() == Qt.MouseButton.LeftButton and self._on_play_button(e.position()):
            self.play_pause_requested.emit()       # 快速连点播放键：当作第二次点击，不切换长关
            return
        if e.button() == Qt.MouseButton.LeftButton and self._inside(e.globalPosition().toPoint()):
            self._click_timer.stop()
            self._press = None
            self.toggle_long_off(e.globalPosition().toPoint())

    def toggle_long_off(self, at: QtCore.QPoint | None = None):
        """双击：悬停展开 ↔ 长关（常驻展开时双击也切到长关）。"""
        new = "hover" if self.expand_mode() == "never" else "never"
        self.set_expand_mode(new)
        # 双击不再弹任何文字气泡，切换本身靠岛体的收 / 展开动作表达
        if new == "never" and self.expanded:
            # 双击长关：立即收起，不等鼠标移出
            self.locks.discard("pin")
            self.release_focus()
            self.collapse()

    def _long_press(self):
        pass

    # ---------------- 穿透模式 ----------------
    def passthrough(self) -> bool:
        return bool(cfg.get("island.passthrough", False))

    def set_passthrough(self, on: bool):
        cfg.set("island.passthrough", bool(on))
        self._hover_since = None
        self._out_since = None
        self._press = None
        self.clear_hint()
        self.locks.discard("menu")
        if on and self.expanded and not self.pinned():
            self.collapse()
        self._apply_passthrough()
        if not on:
            self.release_focus()
            self._kick()
        self.passthrough_changed.emit(bool(on))

    def _apply_passthrough(self):
        """穿透 = 鼠标完全穿过（WS_EX_TRANSPARENT），只靠钩子响应右键。"""
        hwnd = int(self.winId())
        ex = user32.GetWindowLongPtrW(hwnd, GWL_EXSTYLE)
        on = self.passthrough()
        transparent = on
        ex = (ex | WS_EX_TRANSPARENT) if transparent else (ex & ~WS_EX_TRANSPARENT)
        user32.SetWindowLongPtrW(hwnd, GWL_EXSTYLE, ex)
        if on:
            self._rhook.install()
        else:
            self._rhook.remove()

    def _drop_savebits(self):
        """摘掉窗口类里的 CS_SAVEBITS。

        Qt 给 Tool 窗口注册的窗口类自带 CS_SAVEBITS（类名 QWindowToolSaveBits）：Windows 会
        把窗口盖住的屏幕位图缓存起来，窗口移动 / 缩小后再贴回屏幕。对半透明异形窗口来说，
        缓存里往往已经是「岛压在上面」的那一版像素，贴回去就成了桌面上的一块残影。
        """
        try:
            hwnd = int(self.winId())
            style = int(user32.GetClassLongPtrW(hwnd, GCL_STYLE) or 0)
            if style & CS_SAVEBITS:
                user32.SetClassLongPtrW(hwnd, GCL_STYLE, style & ~CS_SAVEBITS)
        except Exception:  # noqa: BLE001
            pass

    def capture_visible(self) -> bool:
        return not bool(cfg.get("island.exclude_from_capture", False))

    def set_capture_visible(self, on: bool):
        cfg.set("island.exclude_from_capture", not on)
        self.apply_capture_mode()

    def apply_capture_mode(self):
        """参与屏幕捕获：截图 / 录屏里能看到灵动岛；毛玻璃取背景时只在那一瞬间临时排除自己。
        不参与：一直排除（截图里看不到灵动岛）。
        另外，微信 / QQ 那种"按键即冻结整屏"的抓屏不吃 WDA，隐藏时再挂上键盘钩子提前藏窗口。"""
        hwnd = int(self.winId())
        visible = self.capture_visible()
        exclude_from_capture(hwnd, not visible)
        self.backdrop.hwnd = hwnd
        self.backdrop.self_exclude = visible
        if visible:
            self._guard.remove()
        else:
            self._guard.install()

    # ---------------------------------------------------------------- 功能提示
    def set_hints(self, on: bool):
        """设置页里的“功能提示”开关。"""
        cfg.set("island.hints", bool(on))
        if not on:
            self.clear_hint()

    def _hint_anchor(self) -> QtCore.QPoint:
        """默认落点：收起时在胶囊正下方；展开时面板铺满整块画布，锚在画布顶部中央，
        否则气泡会被拉到面板最底下（离岛十万八千里）。"""
        b = self.body
        y = 0 if self.expanded else int(b.bottom())
        return self.mapToGlobal(QtCore.QPoint(int(b.center().x()), y))

    def show_hint(self, text: str, ms: int = 2000, at: QtCore.QPoint | None = None):
        """在岛附近（或指定位置）弹一条会自动消失的说明文字。"""
        if not cfg.get("island.hints", True):
            self._hint.hide_text()
            return
        if not text:
            self._hint.hide_text()
            return
        if at is None:
            at = self._hint_anchor()
        self._hint.show_text(text, at, ms)

    def _on_nav_hint(self, label: str):
        """鼠标停在导航图标上时，把这一页的名字提示出来（图标只有一个符号，认不全很正常）。
        拖动过程中、面板收起后都不提示 —— 否则气泡会飘在已经藏起来的岛上。"""
        if not label:
            self._navtip_t.stop()
            self._navtip_label = ""
            self._hint.hide_text()
            return
        if self.mode != "anchored" or not self.expanded or not self.content.isVisible():
            return
        self._navtip_label = label
        self._navtip_t.start()

    def _show_nav_tip(self):
        if not self._navtip_label:
            return
        if self.mode != "anchored" or not self.expanded or not self.content.isVisible():
            return
        self.show_hint(self._navtip_label, 1600, QtGui.QCursor.pos())

    def clear_hint(self):
        """立刻收掉所有气泡（打开设置、开始拖动、面板收起时调用）。"""
        self._navtip_t.stop()
        self._navtip_label = ""
        self._hint.hide_text()

    def _first_tips(self):
        """第一次运行（或没看过提示时）依次交代三个看不见的手势。"""
        if self._tips_done:
            return
        self._tips_done = True
        if not cfg.get("island.hints", True):
            return
        if cfg.get("island.hints_seen", False):
            return
        cfg.set("island.hints_seen", True)
        seq = ["悬停或单击灵动岛 → 打开面板",
               "双击灵动岛 → 在「悬停展开」和「长关」之间切换",
               "按住岛体可拖动位置，在导航栏滚动滚轮可切页"]

        def step(i: int):
            if i >= len(seq) or not self.isVisible():
                return
            self.show_hint(seq[i], 2400)
            QtCore.QTimer.singleShot(2700, lambda: step(i + 1))

        step(0)

    def set_capture_hidden(self, on: bool):
        """截图工具抓屏期间临时把窗口从屏幕上摘掉（不改 Qt 的可见状态，恢复后照常绘制）。"""
        on = bool(on)
        if on == self._capture_hidden:
            return
        self._capture_hidden = on
        hwnd = int(self.winId())
        if on:
            self._bd_refresh_timer.stop()
            self.backdrop.pause()
            user32.ShowWindow(hwnd, SW_HIDE)
        else:
            user32.ShowWindow(hwnd, SW_SHOWNOACTIVATE)
            if self.glass_enabled():
                self._bd_refresh_timer.start()
                self._request_backdrop()
            self._paint_dirty = True
            self.update()
        _log("set_capture_hidden(%s) hwnd=%d visible=%s" % (on, hwnd, bool(user32.IsWindowVisible(hwnd))))

    def expand_mode(self) -> str:
        m = cfg.get("island.expand_mode")
        if m not in ("hover", "always", "never"):
            m = "always" if cfg.get("island.pinned", False) else "hover"
        return m

    def set_expand_mode(self, mode: str):
        """hover = 鼠标悬停展开、离开收起；always = 一直展开；never = 一直收起（悬停 / 单击都不展开）。"""
        if mode not in ("hover", "always", "never"):
            return
        cfg.set("island.expand_mode", mode, save=False)
        cfg.set("island.pinned", mode == "always")
        if mode == "always":
            self.expand()
        elif mode == "never":
            # 不立即收起：鼠标离开灵动岛后才收起（之后悬停 / 单击都不再展开）
            self.locks.discard("pin")
            if not self._inside(QtGui.QCursor.pos()):
                self.collapse()
        self.mode_changed.emit(mode)
        self.pin_changed.emit(mode == "always")

    def pinned(self) -> bool:
        return self.expand_mode() == "always"

    def set_pinned(self, on: bool):
        self.set_expand_mode("always" if on else "hover")
        return

    def _set_pinned_old(self, on: bool):
        """图钉：保持展开（不会因鼠标移开而收起），仍可拖动。"""
        cfg.set("island.pinned", bool(on))
        if on and not self.expanded:
            self.expand()
        self.pin_changed.emit(bool(on))

    def wheelEvent(self, e):
        if not self.expanded:
            self.wheel_compact.emit(1 if e.angleDelta().y() > 0 else -1)

    # ================================================================ 拖放（应用图标 / 文件夹 -> 快速启动）
    @staticmethod
    def _drop_paths(mime: QtCore.QMimeData) -> list[str]:
        if not mime or not mime.hasUrls():
            return []
        return [u.toLocalFile() for u in mime.urls() if u.isLocalFile() and u.toLocalFile()]

    def dragEnterEvent(self, e):
        paths = self._drop_paths(e.mimeData())
        if not paths or "launch" not in self.page_by_key:
            e.ignore()
            return
        e.acceptProposedAction()
        self.locks.add("drop")
        # 拖放被中途取消时 DragLeave 可能不来，锁会永久残留导致面板关不上
        QtCore.QTimer.singleShot(5000, lambda: self.locks.discard("drop"))
        if not self.expanded and self.expand_mode() != "never" and "launch" in self.nav.keys():
            self.expand("launch")
        elif self.expanded and self._page_key != "launch" and "launch" in self.nav.keys():
            self.show_page("launch")

    def dragMoveEvent(self, e):
        if self._drop_paths(e.mimeData()) and "launch" in self.page_by_key:
            e.acceptProposedAction()
        else:
            e.ignore()

    def dragLeaveEvent(self, e):
        self.locks.discard("drop")

    def dropEvent(self, e):
        self.locks.discard("drop")
        paths = self._drop_paths(e.mimeData())
        pg = self.page_by_key.get("launch")
        if not paths or pg is None:
            e.ignore()
            return
        if hasattr(pg, "ensure"):
            pg = pg.ensure()
        if hasattr(pg, "add_paths"):
            added = pg.add_paths(paths)
            if "launch" in self.nav.keys() and not self.expanded and self.expand_mode() != "never":
                self.expand("launch")
            if added and not self.expanded:
                self.activity({"glyph": G.APPS, "title": f"已添加到快速启动（+{added}）"}, 2.4)
            e.acceptProposedAction()
        else:
            e.ignore()

    # ================================================================ 焦点（输入框需要键盘）
    def request_focus(self):
        hwnd = int(self.winId())
        fg = user32.GetForegroundWindow()
        if fg and fg != hwnd:
            self._prev_fg = fg
        ex = user32.GetWindowLongPtrW(hwnd, GWL_EXSTYLE)
        user32.SetWindowLongPtrW(hwnd, GWL_EXSTYLE, ex & ~WS_EX_NOACTIVATE)
        cur = user32.GetCurrentThreadId() if hasattr(user32, "GetCurrentThreadId") else ctypes.windll.kernel32.GetCurrentThreadId()
        fg_tid = user32.GetWindowThreadProcessId(fg, None) if fg else 0
        if fg_tid and fg_tid != cur:
            user32.AttachThreadInput(cur, fg_tid, True)
        user32.SetForegroundWindow(hwnd)
        self.activateWindow()
        if fg_tid and fg_tid != cur:
            user32.AttachThreadInput(cur, fg_tid, False)
        self.locks.add("focus")

    def release_focus(self):
        if "focus" not in self.locks:
            return
        self.locks.discard("focus")
        hwnd = int(self.winId())
        ex = user32.GetWindowLongPtrW(hwnd, GWL_EXSTYLE)
        user32.SetWindowLongPtrW(hwnd, GWL_EXSTYLE, ex | WS_EX_NOACTIVATE)
        fw = QtWidgets.QApplication.focusWidget()
        if fw is not None:
            fw.clearFocus()
        if self._prev_fg and user32.IsWindow(self._prev_fg):
            user32.SetForegroundWindow(self._prev_fg)
        self._prev_fg = None

    # ================================================================ 原生：热键、闪烁、样式
    def showEvent(self, e):
        super().showEvent(e)
        hwnd = int(self.winId())
        self._drop_savebits()
        ex = user32.GetWindowLongPtrW(hwnd, GWL_EXSTYLE)
        user32.SetWindowLongPtrW(hwnd, GWL_EXSTYLE, ex | WS_EX_NOACTIVATE)
        self.apply_capture_mode()
        QtCore.QTimer.singleShot(1500, self._first_tips)
        if not self._shell_msg:
            self._shell_msg = user32.RegisterWindowMessageW("SHELLHOOK")
            ok = user32.RegisterShellHookWindow(hwnd)
            print(f"[shell] register ok={bool(ok)} hwnd={hwnd} msg={self._shell_msg}", flush=True)
        if not self._registered_hotkeys:
            self.register_hotkeys()
        self._apply_passthrough()
        if self.pinned():
            QtCore.QTimer.singleShot(600, self.expand)
        self.poll.start()
        self.backdrop.set_enabled(self.glass_enabled())
        if self.glass_enabled():
            self.backdrop.start()
            self._bd_refresh_timer.start()
            self._request_backdrop()
            QtCore.QTimer.singleShot(0, self._on_bd_refresh)
        else:
            self._bd_refresh_timer.stop()
            self.backdrop.pause()
        self._kick()
        # 启动完成后只裁剪一次冷启动工作集；运行中不再周期性强制换出
        from ..core.mem import trim_working_set
        QtCore.QTimer.singleShot(3000, lambda: None if self.expanded else trim_working_set())

    def hideEvent(self, e):
        self._bd_refresh_timer.stop()
        self.backdrop.pause()
        super().hideEvent(e)

    def unregister_hotkeys(self):
        """注销本窗口已注册的全局热键（重复调用安全），避免关闭/重载后残留占位。"""
        if not self._registered_hotkeys:
            return
        try:
            hwnd = int(self.winId())
            for hid in list(self._registered_hotkeys):
                user32.UnregisterHotKey(hwnd, hid)
        except Exception:  # noqa: BLE001
            pass
        self._registered_hotkeys.clear()

    def register_hotkeys(self):
        """重新注册全部全局热键；返回失败列表并发出 hotkeys_failed 信号。"""
        self.unregister_hotkeys()
        hwnd = int(self.winId())
        failures: list[dict] = []
        seen: dict[tuple[int, int], str] = {}
        for i, (name, spec) in enumerate((cfg.get("hotkeys") or {}).items()):
            spec_text = str(spec or "").strip()
            hk = parse_hotkey(spec_text)
            if not hk:
                failures.append({"name": name, "spec": spec_text, "reason": "快捷键格式无效"})
                continue
            if hk in seen:
                failures.append({"name": name, "spec": spec_text,
                                 "reason": f"与 {seen[hk]} 重复，仅注册前一个"})
                continue
            hid = 0xB000 + i
            ctypes.set_last_error(0)
            if user32.RegisterHotKey(hwnd, hid, hk[0], hk[1]):
                self._registered_hotkeys[hid] = name
                seen[hk] = name
            else:
                err = ctypes.get_last_error()
                if err == 1409:  # ERROR_HOTKEY_ALREADY_REGISTERED
                    reason = "已被其他程序占用"
                elif err == 5:   # ERROR_ACCESS_DENIED
                    reason = "权限不足或被系统保留"
                else:
                    reason = f"系统拒绝注册（错误码 {err}）"
                failures.append({"name": name, "spec": spec_text, "reason": reason})
        for f in failures:
            print(f"[hotkey] 注册失败：{f['name']} = {f['spec']}（{f['reason']}）", flush=True)
        try:
            self.hotkeys_failed.emit(failures)
        except Exception:  # noqa: BLE001
            pass
        return failures

    def nativeEvent(self, etype, message):
        try:
            msg = wintypes.MSG.from_address(int(message))
            if msg.message == WM_HOTKEY:
                name = self._registered_hotkeys.get(int(msg.wParam))
                if name:
                    self.hotkey.emit(name)
                    return True, 0
            elif self._shell_msg and msg.message == self._shell_msg:
                if int(msg.wParam) == HSHELL_FLASH:
                    hw = int(msg.lParam or 0)
                    now = time.monotonic()
                    # 同一窗口句柄 1.5s 内只分发一次，避免连续 flash 刷屏 / 刷日志
                    if now - self._flash_seen.get(hw, 0.0) >= 1.5:
                        self._flash_seen[hw] = now
                        if len(self._flash_seen) > 256:
                            self._flash_seen = {k: v for k, v in self._flash_seen.items() if now - v < 30}
                        self.flash.emit(hw)
        except Exception:  # noqa: BLE001
            pass
        return False, 0

    def set_fullscreen_hidden(self, hidden: bool):
        if hidden == self._fs_hidden:
            return
        self._fs_hidden = hidden
        if hidden:
            self._bd_refresh_timer.stop()
            self.backdrop.pause()
            if self.mode == "drag":
                QtWidgets.QApplication.restoreOverrideCursor()
                self._end_drag_state_cleanup()
                self.mode = "anchored"
            self.lp_timer.stop()
            self.locks.clear()
            self.collapse() if self.expanded and not self.pinned() else None
            self.hide()
        else:
            # 全屏退出恢复：清干净悬停/按压/锁，避免恢复后自动展开或点不动
            self._hover_since = None
            self._out_since = None
            self._press = None
            self.hover_anim.snap(0.0)
            self._hover_on = False
            if self.mode == "drag":
                self.mode = "anchored"
            self.show()
            self._apply_passthrough()
            if self.glass_enabled():
                self._bd_refresh_timer.start()
                self._request_backdrop()
            self._kick()

    def diagnose(self) -> dict:
        return {
            "state": self.interaction_state(),
            "visible": bool(self.isVisible()),
            "expanded": bool(self.expanded),
            "page": self._page_key,
            "locks": sorted(self.locks),
            "passthrough": self.passthrough(),
            "timer_active": bool(self.timer.isActive()),
        }

    def closeEvent(self, e):
        hwnd = int(self.winId())
        self.unregister_hotkeys()
        try:
            user32.DeregisterShellHookWindow(hwnd)
        except Exception:  # noqa: BLE001
            pass
        self._bd_refresh_timer.stop()
        self.backdrop.stop()
        self._rhook.remove()
        cfg.save()
        super().closeEvent(e)



_ = G

