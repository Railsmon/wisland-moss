# -*- coding: utf-8 -*-
"""待办页面：新增、完成、置顶、删除待办事项。"""
from __future__ import annotations

import re
from datetime import datetime

from PySide6 import QtCore, QtGui, QtWidgets

from ..theme import G, W, theme, ui_font
from ..widgets import Card, IconButton, Label, LineEdit, PillButton, ScrollArea, hbox, vbox
from .base import Page

Qt = QtCore.Qt


def _norm_due(s: str) -> str:
    """把「12-05 18:00」这类简写补全年份，方便服务解析。"""
    s = (s or "").strip()
    if not s:
        return ""
    m = re.fullmatch(r"(\d{1,2})-(\d{1,2})(?:\s+(\d{1,2}):(\d{2}))?", s)
    if m:
        y = datetime.now().year
        mo, d = int(m.group(1)), int(m.group(2))
        hh = int(m.group(3) or 0)
        mm = int(m.group(4) or 0)
        return f"{y:04d}-{mo:02d}-{d:02d} {hh:02d}:{mm:02d}"
    return s


class TodoPage(Page):
    key, glyph, title, height = "todo", G.TASKS, "待办", 300

    def __init__(self, ctx):
        super().__init__(ctx)
        self.ctx = ctx

        self.ed_text = LineEdit("写一个待办…")
        self.ed_due = LineEdit("到期(可选)")
        self.ed_due.setFixedWidth(120)
        self.btn_add = PillButton("添加", G.ADD, height=32, primary=True)
        self.btn_add.clicked.connect(self._add)
        self.ed_text.returnPressed.connect(self._add)
        self.ed_due.returnPressed.connect(self._add)

        input_card = Card(radius=16)
        input_card.setLayout(vbox(
            hbox(self.ed_text, self.ed_due, self.btn_add, spacing=6, margins=(10, 8, 10, 8)),
            spacing=0,
        ))

        self.scroll = ScrollArea()
        self.list_lay = QtWidgets.QVBoxLayout(self.scroll.inner)
        self.list_lay.setContentsMargins(0, 0, 0, 0)
        self.list_lay.setSpacing(6)

        self.lbl_count = Label("", 11.5, level=3)
        self.btn_clear = PillButton("清除已完成", height=28)

        def _clear():
            self.ctx.todo.clear_done()
        self.btn_clear.clicked.connect(_clear)

        self.setLayout(vbox(
            input_card,
            (self.scroll, 1),
            hbox(self.lbl_count, None, self.btn_clear, spacing=8),
            spacing=8, margins=(14, 12, 14, 12),
        ))
        self.ctx.todo.changed.connect(self._rebuild)
        self._rebuild(self.ctx.todo.items())

    def _add(self):
        text = self.ed_text.text().strip()
        if not text:
            return
        self.ctx.todo.add(text, _norm_due(self.ed_due.text()))
        self.ed_text.clear()
        self.ed_due.clear()

    def _rebuild(self, items=None):
        items = items if items is not None else self.ctx.todo.items()
        while self.list_lay.count():
            it = self.list_lay.takeAt(0)
            if it.widget():
                it.widget().deleteLater()

        pending = [i for i in items if not i.get("done")]
        done = [i for i in items if i.get("done")]
        pending.sort(key=lambda i: (not i.get("pinned"), i.get("due") or "9999", i.get("created", "")))
        done.sort(key=lambda i: i.get("created", ""), reverse=True)

        if not items:
            empty = Label("还没有待办，输入内容后点「添加」", 12.5, level=3)
            empty.setContentsMargins(4, 20, 4, 20)
            self.list_lay.addWidget(empty)
        else:
            for i in pending + done:
                self.list_lay.addWidget(self._row(i))

        n_pending = len(pending)
        self.lbl_count.setText(f"{n_pending} 项待办" + (f" · {len(done)} 项已完成" if done else ""))
        self.btn_clear.setEnabled(bool(done))

    def _row(self, it: dict) -> QtWidgets.QWidget:
        item_id = it.get("id", "")
        done = bool(it.get("done"))

        chk = IconButton(G.CHECK, 24, 12, "标记完成 / 未完成", filled=True)
        chk.set_active(done)
        chk.clicked.connect(lambda: self.ctx.todo.toggle(item_id))

        text = it.get("text", "")
        lbl = Label(text, 13, W.Medium if not done else W.Normal, level=1 if not done else 3)
        lbl.setSizePolicy(QtWidgets.QSizePolicy.Policy.Expanding, QtWidgets.QSizePolicy.Policy.Fixed)
        due = it.get("due", "") or ""
        due_lbl = Label(f"🕓 {due}" if due else "", 10.5, level=3, num=True)

        def _start_focus():
            focus = getattr(self.ctx, "focus", None)
            if focus is None:
                return
            if hasattr(focus, "start_focus_for_todo"):
                focus.start_focus_for_todo(item_id, text)
            else:
                focus.start_focus()
            isl = getattr(self.ctx, "island", None)
            if isl is not None and hasattr(isl, "expand"):
                isl.expand("focus")

        focus_btn = IconButton(G.TIMER, 22, 11, "为此待办开始专注")
        focus_btn.setEnabled(not done)
        focus_btn.clicked.connect(_start_focus)

        pin = IconButton(G.PIN, 22, 11, "置顶 / 取消置顶")
        pin.set_active(bool(it.get("pinned")))
        pin.clicked.connect(lambda: self.ctx.todo.pin(item_id))
        rm = IconButton(G.TRASH, 22, 11, "删除")
        rm.clicked.connect(lambda: self.ctx.todo.remove(item_id))

        row = Card(radius=14)
        body = hbox(chk, (vbox(lbl, due_lbl, spacing=1), 1), focus_btn, pin, rm, spacing=6, margins=(8, 6, 6, 6))
        row.setLayout(body)
        return row

    def on_show(self):
        super().on_show()
        self._rebuild(self.ctx.todo.items())
