# -*- coding: utf-8 -*-
"""专注与健康页面：番茄钟计时、今日饮水记录与久坐起身提醒。"""
from __future__ import annotations

from PySide6 import QtCore, QtGui, QtWidgets

from ..compact import draw_tomato
from ..theme import G, W, icon_font, theme, ui_font
from ..widgets import Card, IconButton, Label, PillButton, Themed, hbox, painter, vbox
from .base import Page

Qt = QtCore.Qt


def _draw_drop(p: QtGui.QPainter, cx: float, cy: float, r: float):
    col = theme.sem("info")
    p.setPen(Qt.PenStyle.NoPen)
    p.setBrush(col)
    path = QtGui.QPainterPath()
    path.moveTo(cx, cy - r)
    path.cubicTo(cx + r * 0.9, cy - r * 0.05, cx + r * 0.85, cy + r * 0.9, cx, cy + r * 0.9)
    path.cubicTo(cx - r * 0.85, cy + r * 0.9, cx - r * 0.9, cy - r * 0.05, cx, cy - r)
    p.drawPath(path)


class PomodoroRing(QtWidgets.QWidget, Themed):
    """番茄钟圆形进度环与倒计时显示。"""

    def __init__(self, parent=None):
        super().__init__(parent)
        self.phase = "idle"
        self.running = False
        self.remaining_s = 25 * 60
        self.total_s = 25 * 60
        self.setFixedSize(124, 124)
        self._hook_theme()

    def set_state(self, d: dict):
        self.phase = d.get("phase", "idle")
        self.running = bool(d.get("running"))
        self.remaining_s = int(d.get("remaining_s", 0))
        self.total_s = max(1, int(d.get("total_s", 1)))
        self.update()

    def paintEvent(self, e):
        p = painter(self)
        r = QtCore.QRectF(self.rect()).adjusted(8, 8, -8, -8)
        p.setPen(QtGui.QPen(theme.track(), 6.0, Qt.PenStyle.SolidLine, Qt.PenCapStyle.RoundCap))
        p.setBrush(Qt.BrushStyle.NoBrush)
        p.drawEllipse(r)
        frac = 1.0 - (self.remaining_s / self.total_s) if self.phase != "idle" else 0.0
        if frac > 0.001:
            col = theme.sem("danger") if self.phase == "focus" else theme.sem("ok")
            p.setPen(QtGui.QPen(col, 6.0, Qt.PenStyle.SolidLine, Qt.PenCapStyle.RoundCap))
            p.drawArc(r, 90 * 16, -round(360 * 16 * max(0.0, min(1.0, frac))))
        cx, cy = r.center().x(), r.center().y()
        draw_tomato(p, cx, cy - 26, 7.5)
        sec = max(0, self.remaining_s)
        p.setFont(ui_font(22, W.Bold, num=True))
        p.setPen(theme.text())
        p.drawText(QtCore.QRectF(r.x(), cy - 10, r.width(), 28), Qt.AlignmentFlag.AlignCenter,
                   f"{sec // 60:02d}:{sec % 60:02d}")
        st = ("专注中" if self.running else "专注暂停") if self.phase == "focus" else (
            ("休息中" if self.running else "休息暂停") if self.phase == "break" else "准备专注"
        )
        p.setFont(ui_font(11, W.Medium))
        p.setPen(theme.text3())
        p.drawText(QtCore.QRectF(r.x(), cy + 20, r.width(), 16), Qt.AlignmentFlag.AlignCenter, st)


class MiniBar(QtWidgets.QWidget, Themed):
    def __init__(self, color=None, token: str | None = None, parent=None):
        super().__init__(parent)
        self.token = token
        self.color = None if token else QtGui.QColor(color)
        self.frac = 0.0
        self.setFixedHeight(6)
        self._hook_theme()

    def set_frac(self, f: float):
        self.frac = max(0.0, min(1.0, float(f)))
        self.update()

    def paintEvent(self, e):
        p = painter(self)
        r = QtCore.QRectF(self.rect())
        p.setPen(Qt.PenStyle.NoPen)
        p.setBrush(theme.track())
        p.drawRoundedRect(r, 3, 3)
        if self.frac > 0.01:
            p.setBrush(theme.sem(self.token) if self.token else self.color)
            p.drawRoundedRect(QtCore.QRectF(r.x(), r.y(), max(6.0, r.width() * self.frac), r.height()), 3, 3)


class DropBadge(QtWidgets.QWidget):
    def __init__(self, parent=None):
        super().__init__(parent)
        self.setFixedSize(20, 20)

    def paintEvent(self, e):
        p = painter(self)
        _draw_drop(p, self.width() / 2, self.height() / 2, 7.5)


class FocusPage(Page):
    key, glyph, title, height = "focus", G.TIMER, "专注", 232

    def __init__(self, ctx):
        super().__init__(ctx)
        # ---- 左侧：番茄钟 ----
        pomo_card = Card(radius=18)
        self.ring = PomodoroRing()
        self.btn_toggle = PillButton("开始专注", G.PLAY, height=30, primary=True)
        self.btn_reset = IconButton(G.REFRESH, 30, 13, "重置番茄钟")
        self.btn_skip = IconButton(G.NEXT, 30, 13, "切换专注 / 休息")
        self.pomo_count = Label("今日完成 0 个番茄", 11.5, level=3, align=Qt.AlignmentFlag.AlignCenter)
        self.btn_toggle.clicked.connect(ctx.focus.toggle_pomodoro)
        self.btn_reset.clicked.connect(ctx.focus.reset_pomodoro)
        self.btn_skip.clicked.connect(ctx.focus.skip_phase)
        pomo_card.setFixedWidth(218)
        pomo_card.setLayout(vbox(
            hbox(None, self.ring, None),
            hbox(None, self.btn_toggle, self.btn_reset, self.btn_skip, None, spacing=6),
            self.pomo_count,
            spacing=6, margins=(12, 10, 12, 10),
        ))

        # ---- 右上：喝水提醒 ----
        water_card = Card(radius=18)
        self.water_val = Label("0 / 2000 ml", 14, W.DemiBold, num=True,
                               align=Qt.AlignmentFlag.AlignRight | Qt.AlignmentFlag.AlignVCenter)
        self.water_bar = MiniBar(token="info")
        self.water_sub = Label("", 11, level=3)
        self.btn_water = PillButton("+250 ml 喝一杯", height=28)
        self.btn_water.clicked.connect(lambda: ctx.focus.drink_water())
        water_card.setLayout(vbox(
            hbox(DropBadge(), Label("喝水提醒", 13.5, W.DemiBold), None, self.water_val, spacing=6),
            self.water_bar,
            hbox(self.water_sub, None, self.btn_water, spacing=6),
            spacing=7, margins=(14, 10, 14, 10),
        ))

        # ---- 右下：久坐提醒 ----
        sit_card = Card(radius=18)
        sit_ic = Label(G.CLOCK, 14, token="warn")
        sit_ic.font_ = icon_font(15)
        sit_ic.setFixedWidth(20)
        self.sit_val = Label("0 分钟", 14, W.DemiBold, num=True,
                             align=Qt.AlignmentFlag.AlignRight | Qt.AlignmentFlag.AlignVCenter)
        self.sit_bar = MiniBar(token="warn")
        self.sit_sub = Label("", 11, level=3)
        self.btn_stand = PillButton("起身了", G.CHECK, height=28)
        self.btn_snooze = PillButton("延后 10 分", height=28)
        self.btn_stand.clicked.connect(ctx.focus.stand_up)
        self.btn_snooze.clicked.connect(lambda: ctx.focus.snooze_sit(10))
        sit_card.setLayout(vbox(
            hbox(sit_ic, Label("连续久坐", 13.5, W.DemiBold), None, self.sit_val, spacing=6),
            self.sit_bar,
            hbox(self.sit_sub, None, self.btn_snooze, self.btn_stand, spacing=6),
            spacing=7, margins=(14, 10, 14, 10),
        ))

        right = vbox(water_card, sit_card, spacing=8)
        self.setLayout(hbox(pomo_card, (right, 1), spacing=10))
        ctx.focus.changed.connect(self.set_data)

    def set_data(self, d: dict):
        if not d:
            return
        self.ring.set_state(d)
        running = bool(d.get("running"))
        phase = d.get("phase", "idle")
        if running:
            self.btn_toggle.set_text("暂停")
            self.btn_toggle.glyph = G.PAUSE
        elif phase == "idle":
            self.btn_toggle.set_text("开始专注")
            self.btn_toggle.glyph = G.PLAY
        else:
            self.btn_toggle.set_text("继续")
            self.btn_toggle.glyph = G.PLAY
        self.pomo_count.setText(f"今日已完成 {d.get('pomodoros', 0)} 个番茄")

        wml = int(d.get("water_ml", 0))
        wgoal = max(1, int(d.get("water_goal", 2000)))
        cup = int(d.get("water_cup", 250))
        self.water_val.setText(f"{wml} / {wgoal} ml")
        self.water_bar.set_frac(wml / wgoal)
        self.btn_water.set_text(f"+{cup} ml 喝一杯")
        if wml >= wgoal:
            self.water_sub.setText("今日饮水目标已达成")
        else:
            mins = max(0, (int(d.get("water_next_s", 0)) + 59) // 60)
            self.water_sub.setText(f"约 {mins} 分钟后提醒")

        sit_m = int(d.get("sit_s", 0)) // 60
        goal_m = max(1, int(d.get("sit_goal_s", 3600)) // 60)
        self.sit_val.setText(f"{sit_m} / {goal_m} 分钟")
        self.sit_bar.set_frac(sit_m / goal_m)
        rem_m = max(0, goal_m - sit_m)
        self.sit_sub.setText(f"还有 {rem_m} 分钟提醒" if rem_m else "建议起身活动一下")

    def on_show(self):
        super().on_show()
        self.set_data(self.ctx.focus.snapshot())
