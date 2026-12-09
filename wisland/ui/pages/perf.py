# -*- coding: utf-8 -*-
"""系统性能：CPU / 内存 / 显卡 / 网络 / 磁盘，含历史曲线。数据来自 PerfService。"""
from __future__ import annotations

from PySide6 import QtCore, QtGui, QtWidgets

from ..theme import G, W, theme, ui_font
from ..widgets import Card, Label, Sparkline, Themed, fmt_bytes, hbox, painter, vbox
from .base import Page

Qt = QtCore.Qt


def _fmt_rate(n: float | None) -> str:
    if n is None:
        return "--"
    return fmt_bytes(n, per_s=True) + "/s"


class Gauge(QtWidgets.QWidget, Themed):
    """环形百分比仪表 + 标题 + 副标题。"""

    def __init__(self, title: str, color=None, token: str | None = None, parent=None):
        super().__init__(parent)
        self.title = title
        self.color = color
        self.token = token
        self.value: float | None = None
        self.sub = ""
        self.setFixedHeight(96)
        self.setMinimumWidth(120)
        self._hook_theme()

    def _col(self) -> QtGui.QColor:
        return theme.sem(self.token) if self.token else QtGui.QColor(self.color)

    def set_value(self, v: float | None, sub: str = ""):
        self.value = v
        self.sub = sub
        self.update()

    def paintEvent(self, e):
        p = painter(self)
        r = QtCore.QRectF(self.rect())
        ring = QtCore.QRectF(r.x(), r.y() + 6, 64, 64)
        p.setPen(Qt.PenStyle.NoPen)
        p.setBrush(theme.track())
        p.drawEllipse(ring)
        v = self.value
        if v is not None:
            col = self._col()
            pen = QtGui.QPen(col, 6, Qt.PenStyle.SolidLine, Qt.PenCapStyle.RoundCap)
            p.setPen(pen)
            span = -360 * max(0.0, min(100.0, v)) / 100
            p.drawArc(ring.adjusted(5, 5, -5, -5), 90 * 16, int(span * 16))
        p.setFont(ui_font(15, W.DemiBold, num=True))
        p.setPen(theme.text())
        p.drawText(ring, Qt.AlignmentFlag.AlignCenter, "--" if v is None else f"{round(v)}%")
        tx = ring.right() + 12
        p.setFont(ui_font(12, W.Medium))
        p.setPen(theme.text())
        p.drawText(QtCore.QRectF(tx, ring.top(), r.width() - tx, 18), Qt.AlignmentFlag.AlignVCenter, self.title)
        p.setFont(ui_font(10.5, num=True))
        p.setPen(theme.text3())
        p.drawText(QtCore.QRectF(tx, ring.top() + 20, r.width() - tx, 40),
                   Qt.AlignmentFlag.AlignTop | Qt.TextFlag.TextWordWrap, self.sub)


class PerfPage(Page):
    key, glyph, title, height = "perf", G.PULSE, "性能", 300

    def __init__(self, ctx):
        super().__init__(ctx)
        self.state: dict = {}
        self.cpu = Gauge("CPU", token="info")
        self.mem = Gauge("内存", token="warn")
        self.gpu = Gauge("显卡", token="purple")
        self.cpu_spark = Sparkline(token="info", fixed_max=100)
        self.cpu_spark.setFixedHeight(40)
        self.mem_spark = Sparkline(token="warn", fixed_max=100)
        self.mem_spark.setFixedHeight(40)
        self.gpu_spark = Sparkline(token="purple", fixed_max=100)
        self.gpu_spark.setFixedHeight(40)
        self.net = Label("", 12, num=True)
        self.disk = Label("", 12, num=True)
        self.mem_text = Label("", 12, num=True)

        ring_card = Card(radius=16)
        ring_card.setLayout(hbox(self.cpu, self.mem, self.gpu, spacing=10, margins=(12, 8, 12, 8)))

        def spark_card(title: str, spark: Sparkline, val: Label) -> QtWidgets.QFrame:
            c = Card(radius=14)
            c.setLayout(vbox(hbox(Label(title, 11.5, level=2), val, spacing=6), spark,
                             spacing=4, margins=(12, 8, 12, 8)))
            return c

        self.cpu_card = spark_card("CPU 历史", self.cpu_spark, self.cpu_val)
        self.mem_card = spark_card("内存历史", self.mem_spark, self.mem_val)
        self.gpu_card = spark_card("显卡历史", self.gpu_spark, self.gpu_val)

        self.err = Label("正在采集性能数据…", 12, level=2, align=Qt.AlignmentFlag.AlignCenter)
        self.setLayout(vbox(ring_card,
                            hbox(self.cpu_card, self.mem_card, self.gpu_card, spacing=8),
                            hbox(Label("网络 ↓", 11.5, level=2), self.net,
                                 Label("磁盘读", 11.5, level=2), self.disk,
                                 Label("内存占用", 11.5, level=2), self.mem_text, spacing=10),
                            self.err, spacing=8))
        ctx.perf.updated.connect(self._on_perf)

    @property
    def cpu_val(self):
        if not hasattr(self, "_cpu_val"):
            self._cpu_val = Label("--", 12, W.DemiBold, num=True, align=Qt.AlignmentFlag.AlignRight)
        return self._cpu_val

    @property
    def mem_val(self):
        if not hasattr(self, "_mem_val"):
            self._mem_val = Label("--", 12, W.DemiBold, num=True, align=Qt.AlignmentFlag.AlignRight)
        return self._mem_val

    @property
    def gpu_val(self):
        if not hasattr(self, "_gpu_val"):
            self._gpu_val = Label("--", 12, W.DemiBold, num=True, align=Qt.AlignmentFlag.AlignRight)
        return self._gpu_val

    def _on_perf(self, st: dict):
        self.state = st
        if not self.active:
            return
        self._render(st)

    def _render(self, st: dict):
        cpu, mem, gpu = st.get("cpu"), st.get("mem_pct"), st.get("gpu")
        self.cpu.set_value(cpu, f"{len(st.get('cpu_per_core') or [])} 核")
        self.mem.set_value(mem, f"{fmt_bytes(st.get('mem_used'))} / {fmt_bytes(st.get('mem_total'))}")
        self.gpu.set_value(gpu, fmt_bytes(st.get("gpu_mem")) if st.get("gpu_mem") else "")
        h = st.get("history") or {}
        self.cpu_spark.set_values(h.get("cpu") or [])
        self.mem_spark.set_values(h.get("mem") or [])
        self.gpu_spark.set_values(h.get("gpu") or [])
        self.cpu_val.setText("--" if cpu is None else f"{round(cpu)}%")
        self.mem_val.setText("--" if mem is None else f"{round(mem)}%")
        self.gpu_val.setText("--" if gpu is None else f"{round(gpu)}%")
        self.net.setText(f"{_fmt_rate(st.get('net_down'))}    ↑ {_fmt_rate(st.get('net_up'))}")
        self.disk.setText(f"{_fmt_rate(st.get('disk_r'))}    写 {_fmt_rate(st.get('disk_w'))}")
        self.mem_text.setText(f"{fmt_bytes(st.get('mem_used'))} / {fmt_bytes(st.get('mem_total'))}")
        self.err.setText("")

    def on_show(self):
        super().on_show()
        # 页面可见时才让 PerfService 按 1 秒采样，离开后回到 5 秒
        self.ctx.perf.watching += 1
        if self.ctx.perf.state:
            self._render(self.ctx.perf.state)

    def on_hide(self):
        super().on_hide()
        self.ctx.perf.watching = max(0, self.ctx.perf.watching - 1)
