# -*- coding: utf-8 -*-
"""日程页面：月历视图 + 事件列表 + 新增 / 删除，支持导入 .ics。"""
from __future__ import annotations

import calendar
from datetime import datetime, timedelta

from PySide6 import QtCore, QtGui, QtWidgets

from ..theme import G, W, theme, ui_font
from ..widgets import (Card, IconButton, Label, LineEdit, PillButton, ScrollArea, Themed,
                       hbox, painter, vbox)
from .base import Page

Qt = QtCore.Qt

_WEEK = ["一", "二", "三", "四", "五", "六", "日"]


class MonthGrid(QtWidgets.QWidget, Themed):
    """自绘月历：7 列等分填满宽度，最多 6 行固定行高（换月高度不跳、也不会把卡片撑破）。"""
    clicked = QtCore.Signal(int)   # day（0 = 空白格）
    ROW_H = 27
    HEAD_H = 20

    def __init__(self, parent=None):
        super().__init__(parent)
        self.year = datetime.now().year
        self.month = datetime.now().month
        self.sel = datetime.now()
        self.today = datetime.now()
        self.ev_days: set[int] = set()
        self._weeks: list[list[int]] = []
        self._hover: tuple[int, int] | None = None
        self.setMouseTracking(True)
        self.setAttribute(Qt.WidgetAttribute.WA_Hover)
        self.setMinimumHeight(self.HEAD_H + 6 * self.ROW_H)
        self.setSizePolicy(QtWidgets.QSizePolicy.Policy.Expanding, QtWidgets.QSizePolicy.Policy.Fixed)
        self._hook_theme()

    def set_month(self, year: int, month: int, sel: datetime, ev_days: set[int], today: datetime):
        self.year, self.month, self.sel = year, month, sel
        self.ev_days = set(ev_days)
        self.today = today
        self._weeks = calendar.Calendar(firstweekday=0).monthdayscalendar(year, month)
        while len(self._weeks) < 6:
            self._weeks.append([0] * 7)
        self._weeks = self._weeks[:6]
        # 空出来的格子填相邻月份的日期（淡显），让整块网格"填满"不显空
        self._ghost: dict[tuple[int, int], int] = {}
        first = datetime(year, month, 1)
        lead = first.weekday()
        total = len(self._weeks) * 7
        for i in range(total):
            r, c = divmod(i, 7)
            if self._weeks[r][c]:
                continue
            d = first + timedelta(days=i - lead)
            if d.month != month:
                self._ghost[(r, c)] = d.day
        self.update()

    def sizeHint(self):
        return QtCore.QSize(300, self.HEAD_H + 6 * self.ROW_H)

    def minimumSizeHint(self):
        return QtCore.QSize(210, self.HEAD_H + 6 * self.ROW_H)

    # ---------------- 命中 ----------------
    def _cell_at(self, pos: QtCore.QPoint) -> tuple[int, int] | None:
        if self.width() <= 0 or pos.y() < self.HEAD_H:
            return None
        cw = self.width() / 7.0
        r = int((pos.y() - self.HEAD_H) // self.ROW_H)
        c = int(pos.x() // cw)
        if 0 <= r < len(self._weeks) and 0 <= c < 7:
            return r, c
        return None

    def mouseMoveEvent(self, e):
        cell = self._cell_at(e.position().toPoint())
        if cell is not None and not self._weeks[cell[0]][cell[1]]:
            cell = None
        if cell != self._hover:
            self._hover = cell
            self.update()

    def leaveEvent(self, e):
        if self._hover is not None:
            self._hover = None
            self.update()

    def mouseReleaseEvent(self, e):
        if e.button() == Qt.MouseButton.LeftButton:
            cell = self._cell_at(e.position().toPoint())
            if cell is not None and self._weeks[cell[0]][cell[1]]:
                self.clicked.emit(self._weeks[cell[0]][cell[1]])

    # ---------------- 绘制 ----------------
    def paintEvent(self, e):
        p = painter(self)
        w = self.width()
        cw = w / 7.0
        p.setFont(ui_font(10.5, W.Medium))
        for i, name in enumerate(_WEEK):
            r = QtCore.QRectF(i * cw, 0, cw, self.HEAD_H)
            p.setPen(theme.text3(1.0) if i >= 5 else theme.text3(0.85))
            p.drawText(r, Qt.AlignmentFlag.AlignCenter, name)

        today = self.today
        sel = self.sel
        p.setFont(ui_font(12.5, W.Medium, num=True))
        for row, week in enumerate(self._weeks):
            for col in range(7):
                rect = QtCore.QRectF(col * cw + 2, self.HEAD_H + row * self.ROW_H + 1.5, cw - 4, self.ROW_H - 3)
                day = week[col]
                if not day:
                    ghost = self._ghost.get((row, col))
                    if ghost:
                        p.setPen(theme.text3(0.55))
                        p.drawText(rect, Qt.AlignmentFlag.AlignCenter, str(ghost))
                    continue
                is_sel = (sel.year == self.year and sel.month == self.month and sel.day == day)
                is_today = (today.year == self.year and today.month == self.month and today.day == day)
                p.setPen(Qt.PenStyle.NoPen)
                if is_sel:
                    p.setBrush(theme.accent)
                    p.drawRoundedRect(rect, rect.height() / 2, rect.height() / 2)
                elif self._hover is not None and self._hover == (row, col):
                    p.setBrush(theme.hover())
                    p.drawRoundedRect(rect, rect.height() / 2, rect.height() / 2)
                elif is_today:
                    c = theme.accent
                    c.setAlphaF(0.18)
                    p.setBrush(c)
                    p.drawRoundedRect(rect, rect.height() / 2, rect.height() / 2)

                if is_sel:
                    p.setPen(theme.on_fg())
                elif is_today:
                    p.setPen(theme.accent)
                elif col >= 5:
                    p.setPen(theme.text2())
                else:
                    p.setPen(theme.text(0.9))
                p.drawText(rect, Qt.AlignmentFlag.AlignCenter, str(day))

                if day in self.ev_days:
                    p.setPen(Qt.PenStyle.NoPen)
                    p.setBrush(theme.on_fg(0.85) if is_sel else theme.accent)
                    p.drawEllipse(QtCore.QPointF(rect.center().x(), rect.bottom() - 3.2), 2.0, 2.0)
        p.end()


class DayCell(QtWidgets.QWidget):
    """月历里的一个日期格子（保留给旧调用点，页面已改用 MonthGrid）。"""
    clicked = QtCore.Signal(int)   # day

    def __init__(self, day: int, has_events: bool, is_today: bool, parent=None):
        super().__init__(parent)
        self.day = day
        self.has_events = has_events
        self.is_today = is_today
        self.selected = False
        self.setFixedSize(40, 32)
        self.setCursor(Qt.CursorShape.PointingHandCursor)

    def set_selected(self, on: bool):
        if on != self.selected:
            self.selected = on
            self.update()

    def mouseReleaseEvent(self, e):
        if self.day and e.button() == Qt.MouseButton.LeftButton:
            self.clicked.emit(self.day)

    def paintEvent(self, e):
        p = painter(self)
        r = QtCore.QRectF(self.rect()).adjusted(3, 2, -3, -2)
        p.setPen(Qt.PenStyle.NoPen)
        if self.selected:
            p.setBrush(theme.accent)
            p.drawRoundedRect(r, 8, 8)
        p.setFont(ui_font(12, W.Medium, num=True))
        if self.selected:
            p.setPen(theme.on_fg())
        elif self.is_today:
            p.setPen(theme.accent)
        else:
            p.setPen(theme.text(0.85) if self.day else theme.text(0.3))
        if self.day:
            p.drawText(r, Qt.AlignmentFlag.AlignCenter, str(self.day))
        if self.has_events and not self.selected:
            p.setPen(Qt.PenStyle.NoPen)
            p.setBrush(theme.accent)
            p.drawEllipse(QtCore.QPointF(r.center().x(), r.bottom() - 3), 2.0, 2.0)


class SchedulePage(Page):
    key, glyph, title, height = "schedule", G.CALENDAR, "日程", 340

    def __init__(self, ctx):
        super().__init__(ctx)
        self.ctx = ctx
        self._today = datetime.now()
        self._year = self._today.year
        self._month = self._today.month
        self._sel = self._today

        # ---- 顶部：月份导航 + 导入 ----
        self.lbl_month = Label("", 14, W.DemiBold)
        self.btn_prev = IconButton(G.PREV, 28, 12, "上月")
        self.btn_next = IconButton(G.NEXT, 28, 12, "下月")
        self.btn_today = PillButton("今天", height=26)
        self.btn_ics = PillButton("导入 .ics", height=26)
        self.btn_ics.setMinimumWidth(94)
        self.btn_prev.clicked.connect(lambda: self._shift_month(-1))
        self.btn_next.clicked.connect(lambda: self._shift_month(1))
        self.btn_today.clicked.connect(self._go_today)
        self.btn_ics.clicked.connect(self._import_ics)

        head_card = Card(radius=16)
        head_card.setLayout(hbox(self.btn_prev, self.lbl_month, self.btn_next, None,
                                 self.btn_today, self.btn_ics, spacing=6, margins=(10, 6, 10, 6)))

        # ---- 月历（自绘网格：7 列等分，宽度自适应）----
        self.grid = MonthGrid()
        self.grid.clicked.connect(self._pick_day)
        cal_card = Card(radius=16)
        cal_card.setLayout(vbox(self.grid, spacing=0, margins=(10, 6, 10, 8)))

        # ---- 事件列表 ----
        self.lbl_events = Label("", 12.5, W.DemiBold)
        self.scroll = ScrollArea()
        self.scroll.setMinimumHeight(96)
        self.list_lay = QtWidgets.QVBoxLayout(self.scroll.inner)
        self.list_lay.setContentsMargins(0, 0, 0, 0)
        self.list_lay.setSpacing(6)

        # ---- 新增表单 ----
        self.ed_title = LineEdit("事件标题")
        self.ed_date = LineEdit(self._today.strftime("%Y-%m-%d"))
        self.ed_date.setFixedWidth(110)
        self.ed_time = LineEdit("09:00")
        self.ed_time.setFixedWidth(70)
        self.btn_add = PillButton("添加", G.ADD, height=32, primary=True)
        self.btn_add.clicked.connect(self._add)
        self.ed_title.returnPressed.connect(self._add)
        form = Card(radius=16)
        form.setLayout(vbox(
            hbox(self.ed_title, self.ed_date, self.ed_time, self.btn_add, spacing=6, margins=(10, 8, 10, 8)),
            spacing=0,
        ))

        self.setLayout(vbox(
            head_card,
            cal_card,
            self.lbl_events,
            (self.scroll, 1),
            form,
            spacing=8, margins=(14, 12, 14, 12),
        ))

        self.ctx.schedule.changed.connect(lambda _: self._rebuild())
        self._rebuild()

    # ---------------- 月历 ----------------
    def _shift_month(self, delta: int):
        m = self._month + delta
        y = self._year
        while m < 1:
            m += 12
            y -= 1
        while m > 12:
            m -= 12
            y += 1
        self._year, self._month = y, m
        self._rebuild()

    def _go_today(self):
        self._today = datetime.now()
        self._year, self._month = self._today.year, self._today.month
        self._sel = self._today
        self._rebuild()

    def _events_on(self, d: datetime) -> list[dict]:
        key = d.strftime("%Y-%m-%d")
        out = []
        for ev in self.ctx.schedule.events():
            if (ev.get("start", "") or "").startswith(key):
                out.append(ev)
        return out

    def _rebuild(self):
        self.lbl_month.setText(f"{self._year} 年 {self._month} 月")
        ev_days = set()
        for ev in self.ctx.schedule.events():
            s = ev.get("start", "") or ""
            if s.startswith(f"{self._year:04d}-{self._month:02d}-"):
                try:
                    ev_days.add(int(s[8:10]))
                except ValueError:
                    pass
        self.grid.set_month(self._year, self._month, self._sel, ev_days, datetime.now())
        self._refresh_events()
        self._sync_height()

    def _sync_height(self):
        """页面高度按内容算，避免月历最后一行被裁掉（以前固定 340 撑不住）。"""
        lay = self.layout()
        if lay is None:
            return
        lay.activate()
        h = lay.minimumSize().height()
        if h and abs(h - self.height) >= 2:
            self.set_height(h)

    def _pick_day(self, day: int):
        if not day:
            return
        self._sel = datetime(self._year, self._month, day)
        self._rebuild()

    # ---------------- 事件列表 ----------------
    def _week_name(self, d: datetime) -> str:
        return "周" + _WEEK[d.weekday()]

    def _refresh_events(self):
        while self.list_lay.count():
            it = self.list_lay.takeAt(0)
            if it.widget():
                it.widget().deleteLater()
        evs = self._events_on(self._sel)
        self.lbl_events.setText(
            f"{self._sel.strftime('%m 月 %d 日')} · {self._week_name(self._sel)} · {len(evs)} 个日程")
        if not evs:
            empty = Label("这一天没有日程", 12.5, level=3)
            empty.setContentsMargins(4, 12, 4, 12)
            self.list_lay.addWidget(empty)
        for ev in evs:
            self.list_lay.addWidget(self._event_row(ev))
        self.list_lay.addStretch(1)

    def _event_row(self, ev: dict) -> QtWidgets.QWidget:
        eid = ev.get("id", "")
        st = ev.get("start", "") or ""
        tm = st[11:16] if len(st) >= 16 else "全天"
        title = Label(ev.get("title", ""), 13, W.Medium)
        title.setSizePolicy(QtWidgets.QSizePolicy.Policy.Expanding, QtWidgets.QSizePolicy.Policy.Fixed)
        tml = Label(tm, 12, W.DemiBold, num=True, color=theme.accent)
        tml.setFixedWidth(44)
        rm = IconButton(G.TRASH, 22, 11, "删除")
        rm.clicked.connect(lambda: self.ctx.schedule.remove(eid))
        row = Card(radius=14)
        row.setLayout(hbox(tml, (title, 1), rm, spacing=6, margins=(10, 7, 6, 7)))
        return row

    # ---------------- 新增 / 导入 ----------------
    def _add(self):
        title = self.ed_title.text().strip()
        if not title:
            return
        d = (self.ed_date.text().strip() or self._sel.strftime("%Y-%m-%d"))
        t = (self.ed_time.text().strip() or "09:00")
        start = f"{d} {t}" if not t.lower().startswith(("全", "all")) else d
        self.ctx.schedule.add(title, start)
        self.ed_title.clear()
        self._sel = self._parse_sel(d) or self._sel
        self._rebuild()

    @staticmethod
    def _parse_sel(d: str) -> datetime | None:
        try:
            return datetime.strptime(d, "%Y-%m-%d")
        except ValueError:
            return None

    def _import_ics(self):
        p, _ = QtWidgets.QFileDialog.getOpenFileName(self, "选择 .ics 日历文件", "", "iCalendar (*.ics);;所有文件 (*.*)")
        if not p:
            return
        n = self.ctx.schedule.import_ics(p)
        QtWidgets.QMessageBox.information(self, "导入完成", f"已导入 {n} 个日程。")
        self._rebuild()

    def on_show(self):
        super().on_show()
        self._rebuild()
        QtCore.QTimer.singleShot(0, self._sync_height)
