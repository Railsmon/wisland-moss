# -*- coding: utf-8 -*-
"""自绘取色面板。

系统原生的 QColorDialog 是 Windows 风格（灰底、色轮、spinbox），放在这套界面里非常割裂。
这里用和设置页一致的卡片、圆角、强调色做了一块取色面板：饱和度/明度面板 + 色相条 +
常用色 + Hex 输入。
"""
from __future__ import annotations

import re

from PySide6 import QtCore, QtGui, QtWidgets
from PySide6.QtCore import Qt, Signal

from .theme import W, ui_font

PRESETS = ["#3b82f6", "#6366f1", "#8b5cf6", "#ec4899", "#f43f5e", "#f97316",
           "#eab308", "#22c55e", "#14b8a6", "#06b6d4", "#64748b", "#f1f5f9"]


class _SVBoard(QtWidgets.QWidget):
    """饱和度（横）/ 明度（纵）面板。"""

    changed = Signal()

    def __init__(self, parent=None):
        super().__init__(parent)
        self.setFixedSize(272, 148)
        self.setCursor(Qt.CursorShape.CrossCursor)
        self.h = 0.58
        self.s = 1.0
        self.v = 1.0
        self._img: QtGui.QImage | None = None
        self._img_h = -1.0

    def color(self) -> QtGui.QColor:
        return QtGui.QColor.fromHsvF(min(0.999, max(0.0, self.h)), self.s, self.v)

    def set_color(self, c: QtGui.QColor):
        h, s, v, _ = c.getHsvF()
        if h >= 0:
            self.h = h
        self.s = max(0.0, min(1.0, s))
        self.v = max(0.0, min(1.0, v))
        self.update()

    def set_hue(self, h: float):
        self.h = h
        self.update()

    def _rebuild(self):
        w, h = self.width(), self.height()
        img = QtGui.QImage(w, h, QtGui.QImage.Format.Format_ARGB32_Premultiplied)
        img.fill(QtGui.QColor.fromHsvF(min(0.999, max(0.0, self.h)), 1.0, 1.0))
        p = QtGui.QPainter(img)
        gx = QtGui.QLinearGradient(0, 0, w, 0)
        gx.setColorAt(0.0, QtGui.QColor(255, 255, 255))
        gx.setColorAt(1.0, QtGui.QColor(255, 255, 255, 0))
        p.fillRect(img.rect(), gx)
        gy = QtGui.QLinearGradient(0, 0, 0, h)
        gy.setColorAt(0.0, QtGui.QColor(0, 0, 0, 0))
        gy.setColorAt(1.0, QtGui.QColor(0, 0, 0))
        p.fillRect(img.rect(), gy)
        p.end()
        self._img = img
        self._img_h = self.h

    def paintEvent(self, e):
        if self._img is None or abs(self._img_h - self.h) > 1e-4:
            self._rebuild()
        p = QtGui.QPainter(self)
        p.setRenderHint(QtGui.QPainter.RenderHint.Antialiasing, True)
        path = QtGui.QPainterPath()
        path.addRoundedRect(QtCore.QRectF(self.rect()).adjusted(0.5, 0.5, -0.5, -0.5), 10, 10)
        p.setClipPath(path)
        p.drawImage(0, 0, self._img)
        p.setClipping(False)
        cx = self.s * self.width()
        cy = (1.0 - self.v) * self.height()
        p.setBrush(Qt.BrushStyle.NoBrush)
        p.setPen(QtGui.QPen(QtGui.QColor(255, 255, 255, 235), 2))
        p.drawEllipse(QtCore.QPointF(cx, cy), 6.5, 6.5)
        p.setPen(QtGui.QPen(QtGui.QColor(0, 0, 0, 80), 1))
        p.drawEllipse(QtCore.QPointF(cx, cy), 8.5, 8.5)
        p.setPen(QtGui.QPen(QtGui.QColor(0, 0, 0, 45), 1))
        p.drawPath(path)
        p.end()

    def _pick(self, pos: QtCore.QPointF):
        self.s = min(1.0, max(0.0, pos.x() / max(1, self.width())))
        self.v = 1.0 - min(1.0, max(0.0, pos.y() / max(1, self.height())))
        self.update()
        self.changed.emit()

    def mousePressEvent(self, e):
        self._pick(e.position())

    def mouseMoveEvent(self, e):
        if e.buttons() & Qt.MouseButton.LeftButton:
            self._pick(e.position())


class _HueBar(QtWidgets.QWidget):
    """色相条。"""

    changed = Signal(float)

    def __init__(self, parent=None):
        super().__init__(parent)
        self.setFixedSize(272, 14)
        self.setCursor(Qt.CursorShape.PointingHandCursor)
        self.h = 0.58

    def set_hue(self, h: float):
        self.h = h
        self.update()

    def paintEvent(self, e):
        p = QtGui.QPainter(self)
        p.setRenderHint(QtGui.QPainter.RenderHint.Antialiasing, True)
        rect = QtCore.QRectF(self.rect()).adjusted(0.5, 0.5, -0.5, -0.5)
        grad = QtGui.QLinearGradient(0, 0, self.width(), 0)
        for i in range(13):
            t = i / 12
            grad.setColorAt(t, QtGui.QColor.fromHsvF(min(0.999, t), 1.0, 1.0))
        path = QtGui.QPainterPath()
        path.addRoundedRect(rect, 7, 7)
        p.fillPath(path, grad)
        x = 5 + self.h * (self.width() - 10)
        p.setPen(QtGui.QPen(QtGui.QColor(255, 255, 255, 245), 3))
        p.drawLine(QtCore.QPointF(x, 1.0), QtCore.QPointF(x, self.height() - 1.0))
        p.setPen(QtGui.QPen(QtGui.QColor(0, 0, 0, 60), 1))
        p.drawPath(path)
        p.end()

    def _pick(self, pos: QtCore.QPointF):
        self.h = min(0.999, max(0.0, (pos.x() - 5) / max(1, self.width() - 10)))
        self.update()
        self.changed.emit(self.h)

    def mousePressEvent(self, e):
        self._pick(e.position())

    def mouseMoveEvent(self, e):
        if e.buttons() & Qt.MouseButton.LeftButton:
            self._pick(e.position())


class _Presets(QtWidgets.QWidget):
    """常用色：一排小圆点。"""

    picked = Signal(str)

    COLS = 6

    def __init__(self, parent=None):
        super().__init__(parent)
        self.setFixedSize(272, 2 * 26)
        self.setCursor(Qt.CursorShape.PointingHandCursor)
        self.hover = -1
        self.setMouseTracking(True)

    def _cell(self, i: int) -> QtCore.QRectF:
        c, r = i % self.COLS, i // self.COLS
        w = self.width() / self.COLS
        return QtCore.QRectF(c * w, r * 26.0, w, 26.0)

    def paintEvent(self, e):
        p = QtGui.QPainter(self)
        p.setRenderHint(QtGui.QPainter.RenderHint.Antialiasing, True)
        for i, col in enumerate(PRESETS):
            cell = self._cell(i)
            c = QtCore.QPointF(cell.center().x(), cell.center().y() + 1)
            p.setPen(QtGui.QPen(QtGui.QColor(0, 0, 0, 55), 1))
            p.setBrush(QtGui.QColor(col))
            r = 9.0 + (1.0 if i == self.hover else 0.0)
            p.drawEllipse(c, r, r)
        p.end()

    def mouseMoveEvent(self, e):
        idx = -1
        for i in range(len(PRESETS)):
            if self._cell(i).contains(e.position()):
                idx = i
                break
        if idx != self.hover:
            self.hover = idx
            self.update()

    def leaveEvent(self, e):
        self.hover = -1
        self.update()

    def mousePressEvent(self, e):
        for i in range(len(PRESETS)):
            if self._cell(i).contains(e.position()):
                self.picked.emit(PRESETS[i])
                return


class ColorPicker(QtWidgets.QDialog):
    """无边框圆角取色对话框：exec() 返回后取 color()。"""

    def __init__(self, parent=None, pal=None, title: str = "选择颜色", color: str = "#3b82f6"):
        super().__init__(parent)
        from .theme import settings_palette
        from ..core.config import cfg as _cfg
        self.pal = pal if pal is not None else settings_palette(_cfg.get("ui.settings_theme", "follow"))
        self._title = title
        self._init = QtGui.QColor(color) if QtGui.QColor(color).isValid() else QtGui.QColor("#3b82f6")
        self._result: QtGui.QColor | None = None

        self.setWindowFlags(Qt.WindowType.Dialog | Qt.WindowType.FramelessWindowHint)
        self.setAttribute(Qt.WidgetAttribute.WA_TranslucentBackground, True)
        self.setModal(True)
        self.setFixedSize(324, 428)

        P = self.pal
        outer = QtWidgets.QVBoxLayout(self)
        outer.setContentsMargins(10, 10, 10, 10)

        card = QtWidgets.QFrame()
        card.setObjectName("cp")
        card.setStyleSheet(
            f"#cp{{background:{P.card};border:1px solid {P.border};border-radius:16px}}")
        try:
            sh = QtWidgets.QGraphicsDropShadowEffect(card)
            sh.setBlurRadius(28)
            sh.setOffset(0, 8)
            sh.setColor(QtGui.QColor(0, 0, 0, 70))
            card.setGraphicsEffect(sh)
        except Exception:  # noqa: BLE001
            pass
        outer.addWidget(card)

        lay = QtWidgets.QVBoxLayout(card)
        lay.setContentsMargins(16, 14, 16, 14)
        lay.setSpacing(10)

        head = QtWidgets.QHBoxLayout()
        head.setSpacing(8)
        lab = QtWidgets.QLabel(title)
        lab.setFont(ui_font(14, W.DemiBold))
        lab.setStyleSheet(f"color:{P.text1}")
        self.chip = QtWidgets.QLabel()
        self.chip.setFixedSize(34, 18)
        head.addWidget(lab)
        head.addStretch(1)
        head.addWidget(self.chip)
        lay.addLayout(head)

        self.sv = _SVBoard()
        lay.addWidget(self.sv)
        self.hue = _HueBar()
        lay.addWidget(self.hue)

        lab2 = QtWidgets.QLabel("常用色")
        lab2.setFont(ui_font(11.5, W.Medium))
        lab2.setStyleSheet(f"color:{P.text2 if hasattr(P, 'text2') else P.text1}")
        lay.addWidget(lab2)
        self.presets = _Presets()
        lay.addWidget(self.presets)

        row = QtWidgets.QHBoxLayout()
        row.setSpacing(8)
        self.hex = QtWidgets.QLineEdit()
        self.hex.setFixedHeight(30)
        self.hex.setFont(ui_font(12.5, W.Medium, num=True))
        self.hex.setStyleSheet(
            f"QLineEdit{{background:{P.input};border:1px solid {P.border};border-radius:8px;"
            f"padding:0 10px;color:{P.text1}}}")
        row.addWidget(self.hex, 1)
        lay.addLayout(row)

        btns = QtWidgets.QHBoxLayout()
        btns.setSpacing(8)
        btns.addStretch(1)
        b_cancel = QtWidgets.QPushButton("取消")
        b_ok = QtWidgets.QPushButton("确定")
        for b, primary in ((b_cancel, False), (b_ok, True)):
            b.setFixedHeight(32)
            b.setCursor(Qt.CursorShape.PointingHandCursor)
            b.setFont(ui_font(12.5, W.Medium))
            if primary:
                b.setStyleSheet(
                    f"QPushButton{{background:{P.accent};color:{P.on_accent};border:none;border-radius:9px;padding:0 18px}}"
                    f"QPushButton:hover{{background:{P.accent_hover}}}")
            else:
                b.setStyleSheet(
                    f"QPushButton{{background:{P.seg_bg};color:{P.text1};border:1px solid {P.border};"
                    f"border-radius:9px;padding:0 18px}}QPushButton:hover{{background:{P.hover}}}")
        btns.addWidget(b_cancel)
        btns.addWidget(b_ok)
        lay.addLayout(btns)

        # 初始值
        h, s, v, _ = self._init.getHsvF()
        self.sv.set_color(self._init)
        if h >= 0:
            self.hue.set_hue(h)
            self.sv.set_hue(h)
        self._sync_text()

        self.sv.changed.connect(self._sync_text)
        self.hue.changed.connect(self._on_hue)
        self.presets.picked.connect(self._on_preset)
        self.hex.editingFinished.connect(self._on_hex)
        b_cancel.clicked.connect(self.reject)
        b_ok.clicked.connect(self._accept)

    # --- 交互 ---
    def _on_hue(self, h: float):
        self.sv.set_hue(h)
        self._sync_text()

    def _on_preset(self, col: str):
        c = QtGui.QColor(col)
        self.sv.set_color(c)
        h, _s, _v, _ = c.getHsvF()
        if h >= 0:
            self.hue.set_hue(h)
            self.sv.set_hue(h)
        self._sync_text()

    def _on_hex(self):
        t = self.hex.text().strip()
        if not t.startswith("#"):
            t = "#" + t
        if not re.fullmatch(r"#[0-9a-fA-F]{6}", t):
            self._sync_text()
            return
        c = QtGui.QColor(t)
        self.sv.set_color(c)
        h, _s, _v, _ = c.getHsvF()
        if h >= 0:
            self.hue.set_hue(h)
            self.sv.set_hue(h)
        self._sync_text()

    def _sync_text(self):
        c = self.sv.color()
        self.hex.blockSignals(True)
        self.hex.setText(c.name().upper())
        self.hex.blockSignals(False)
        self.chip.setStyleSheet(
            f"background:{c.name()};border-radius:9px;border:1px solid {self.pal.border}")

    def _accept(self):
        self._result = self.sv.color()
        self.accept()

    def color(self) -> QtGui.QColor:
        return self._result or self.sv.color()

    # --- 居中到父窗口 ---
    def showEvent(self, e):
        super().showEvent(e)
        par = self.parentWidget()
        if par is not None:
            geo = par.window().frameGeometry()
            self.move(geo.center() - self.rect().center())
        else:
            scr = QtGui.QGuiApplication.primaryScreen()
            if scr is not None:
                self.move(scr.availableGeometry().center() - self.rect().center())
