# -*- coding: utf-8 -*-
"""轻度提示气泡。

用来交代那些"看不见的功能"：双击切换长关 / 悬停展开、拖动、滚轮切页等。
独立顶层小窗口（不抢焦点、不吃鼠标），淡入 -> 停留 -> 淡出，不干扰灵动岛本身的绘制。
"""
from __future__ import annotations

import ctypes
from ctypes import wintypes

from PySide6 import QtCore, QtGui, QtWidgets

_GWL_EXSTYLE = -20
_WS_EX_TRANSPARENT = 0x00000020
_WS_EX_NOACTIVATE = 0x08000000
_WS_EX_TOOLWINDOW = 0x00000080
_WS_EX_TOPMOST = 0x00000008

_user32 = ctypes.WinDLL("user32", use_last_error=True)
_user32.GetWindowLongPtrW.restype = ctypes.c_ssize_t
_user32.GetWindowLongPtrW.argtypes = [wintypes.HWND, ctypes.c_int]
_user32.SetWindowLongPtrW.restype = ctypes.c_ssize_t
_user32.SetWindowLongPtrW.argtypes = [wintypes.HWND, ctypes.c_int, ctypes.c_ssize_t]


class Hint(QtWidgets.QWidget):
    """一个会自动消失的圆角提示条。scene 里只创建一个，重复调用 show_text 复用。"""

    PAD_X = 13
    PAD_Y = 8

    def __init__(self):
        super().__init__(None, QtCore.Qt.WindowType.ToolTip | QtCore.Qt.WindowType.FramelessWindowHint
                         | QtCore.Qt.WindowType.WindowStaysOnTopHint
                         | QtCore.Qt.WindowType.WindowTransparentForInput
                         | QtCore.Qt.WindowType.WindowDoesNotAcceptFocus)
        self.setAttribute(QtCore.Qt.WidgetAttribute.WA_TranslucentBackground, True)
        self.setAttribute(QtCore.Qt.WidgetAttribute.WA_ShowWithoutActivating, True)
        # 顶层透明窗口的 WindowTransparentForInput 在 Windows 上并不总是生效，
        # 再补一层 Qt 属性和原生 WS_EX_TRANSPARENT，确保气泡永远不吃鼠标。
        self.setAttribute(QtCore.Qt.WidgetAttribute.WA_TransparentForMouseEvents, True)
        self.setWindowOpacity(0.0)
        self._text = ""
        self._font = QtGui.QFont("Microsoft YaHei UI", 9)
        self._font.setWeight(QtGui.QFont.Weight.DemiBold)
        self._fade = QtCore.QPropertyAnimation(self, b"windowOpacity", self)
        self._fade.finished.connect(self._on_fade)
        self._hold = QtCore.QTimer(self, singleShot=True, timeout=self._fade_out)
        self._hiding = False
        self._click_through()

    def _click_through(self):
        """给原生窗口补 WS_EX_TRANSPARENT：鼠标事件直接穿透到下面的窗口。"""
        try:
            hwnd = int(self.winId())
        except Exception:  # noqa: BLE001
            return
        try:
            style = _user32.GetWindowLongPtrW(hwnd, _GWL_EXSTYLE)
            style |= _WS_EX_TRANSPARENT | _WS_EX_NOACTIVATE | _WS_EX_TOOLWINDOW | _WS_EX_TOPMOST
            _user32.SetWindowLongPtrW(hwnd, _GWL_EXSTYLE, style)
        except Exception:  # noqa: BLE001
            pass

    # ---------------------------------------------------------------- 显示
    def show_text(self, text: str, at: QtCore.QPoint | None = None, ms: int = 2000):
        text = str(text or "").strip()
        if not text:
            self.hide_text()
            return
        self._text = text
        fm = QtGui.QFontMetrics(self._font)
        w = fm.horizontalAdvance(text) + self.PAD_X * 2 + 6
        h = fm.height() + self.PAD_Y * 2
        self.resize(w, h)
        if at is None:
            at = QtGui.QCursor.pos()
        # 默认落在锚点下方居中，超出屏幕就往回收
        scr = QtGui.QGuiApplication.screenAt(at) or QtGui.QGuiApplication.primaryScreen()
        g = scr.availableGeometry()
        x = int(at.x() - w / 2)
        y = int(at.y() + 20)
        if y + h > g.bottom():
            y = int(at.y() - h - 18)
        x = max(g.left() + 8, min(x, g.right() - w - 8))
        self.move(x, y)
        self._hiding = False
        self.show()
        self._click_through()
        self.raise_()
        self._fade.stop()
        self._fade.setDuration(170)
        self._fade.setStartValue(max(0.0, self.windowOpacity()))
        self._fade.setEndValue(1.0)
        self._fade.start()
        self._hold.start(max(600, int(ms)))

    def hide_text(self, fast: bool = True):
        if not self.isVisible():
            return
        self._hold.stop()
        if fast:
            self._fade.stop()
            self._fade.setDuration(120)
            self._fade.setStartValue(self.windowOpacity())
            self._fade.setEndValue(0.0)
            self._hiding = True
            self._fade.start()

    def _fade_out(self):
        self._fade.stop()
        self._fade.setDuration(220)
        self._fade.setStartValue(self.windowOpacity())
        self._fade.setEndValue(0.0)
        self._hiding = True
        self._fade.start()

    def _on_fade(self):
        if self._hiding and self.windowOpacity() <= 0.02:
            self.hide()

    # ---------------------------------------------------------------- 绘制
    def paintEvent(self, e):
        p = QtGui.QPainter(self)
        p.setRenderHint(QtGui.QPainter.RenderHint.Antialiasing, True)
        r = QtCore.QRectF(self.rect()).adjusted(0.5, 0.5, -0.5, -0.5)
        p.setPen(QtCore.Qt.PenStyle.NoPen)
        p.setBrush(QtGui.QColor(16, 18, 22, 236))
        p.drawRoundedRect(r, r.height() / 2, r.height() / 2)
        p.setPen(QtGui.QColor(255, 255, 255, 40))
        p.drawRoundedRect(r, r.height() / 2, r.height() / 2)
        p.setFont(self._font)
        p.setPen(QtGui.QColor(235, 238, 245))
        p.drawText(self.rect().adjusted(self.PAD_X, 0, -self.PAD_X, 0),
                   QtCore.Qt.AlignmentFlag.AlignCenter, self._text)
        p.end()
