# -*- coding: utf-8 -*-
from __future__ import annotations

from PySide6 import QtCore, QtWidgets


class Page(QtWidgets.QWidget):
    key = "page"
    glyph = ""
    title = "页面"
    height = 300

    def __init__(self, ctx=None):
        super().__init__()
        self.ctx = ctx
        self.island = None
        self.active = False

    def preferred_height(self) -> int:
        return self.height

    def set_height(self, h: int):
        if h != self.height:
            self.height = h
            if self.island is not None:
                self.island.page_size_changed()

    def on_show(self):
        self.active = True

    def on_hide(self):
        self.active = False

    def want_focus(self):
        if self.island is not None:
            self.island.request_focus()


class LazyPage(Page):
    """按需创建真实页面，未打开该标签页时不占用控件与样式内存。"""

    def __init__(self, key: str, glyph: str, title: str, height: int, factory, on_build=None):
        super().__init__()
        self.key = key
        self.glyph = glyph
        self.title = title
        self.height = height
        self._factory = factory
        self._on_build = on_build
        self.inner: Page | None = None
        lay = QtWidgets.QVBoxLayout(self)
        lay.setContentsMargins(0, 0, 0, 0)
        lay.setSpacing(0)
        self._lay = lay

    def ensure(self) -> Page:
        if self.inner is None:
            real = self._factory()
            real.island = self.island
            self.inner = real
            self._lay.addWidget(real)
            if self._on_build is not None:
                self._on_build(real)
            self.height = real.preferred_height()
        return self.inner

    def preferred_height(self) -> int:
        return self.inner.preferred_height() if self.inner is not None else self.height

    def on_show(self):
        super().on_show()
        real = self.ensure()
        real.island = self.island
        real.on_show()

    def on_hide(self):
        super().on_hide()
        if self.inner is not None:
            self.inner.on_hide()
