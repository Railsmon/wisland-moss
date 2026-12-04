# -*- coding: utf-8 -*-
"""日程页面：月历视图 + 事件列表 + 新增 / 删除，支持导入 .ics。"""
from __future__ import annotations

import calendar
from datetime import datetime, timedelta

from PySide6 import QtCore, QtGui, QtWidgets

from ..theme import G, W, theme, ui_font
from ..widgets import Card, IconButton, Label, LineEdit, PillButton, ScrollArea, hbox, painter, vbox
from .base import Page

Qt = QtCore.Qt

_WEEK = ["一", "二", "三", "四", "五", "六", "日"]


class DayCell(QtWidgets.QWidget):
    """月历里的一个日期格子。"""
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
        self.btn_prev.clicked.connect(lambda: self._shift_month(-1))
        self.btn_next.clicked.connect(lambda: self._shift_month(1))
        self.btn_today.clicked.connect(self._go_today)
        self.btn_ics.clicked.connect(self._import_ics)

        head_card = Card(radius=16)
        head_card.setLayout(hbox(self.btn_prev, self.lbl_month, self.btn_next, None,
                                 self.btn_today, self.btn_ics, spacing=6, margins=(10, 6, 10, 6)))

        # ---- 星期头 ----
        self._week_lay = QtWidgets.QHBoxLayout()
        self._week_lay.setContentsMargins(2, 0, 2, 0)
        self._week_lay.setSpacing(2)
        for w in _WEEK:
            lbl = Label(w, 11, W.Medium, level=3, align=Qt.AlignmentFlag.AlignCenter)
            lbl.setFixedSize(40, 18)
            self._week_lay.addWidget(lbl)
        week_row = QtWidgets.QWidget()
        week_row.setLayout(self._week_lay)

        # ---- 月历网格 ----
        self._grid = QtWidgets.QGridLayout()
        self._grid.setContentsMargins(2, 2, 2, 2)
        self._grid.setHorizontalSpacing(2)
        self._grid.setVerticalSpacing(2)
        grid_wrap = QtWidgets.QWidget()
        grid_wrap.setLayout(self._grid)
        cal_card = Card(radius=16)
        cal_card.setLayout(vbox(week_row, grid_wrap, spacing=2, margins=(8, 8, 8, 10)))

        # ---- 事件列表 ----
        self.lbl_events = Label("", 12.5, W.DemiBold)
        self.scroll = ScrollArea()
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
        while self._grid.count():
            it = self._grid.takeAt(0)
            if it.widget():
                it.widget().deleteLater()

        cal = calendar.Calendar(firstweekday=0)
        weeks = cal.monthdayscalendar(self._year, self._month)
        ev_days = set()
        for ev in self.ctx.schedule.events():
            s = ev.get("start", "") or ""
            if s.startswith(f"{self._year:04d}-{self._month:02d}-"):
                ev_days.add(int(s[8:10]))

        today = datetime.now()
        for r, week in enumerate(weeks):
            for c, day in enumerate(week):
                cell = DayCell(day, day in ev_days, (self._year == today.year and self._month == today.month and day == today.day))
                cell.set_selected(self._sel.year == self._year and self._sel.month == self._month and self._sel.day == day)
                cell.clicked.connect(self._pick_day)
                self._grid.addWidget(cell, r, c)
        self._refresh_events()

    def _pick_day(self, day: int):
        if not day:
            return
        self._sel = datetime(self._year, self._month, day)
        self._rebuild()

    # ---------------- 事件列表 ----------------
    def _refresh_events(self):
        while self.list_lay.count():
            it = self.list_lay.takeAt(0)
            if it.widget():
                it.widget().deleteLater()
        evs = self._events_on(self._sel)
        self.lbl_events.setText(f"{self._sel.strftime('%m 月 %d 日')} · {len(evs)} 个日程")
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
