# -*- coding: utf-8 -*-
"""专注与健康页面：番茄钟计时、今日饮水记录与久坐起身提醒。"""
from __future__ import annotations

from PySide6 import QtCore, QtGui, QtWidgets

from ..compact import draw_tomato
from ..theme import G, W, icon_font, theme, ui_font
from ..widgets import (Card, Hoverable, IconButton, Label, LineEdit, PillButton, Themed,
                       hbox, painter, vbox)
from .base import Page

Qt = QtCore.Qt


def _tint(c: QtGui.QColor, a: float) -> QtGui.QColor:
    out = QtGui.QColor(c)
    out.setAlphaF(max(0.0, min(1.0, float(a))))
    return out


def _solid(c: QtGui.QColor) -> QtGui.QColor:
    out = QtGui.QColor(c)
    out.setAlpha(255)
    return out


def _on_fill() -> QtGui.QColor:
    """白色/亮色填充上的文字色，与 PillButton 主按钮一致。"""
    return QtGui.QColor(20, 20, 24)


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


class PresetBar(QtWidgets.QWidget, Themed):
    """番茄钟预设入口：类似控制页的 WLAN 磁贴，点击进入岛内预设列表。"""

    edit_requested = QtCore.Signal()
    select_requested = QtCore.Signal(int)

    def __init__(self, parent=None):
        super().__init__(parent)
        self.presets: list[dict] = []
        self.active = 0
        self._hover = False
        self.setFixedHeight(30)
        self.setToolTip("点击管理番茄钟预设，滚轮切换")
        self.setMouseTracking(True)
        self.setCursor(Qt.CursorShape.PointingHandCursor)
        self._hook_theme()

    def set_data(self, presets: list[dict], active: int):
        self.presets = [dict(p) for p in (presets or [])]
        self.active = max(0, min(len(self.presets) - 1, int(active))) if self.presets else 0
        self.update()

    def _cycle(self, delta: int):
        n = len(self.presets)
        if n > 1:
            self.select_requested.emit((self.active + delta) % n)

    def enterEvent(self, e):
        self._hover = True
        self.update()

    def leaveEvent(self, e):
        self._hover = False
        self.update()

    def mouseReleaseEvent(self, e):
        if e.button() == Qt.MouseButton.LeftButton and self.rect().contains(e.position().toPoint()):
            self.edit_requested.emit()

    def wheelEvent(self, e):
        self._cycle(-1 if e.angleDelta().y() > 0 else 1)
        e.accept()

    def paintEvent(self, e):
        p = painter(self)
        r = QtCore.QRectF(self.rect()).adjusted(0.5, 0.5, -0.5, -0.5)
        p.setPen(Qt.PenStyle.NoPen)
        p.setBrush(theme.hover() if self._hover else theme.card(1.6))
        p.drawRoundedRect(r, 11, 11)
        # 左侧图标
        ic = QtCore.QRectF(8, 0, 20, r.height())
        p.setFont(icon_font(12))
        p.setPen(theme.text(0.88))
        p.drawText(ic, Qt.AlignmentFlag.AlignCenter, G.SLIDERS)
        name = "未设置预设"
        time_txt = ""
        if self.presets:
            cur = self.presets[self.active]
            name = str(cur.get("name") or f"预设 {self.active + 1}")
            time_txt = f"{int(cur.get('focus', 25))}/{int(cur.get('break', 5))}"
        p.setFont(ui_font(11, W.DemiBold, num=True))
        tw = QtGui.QFontMetrics(p.font()).horizontalAdvance(time_txt) if time_txt else 0
        chev = QtCore.QRectF(r.width() - 22, 0, 18, r.height())
        p.setFont(icon_font(9.5))
        p.setPen(theme.text(0.58))
        p.drawText(chev, Qt.AlignmentFlag.AlignCenter, G.CHEVRON_RIGHT)
        # 名称
        nx = 30.0
        nw = max(10.0, r.width() - nx - tw - 36)
        p.setFont(ui_font(11.5, W.Medium))
        p.setPen(theme.text(0.95))
        p.drawText(QtCore.QRectF(nx, 0, nw, r.height()),
                   Qt.AlignmentFlag.AlignVCenter | Qt.AlignmentFlag.AlignLeft,
                   QtGui.QFontMetrics(p.font()).elidedText(name, Qt.TextElideMode.ElideRight, int(nw)))
        if time_txt:
            p.setFont(ui_font(11, W.DemiBold, num=True))
            p.setPen(theme.text(0.65))
            p.drawText(QtCore.QRectF(r.width() - 26 - tw, 0, tw, r.height()),
                       Qt.AlignmentFlag.AlignVCenter | Qt.AlignmentFlag.AlignRight, time_txt)


class MiniStepper(QtWidgets.QWidget, Themed):
    """岛内预设编辑用的小步进器：− 25 分钟 +，整块自绘。"""

    changed = QtCore.Signal(int)

    def __init__(self, value: int, lo: int, hi: int, step: int = 5, suffix: str = "分钟", parent=None):
        super().__init__(parent)
        self.value = max(lo, min(hi, int(value)))
        self.lo, self.hi, self.step = lo, hi, step
        self.suffix = suffix
        self._hover = None
        self._press = None
        self.setFixedSize(126, 30)
        self.setMouseTracking(True)
        self.setCursor(Qt.CursorShape.PointingHandCursor)
        self._hook_theme()

    def set_value(self, v: int):
        v = max(self.lo, min(self.hi, int(v)))
        if v != self.value:
            self.value = v
            self.update()

    def _minus(self) -> QtCore.QRectF:
        return QtCore.QRectF(2, 2, 26, self.height() - 4)

    def _plus(self) -> QtCore.QRectF:
        return QtCore.QRectF(self.width() - 28, 2, 26, self.height() - 4)

    def _hit(self, pos):
        pt = QtCore.QPointF(pos)
        if self._minus().contains(pt):
            return "minus"
        if self._plus().contains(pt):
            return "plus"
        return None

    def _bump(self, delta: int):
        v = max(self.lo, min(self.hi, self.value + delta))
        if v != self.value:
            self.value = v
            self.update()
            self.changed.emit(v)

    def mouseMoveEvent(self, e):
        h = self._hit(e.position())
        if h != self._hover:
            self._hover = h
            self.update()

    def leaveEvent(self, e):
        self._hover = None
        self.update()

    def mousePressEvent(self, e):
        if e.button() != Qt.MouseButton.LeftButton:
            return
        hit = self._hit(e.position())
        if hit == "minus":
            self._bump(-self.step)
        elif hit == "plus":
            self._bump(self.step)
        self._press = hit
        self.update()

    def mouseReleaseEvent(self, e):
        self._press = None
        self.update()

    def wheelEvent(self, e):
        self._bump(self.step if e.angleDelta().y() > 0 else -self.step)
        e.accept()

    def paintEvent(self, e):
        p = painter(self)
        r = QtCore.QRectF(self.rect()).adjusted(0.5, 0.5, -0.5, -0.5)
        p.setPen(QtGui.QPen(theme.text(0.18), 1))
        p.setBrush(theme.track())
        p.drawRoundedRect(r, 10, 10)
        p.setFont(icon_font(11))
        for key, rect, glyph, can in (
            ("minus", self._minus(), "\uE738", self.value > self.lo),
            ("plus", self._plus(), G.ADD, self.value < self.hi),
        ):
            if self._hover == key and can:
                p.setPen(Qt.PenStyle.NoPen)
                p.setBrush(theme.hover())
                p.drawRoundedRect(rect, 8, 8)
            p.setPen(theme.text(0.85 if can else 0.28))
            p.drawText(rect, Qt.AlignmentFlag.AlignCenter, glyph)
        p.setFont(ui_font(12, W.DemiBold, num=True))
        p.setPen(theme.text(0.95))
        p.drawText(QtCore.QRectF(26, 0, self.width() - 52, self.height()),
                   Qt.AlignmentFlag.AlignCenter, f"{self.value} {self.suffix}")


class PresetRow(QtWidgets.QWidget, Themed):
    """预设列表的一行：像 WiFi 列表那样，左边图标 + 名称 + 时长说明，右侧使用状态和编辑按钮。"""

    select_requested = QtCore.Signal(int)
    edit_requested = QtCore.Signal(int)

    def __init__(self, index: int, name: str, focus: int, brk: int, active: bool, parent=None):
        super().__init__(parent)
        self.index = index
        self.name = name
        self.focus = focus
        self.brk = brk
        self.active = active
        self._hover = False
        self._hover_edit = False
        self.setFixedHeight(42)
        self.setMouseTracking(True)
        self.setCursor(Qt.CursorShape.PointingHandCursor)
        self._hook_theme()

    def _edit_hot(self, pos) -> bool:
        return pos.x() >= self.width() - 34

    def enterEvent(self, e):
        self._hover = True
        self.update()

    def leaveEvent(self, e):
        self._hover = False
        self._hover_edit = False
        self.update()

    def mouseMoveEvent(self, e):
        hot = self._edit_hot(e.position())
        if hot != self._hover_edit:
            self._hover_edit = hot
            self.update()

    def mouseReleaseEvent(self, e):
        if e.button() == Qt.MouseButton.LeftButton and self.rect().contains(e.position().toPoint()):
            if self._edit_hot(e.position()):
                self.edit_requested.emit(self.index)
            else:
                self.select_requested.emit(self.index)

    def paintEvent(self, e):
        p = painter(self)
        r = QtCore.QRectF(self.rect())
        if self._hover:
            p.setPen(Qt.PenStyle.NoPen)
            p.setBrush(theme.hover())
            p.drawRoundedRect(r.adjusted(0, 1, 0, -1), 11, 11)
        # 左图标
        p.setFont(icon_font(14))
        p.setPen(theme.text(0.88))
        p.drawText(QtCore.QRectF(10, 0, 24, r.height()), Qt.AlignmentFlag.AlignCenter, G.TIMER)
        # 名称 + 副标题
        right_pad = 34.0
        tw = 0.0
        if self.active:
            p.setFont(ui_font(10.5, W.Medium))
            tw = QtGui.QFontMetrics(p.font()).horizontalAdvance("使用中") + 16
        nx = 42.0
        nw = max(30.0, r.width() - nx - right_pad - tw - 6)
        p.setFont(ui_font(12.5, W.DemiBold))
        p.setPen(theme.text(0.96))
        p.drawText(QtCore.QRectF(nx, 4, nw, 18),
                   Qt.AlignmentFlag.AlignVCenter | Qt.AlignmentFlag.AlignLeft,
                   QtGui.QFontMetrics(p.font()).elidedText(self.name, Qt.TextElideMode.ElideRight, int(nw)))
        p.setFont(ui_font(10.5))
        p.setPen(theme.text(0.62))
        p.drawText(QtCore.QRectF(nx, 21, nw, 16),
                   Qt.AlignmentFlag.AlignVCenter | Qt.AlignmentFlag.AlignLeft,
                   f"专注 {self.focus} 分钟 · 休息 {self.brk} 分钟")
        if self.active:
            p.setFont(ui_font(10.5, W.Medium))
            p.setPen(theme.text(0.75))
            p.drawText(QtCore.QRectF(r.width() - right_pad - tw, 0, tw, r.height()),
                       Qt.AlignmentFlag.AlignVCenter | Qt.AlignmentFlag.AlignRight, "使用中")
        # 右侧编辑按钮
        er = QtCore.QRectF(r.width() - 30, (r.height() - 26) / 2, 26, 26)
        if self._hover_edit:
            p.setPen(Qt.PenStyle.NoPen)
            p.setBrush(theme.hover())
            p.drawRoundedRect(er, 13, 13)
        p.setFont(icon_font(11))
        p.setPen(theme.text(0.72 if self._hover_edit else 0.48))
        p.drawText(er, Qt.AlignmentFlag.AlignCenter, G.SLIDERS)


class PresetListView(QtWidgets.QWidget, Themed):
    """岛内二级列表页：类似 WLAN 页面，一行一个预设，底部添加新预设。"""

    back_requested = QtCore.Signal()
    add_requested = QtCore.Signal()
    select_requested = QtCore.Signal(int)
    edit_requested = QtCore.Signal(int)

    def __init__(self, parent=None):
        super().__init__(parent)
        self._rows: list[PresetRow] = []
        self._build_ui()

    def _build_ui(self):
        back = IconButton(G.CHEVRON_LEFT, 28, 13, "返回")
        back.clicked.connect(self.back_requested)
        title = Label("番茄钟预设", 14.5, W.DemiBold)
        hint = Label("点击预设即可切换，右侧按钮可编辑", 10.5, level=3)
        self.rows_host = QtWidgets.QWidget()
        self.rows_lay = vbox(spacing=2, margins=(0, 0, 0, 0))
        self.rows_host.setLayout(self.rows_lay)
        self.btn_add = PillButton("添加新预设", G.ADD, height=30)
        self.btn_add.clicked.connect(self.add_requested)
        self.setLayout(vbox(
            hbox(back, title, None, spacing=4),
            self.rows_host,
            hint,
            hbox(self.btn_add, None),
            spacing=5, margins=(12, 10, 12, 10),
        ))

    def set_data(self, presets: list[dict], active: int):
        while self.rows_lay.count():
            item = self.rows_lay.takeAt(0)
            w = item.widget()
            if w is not None:
                w.setParent(None)
                w.deleteLater()
        self._rows = []
        presets = [dict(p) for p in (presets or [])]
        active = max(0, min(len(presets) - 1, int(active))) if presets else 0
        for i, p in enumerate(presets):
            row = PresetRow(i, str(p.get("name") or f"预设 {i + 1}"),
                            int(p.get("focus", 25)), int(p.get("break", 5)), i == active)
            row.select_requested.connect(self.select_requested)
            row.edit_requested.connect(self.edit_requested)
            self.rows_lay.addWidget(row)
            self._rows.append(row)
        if not presets:
            empty = Label("还没有预设，先添加一组吧", 11.5, level=3, align=Qt.AlignmentFlag.AlignCenter)
            empty.setFixedHeight(74)
            self.rows_lay.addWidget(empty)
        can_add = len(presets) < 6
        self.btn_add.setEnabled(can_add)
        self.btn_add.set_text("添加新预设" if can_add else "已达最多 6 组")
        self.rows_lay.addStretch(1)


class PresetEditView(QtWidgets.QWidget, Themed):
    """岛内三级编辑页：修改名称 / 专注时长 / 休息时长，保存或删除。"""

    back_requested = QtCore.Signal()
    saved = QtCore.Signal()
    deleted = QtCore.Signal()

    def __init__(self, ctx, parent=None):
        super().__init__(parent)
        self.ctx = ctx
        self.index = -1
        self._presets: list[dict] = []
        self._build_ui()

    def _build_ui(self):
        back = IconButton(G.CHEVRON_LEFT, 28, 13, "返回")
        back.clicked.connect(self.back_requested)
        self.title = Label("编辑预设", 14.5, W.DemiBold)
        self.name_edit = LineEdit("预设名称")
        self.name_edit.setMaxLength(12)
        self.name_edit.focus_wanted.connect(self._request_focus)
        self.name_edit.returnPressed.connect(self._save)
        self.focus_step = MiniStepper(25, 1, 180, 5)
        self.break_step = MiniStepper(5, 1, 60, 1)

        form = Card(radius=14)
        form.setLayout(vbox(
            Label("名称", 10.5, level=3),
            self.name_edit,
            hbox(Label("专注时长", 12), None, self.focus_step, spacing=4),
            hbox(Label("休息时长", 12), None, self.break_step, spacing=4),
            spacing=7, margins=(12, 10, 12, 10),
        ))
        self.btn_delete = PillButton("删除", G.TRASH, height=30)
        self.btn_delete.clicked.connect(self._delete)
        self.btn_save = PillButton("保存", G.CHECK, height=30, primary=True)
        self.btn_save.clicked.connect(self._save)
        self.setLayout(vbox(
            hbox(back, self.title, None, spacing=4),
            form,
            hbox(self.btn_delete, None, self.btn_save, spacing=8),
            spacing=8, margins=(12, 10, 12, 10),
        ))

    def _request_focus(self):
        p = self.parentWidget()
        while p is not None:
            if hasattr(p, "want_focus"):
                p.want_focus()
                break
            p = p.parentWidget()

    def load(self, index: int, presets: list[dict]):
        self.index = int(index)
        self._presets = [dict(p) for p in (presets or [])]
        if 0 <= self.index < len(self._presets):
            cur = self._presets[self.index]
            self.title.setText("编辑预设")
            self.name_edit.setText(str(cur.get("name") or f"预设 {self.index + 1}"))
            self.focus_step.set_value(int(cur.get("focus", 25)))
            self.break_step.set_value(int(cur.get("break", 5)))
            self.btn_delete.show()
        else:
            self.title.setText("新建预设")
            self.name_edit.setText(f"预设 {len(self._presets) + 1}")
            self.focus_step.set_value(25)
            self.break_step.set_value(5)
            self.btn_delete.hide()

    def _save(self):
        name = self.name_edit.text().strip() or (f"预设 {self.index + 1}" if self.index >= 0 else f"预设 {len(self._presets) + 1}")
        item = {"name": name[:12], "focus": int(self.focus_step.value), "break": int(self.break_step.value)}
        presets = [dict(p) for p in self._presets]
        active = self.ctx.focus.active_preset_index() if hasattr(self.ctx, "focus") else 0
        if 0 <= self.index < len(presets):
            presets[self.index] = item
        else:
            presets.append(item)
            if len(presets) == 1:
                active = 0
        self.ctx.focus.save_presets(presets, active)
        self.saved.emit()

    def _delete(self):
        presets = [dict(p) for p in self._presets]
        if not (0 <= self.index < len(presets)):
            return
        presets.pop(self.index)
        active = self.ctx.focus.active_preset_index()
        if active >= len(presets):
            active = max(0, len(presets) - 1)
        elif active > self.index:
            active -= 1
        self.ctx.focus.save_presets(presets, active)
        self.deleted.emit()

class FocusPage(Page):
    key, glyph, title, height = "focus", G.TIMER, "专注", 252

    def __init__(self, ctx):
        super().__init__(ctx)
        self._detail_height = 372

        # ---- 左侧：番茄钟 ----
        pomo_card = Card(radius=18)
        self.ring = PomodoroRing()
        self.btn_toggle = PillButton("开始专注", G.PLAY, height=30, primary=True)
        self.btn_reset = IconButton(G.REFRESH, 30, 13, "重置番茄钟")
        self.btn_skip = IconButton(G.NEXT, 30, 13, "切换专注 / 休息")
        self.pomo_count = Label("今日完成 0 个番茄", 11.5, level=3, align=Qt.AlignmentFlag.AlignCenter)
        self.btn_done_todo = PillButton("标记待办完成", G.CHECK, height=24)
        self.btn_done_todo.setToolTip("把本轮专注关联的待办标记为已完成")
        self.btn_done_todo.clicked.connect(ctx.focus.complete_linked_todo)
        self.btn_done_todo.hide()
        self.btn_toggle.clicked.connect(ctx.focus.toggle_pomodoro)
        self.btn_reset.clicked.connect(ctx.focus.reset_pomodoro)
        self.btn_skip.clicked.connect(ctx.focus.skip_phase)

        self.preset_bar = PresetBar()
        self.preset_bar.select_requested.connect(ctx.focus.select_preset)
        self.preset_bar.edit_requested.connect(self._open_preset_list)

        pomo_card.setFixedWidth(226)
        pomo_card.setLayout(vbox(
            hbox(None, self.ring, None),
            hbox(None, self.btn_toggle, self.btn_reset, self.btn_skip, None, spacing=6),
            self.pomo_count,
            self.btn_done_todo,
            self.preset_bar,
            spacing=6, margins=(12, 10, 12, 10),
        ))
        ctx.focus.session_finished.connect(lambda _res: self.set_data(ctx.focus.snapshot()))
        ctx.focus.changed.connect(lambda _d: self._sync_linked_todo())
        self.preset_bar.set_data(ctx.focus.presets(), ctx.focus.active_preset_index())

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
        main_view = QtWidgets.QWidget()
        main_view.setLayout(hbox(pomo_card, (right, 1), spacing=10))
        self.list_view = PresetListView()
        self.edit_view = PresetEditView(ctx)
        self.stack = QtWidgets.QStackedWidget()
        self.stack.addWidget(main_view)
        self.stack.addWidget(self.list_view)
        self.stack.addWidget(self.edit_view)
        self.setLayout(vbox(self.stack, margins=(0, 0, 0, 0)))

        self.list_view.back_requested.connect(self._back_to_main)
        self.list_view.add_requested.connect(self._open_add_preset)
        self.list_view.select_requested.connect(self._select_preset)
        self.list_view.edit_requested.connect(self._open_edit_preset)
        self.edit_view.back_requested.connect(self._open_preset_list)
        self.edit_view.saved.connect(self._open_preset_list)
        self.edit_view.deleted.connect(self._open_preset_list)
        self._refresh_presets()

        ctx.focus.changed.connect(self.set_data)

    def _set_page_height(self, h: int):
        if self.height != h:
            self.set_height(h)

    def _refresh_presets(self):
        presets = self.ctx.focus.presets()
        active = self.ctx.focus.active_preset_index()
        self.preset_bar.set_data(presets, active)
        self.list_view.set_data(presets, active)

    def _open_preset_list(self):
        self._refresh_presets()
        self.stack.setCurrentWidget(self.list_view)
        self._set_page_height(self._detail_height)

    def _back_to_main(self):
        self.stack.setCurrentIndex(0)
        self._set_page_height(252)

    def _select_preset(self, index: int):
        self.ctx.focus.select_preset(index)
        self._refresh_presets()

    def _open_add_preset(self):
        self.edit_view.load(-1, self.ctx.focus.presets())
        self.stack.setCurrentWidget(self.edit_view)
        self._set_page_height(self._detail_height)

    def _open_edit_preset(self, index: int):
        self.edit_view.load(index, self.ctx.focus.presets())
        self.stack.setCurrentWidget(self.edit_view)
        self._set_page_height(self._detail_height)

    def on_hide(self):
        super().on_hide()
        if self.stack.currentIndex() != 0:
            self.stack.setCurrentIndex(0)
            self._set_page_height(252)

    def _sync_presets(self, d: dict):
        presets = d.get("presets") or self.ctx.focus.presets()
        active = int(d.get("active_preset", self.ctx.focus.active_preset_index()))
        self.preset_bar.set_data(presets, active)
        self.list_view.set_data(presets, active)

    def _sync_linked_todo(self):
        f = getattr(self.ctx, "focus", None)
        tid = str(getattr(f, "linked_todo_id", "") or "") if f is not None else ""
        last = getattr(f, "last_session", {}) if f is not None else {}
        can_mark = bool(tid and last and not last.get("todo_done"))
        self.btn_done_todo.setVisible(can_mark)
        if can_mark:
            text = str(getattr(f, "linked_todo_text", "") or "")
            self.btn_done_todo.setText("标记「" + (text[:8] or "待办") + "」完成" if text else "标记待办完成")

    def set_data(self, d: dict):
        if not d:
            return
        self._sync_presets(d)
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
        last = d.get("last_session") or {}
        extra = ""
        if last.get("focus_s"):
            extra = f" · 上次专注 {max(1, int(round(float(last.get('focus_s') or 0) / 60.0)))} 分钟"
        linked_text = str(d.get("linked_todo_text") or "")
        if linked_text:
            extra += f" · 待办：{linked_text[:12]}"
        if extra:
            self.pomo_count.setText(self.pomo_count.text() + extra)
        self._sync_linked_todo()

        wml = int(d.get("water_ml", 0))
        wgoal = max(1, int(d.get("water_goal", 2000)))
        cup = int(d.get("water_cup", 250))
        self.water_val.setText(f"{wml} / {wgoal} ml")
        self.water_bar.set_frac(wml / wgoal)
        self.btn_water.set_text(f"+{cup} ml 喝一杯")
        w_on = bool(d.get("water_enabled", True))
        if not w_on:
            self.water_sub.setText("喝水提醒已关闭")
        elif wml >= wgoal:
            self.water_sub.setText("今日饮水目标已达成")
        else:
            mins = max(0, (int(d.get("water_next_s", 0)) + 59) // 60)
            self.water_sub.setText(f"约 {mins} 分钟后提醒")
        self.btn_water.setEnabled(w_on)

        s_on = bool(d.get("sit_enabled", True))
        sit_m = int(d.get("sit_s", 0)) // 60 if s_on else 0
        goal_m = max(1, int(d.get("sit_goal_s", 3600)) // 60)
        self.sit_val.setText(f"{sit_m} / {goal_m} 分钟")
        self.sit_bar.set_frac(sit_m / goal_m)
        if not s_on:
            self.sit_sub.setText("久坐提醒已关闭")
        else:
            rem_m = max(0, goal_m - sit_m)
            self.sit_sub.setText(f"还有 {rem_m} 分钟提醒" if rem_m else "建议起身活动一下")
        self.btn_snooze.setEnabled(s_on)
        self.btn_stand.setEnabled(s_on)

    def on_show(self):
        super().on_show()
        self.set_data(self.ctx.focus.snapshot())
