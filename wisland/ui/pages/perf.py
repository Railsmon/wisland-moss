# -*- coding: utf-8 -*-
"""系统性能：CPU / 内存 / 显卡 各自合并成一块，网络与磁盘一块。

每项指标都能在「设置 → 性能」里单独开关，关掉的项不显示、页面高度跟着缩。
数据来自 PerfService。
"""
from __future__ import annotations

from PySide6 import QtCore, QtGui, QtWidgets

from wisland.core.config import cfg

from ..theme import G, W, theme, ui_font
from ..widgets import Card, Sparkline, Themed, fmt_bytes, hbox, painter, vbox
from .base import Page

Qt = QtCore.Qt

ROW_H = 86          # 环形 + 曲线的行（含卡片内边距）
CHIP_H = 26         # 指标行
HINT_H = 18         # CPU 温度缺失提示行
NET_H = 40          # 网络 / 磁盘行
ERR_H = 13          # 底部状态行（采集中等）
GAP = 8

# (配置键, 所属卡片, 显示名, 默认开)
ITEMS: list[tuple[str, str, str, bool]] = [
    ("perf.item.freq", "cpu", "CPU 频率", True),
    ("perf.item.cpu_temp", "cpu", "CPU 温度", True),
    ("perf.item.gpu_temp", "gpu", "显卡温度", True),
    ("perf.item.gpu_fan", "gpu", "风扇", True),
    ("perf.item.gpu_power", "gpu", "功耗", True),
    ("perf.item.gpu_vram", "gpu", "显存", True),
    ("perf.item.net", "net", "网络", True),
    ("perf.item.disk", "net", "磁盘", True),
    ("perf.item.history", "all", "历史曲线", True),
]

CARD_NAMES = {"cpu": "CPU", "gpu": "显卡", "net": "网络与磁盘"}


def item_on(key: str) -> bool:
    for k, _c, _n, d in ITEMS:
        if k == key:
            return bool(cfg.get(key, d))
    return True


def card_has(card: str) -> bool:
    return any(item_on(k) for k, c, _n, _d in ITEMS if c == card)


def card_items(card: str) -> list[tuple[str, str]]:
    return [(k, n) for k, c, n, _d in ITEMS if c == card and item_on(k)]


def height_for_config() -> int:
    """按当前开关算页面高度（没建过页面时也能算，供 LazyPage 声明）。"""
    cards: list[int] = []
    cpu = ROW_H
    if card_has("cpu"):
        cpu += CHIP_H + 2
    if item_on("perf.item.cpu_temp"):
        cpu += HINT_H + 2
    cards.append(cpu)
    cards.append(ROW_H)                       # 内存
    gpu = ROW_H
    if card_has("gpu"):
        gpu += CHIP_H + 2
    cards.append(gpu)
    if card_has("net"):
        cards.append(NET_H)
    return sum(cards) + GAP * len(cards) + ERR_H


def _fmt_rate(n: float | None) -> str:
    if n is None:
        return "--"
    return fmt_bytes(n, per_s=True)


def _temp_token(t: float | None) -> str:
    if t is None:
        return "info"
    return "ok" if t < 65 else ("warn" if t < 85 else "danger")


class Gauge(QtWidgets.QWidget, Themed):
    """环形百分比 + 标题 + 副标题，紧凑版（和曲线并排）。"""

    def __init__(self, title: str, color=None, token: str | None = None, parent=None, ring: int = 56):
        super().__init__(parent)
        self.title = title
        self.color = color
        self.token = token
        self.ring = ring
        self.value: float | None = None
        self.sub = ""
        self.setFixedHeight(ring)
        self.setMinimumWidth(ring + 96)
        self.setSizePolicy(QtWidgets.QSizePolicy.Policy.Fixed, QtWidgets.QSizePolicy.Policy.Fixed)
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
        ring = QtCore.QRectF(r.x(), r.y(), self.ring, self.ring)
        p.setPen(Qt.PenStyle.NoPen)
        p.setBrush(theme.track())
        p.drawEllipse(ring)
        v = self.value
        if v is not None:
            p.setPen(QtGui.QPen(self._col(), 5, Qt.PenStyle.SolidLine, Qt.PenCapStyle.RoundCap))
            p.drawArc(ring.adjusted(4, 4, -4, -4), 90 * 16,
                      int(-360 * max(0.0, min(100.0, v)) / 100 * 16))
        p.setFont(ui_font(14, W.DemiBold, num=True))
        p.setPen(theme.text())
        p.drawText(ring, Qt.AlignmentFlag.AlignCenter, "--" if v is None else f"{round(v)}%")
        tx = ring.right() + 10
        p.setFont(ui_font(12, W.Medium))
        p.drawText(QtCore.QRectF(tx, ring.top() + 2, r.width() - tx, 17),
                   Qt.AlignmentFlag.AlignVCenter, self.title)
        p.setFont(ui_font(10.5, num=True))
        p.setPen(theme.text3())
        p.drawText(QtCore.QRectF(tx, ring.top() + 21, r.width() - tx, 30),
                   Qt.AlignmentFlag.AlignTop | Qt.TextFlag.TextWordWrap, self.sub)


class Chips(QtWidgets.QWidget, Themed):
    """一行小指标：浅色名 + 数值，横向均匀铺开。"""

    def __init__(self, parent=None):
        super().__init__(parent)
        self.items: list[tuple[str, str, str]] = []
        self.setFixedHeight(CHIP_H)
        self.setSizePolicy(QtWidgets.QSizePolicy.Policy.Expanding, QtWidgets.QSizePolicy.Policy.Fixed)
        self._hook_theme()

    def set_items(self, items: list[tuple[str, str, str]]):
        self.items = items
        self.setVisible(bool(items))
        self.update()

    def paintEvent(self, e):
        if not self.items:
            return
        p = painter(self)
        r = QtCore.QRectF(self.rect())
        n = len(self.items)
        # 4 项及以上按等分铺满；2~3 项紧凑左排，避免中间空出一大截
        even = n >= 4
        seg = r.width() / max(1, n)
        x = r.x()
        for i, (name, val, token) in enumerate(self.items):
            if even:
                x = r.x() + seg * i
                room = max(10.0, seg - 8)
            else:
                room = 200.0
            p.setFont(ui_font(10.5, W.Normal))
            p.setPen(theme.text3())
            w1 = p.fontMetrics().horizontalAdvance(name)
            p.drawText(QtCore.QRectF(x, r.y(), w1 + 2, r.height()),
                       Qt.AlignmentFlag.AlignVCenter | Qt.AlignmentFlag.AlignLeft, name)
            p.setFont(ui_font(11.5, W.DemiBold, num=True))
            p.setPen(theme.sem(token) if token in ("ok", "warn", "danger") else theme.text())
            w2 = p.fontMetrics().horizontalAdvance(val)
            p.drawText(QtCore.QRectF(x + w1 + 6, r.y(), room - w1 - 8, r.height()),
                       Qt.AlignmentFlag.AlignVCenter | Qt.AlignmentFlag.AlignLeft, val)
            if not even:
                x += w1 + 6 + w2 + 22


class PerfPage(Page):
    key, glyph, title, height = "perf", G.PULSE, "性能", 376

    def __init__(self, ctx):
        super().__init__(ctx)
        self.state: dict = {}
        self.height = height_for_config()

        self.cpu = Gauge("CPU", token="info")
        self.mem = Gauge("内存", token="warn")
        self.gpu = Gauge("显卡", token="purple")
        self.cpu_spark = Sparkline(token="info", fixed_max=100)
        self.mem_spark = Sparkline(token="warn", fixed_max=100)
        self.gpu_spark = Sparkline(token="purple", fixed_max=100)
        for sp in (self.cpu_spark, self.mem_spark, self.gpu_spark):
            sp.setFixedHeight(44)
            sp.setSizePolicy(QtWidgets.QSizePolicy.Policy.Expanding, QtWidgets.QSizePolicy.Policy.Preferred)

        self.cpu_chips = Chips()
        self.gpu_chips = Chips()
        self.net_chips = Chips()
        self.hint = QtWidgets.QLabel("")
        self.hint.setFont(ui_font(10.5))
        self.hint.setAlignment(Qt.AlignmentFlag.AlignLeft | Qt.AlignmentFlag.AlignVCenter)
        self.hint.setFixedHeight(HINT_H)

        self.cards: dict[str, Card] = {}
        self.cards["cpu"] = self._device_card(self.cpu, self.cpu_spark, self.cpu_chips, self.hint)
        self.cards["mem"] = self._device_card(self.mem, self.mem_spark, None, None)
        self.cards["gpu"] = self._device_card(self.gpu, self.gpu_spark, self.gpu_chips, None)
        net_card = Card(radius=14)
        net_card.setLayout(vbox(self.net_chips, spacing=0, margins=(12, 7, 12, 7)))
        self.cards["net"] = net_card

        self.err = QtWidgets.QLabel("正在采集性能数据…")
        self.err.setFont(ui_font(10.5))
        self.err.setAlignment(Qt.AlignmentFlag.AlignCenter)
        self._theme_hint()

        self.setLayout(vbox(self.cards["cpu"], self.cards["mem"], self.cards["gpu"], self.cards["net"],
                            self.err, spacing=GAP))
        self.refresh_items()
        ctx.perf.updated.connect(self._on_perf)

    # ---------- 布局 ----------
    @staticmethod
    def _device_card(gauge: Gauge, spark: Sparkline, chips: Chips | None, hint) -> Card:
        card = Card(radius=16)
        body = [hbox(gauge, spark, spacing=10, margins=(12, 8, 12, 6))]
        if chips is not None:
            body.append(chips)
        if hint is not None:
            body.append(hint)
        card.setLayout(vbox(*body, spacing=2, margins=(12, 8, 12, 8)))
        return card

    def _theme_hint(self):
        col = theme.qss_color(theme.text3())
        self.hint.setStyleSheet(f"color:{col};background:transparent")
        self.err.setStyleSheet(f"color:{col};background:transparent")

    def refresh_items(self):
        """按设置里的开关重排：关掉的卡 / 指标行直接隐藏。"""
        hist = item_on("perf.item.history")
        for sp in (self.cpu_spark, self.mem_spark, self.gpu_spark):
            sp.setVisible(hist)
        self.cards["net"].setVisible(card_has("net"))
        self.hint.setVisible(item_on("perf.item.cpu_temp"))
        cpu_keys = [k for k, _n in card_items("cpu")]
        gpu_keys = [k for k, _n in card_items("gpu")]
        self.cpu_chips.setVisible(bool(cpu_keys))
        self.gpu_chips.setVisible(bool(gpu_keys))
        self._sync_chips()
        self._sync_height()

    def _sync_chips(self):
        st = self.state
        cpu_items: list[tuple[str, str, str]] = []
        if item_on("perf.item.freq"):
            freq = st.get("cpu_freq")
            cpu_items.append(("频率", "--" if not freq else f"{freq / 1000:.2f} GHz", "info"))
        if item_on("perf.item.cpu_temp"):
            ct = st.get("cpu_temp")
            cpu_items.append(("温度", "--" if ct is None else f"{ct:.0f}°", _temp_token(ct)))
        self.cpu_chips.set_items(cpu_items)

        gpu_items: list[tuple[str, str, str]] = []
        if item_on("perf.item.gpu_temp"):
            gt = st.get("gpu_temp")
            gpu_items.append(("温度", "--" if gt is None else f"{gt:.0f}°", _temp_token(gt)))
        if item_on("perf.item.gpu_fan"):
            fan = st.get("gpu_fan")
            gpu_items.append(("风扇", "--" if fan is None else f"{fan:.0f}%", "info"))
        if item_on("perf.item.gpu_power"):
            pw, lim = st.get("gpu_power"), st.get("gpu_power_limit")
            txt = "--" if pw is None else (f"{pw:.0f} W" + (f"/{lim:.0f}" if lim else ""))
            gpu_items.append(("功耗", txt, "info"))
        if item_on("perf.item.gpu_vram"):
            mu, mt = st.get("gpu_mem_used"), st.get("gpu_mem_total")
            txt = "--" if mu is None else (f"{mu / 1073741824:.1f}" + (f"/{mt / 1073741824:.1f} GB" if mt else " GB"))
            gpu_items.append(("显存", txt, "info"))
        self.gpu_chips.set_items(gpu_items)

        net_items: list[tuple[str, str, str]] = []
        if item_on("perf.item.net"):
            net_items.append(("下载", _fmt_rate(st.get("net_down")), "info"))
            net_items.append(("上传", _fmt_rate(st.get("net_up")), "info"))
        if item_on("perf.item.disk"):
            net_items.append(("磁盘读", _fmt_rate(st.get("disk_r")), "info"))
            net_items.append(("磁盘写", _fmt_rate(st.get("disk_w")), "info"))
        self.net_chips.set_items(net_items)

    def _sync_height(self):
        # 卡片内的控件刚显隐过，逐层让布局失效再量，否则页面高度会沿用旧值
        for c in self.cards.values():
            c.updateGeometry()
            lay = c.layout()
            if lay is not None:
                lay.invalidate()
                lay.activate()
        self.layout().invalidate()
        self.layout().activate()
        want = self.layout().minimumSize().height()
        if abs(want - self.height) >= 2:
            self.set_height(want)

    # ---------- 数据 ----------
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
        self._sync_chips()
        ct = st.get("cpu_temp")
        if item_on("perf.item.cpu_temp"):
            self.hint.setText("" if ct is not None else
                              "CPU 温度需 LibreHardwareMonitor（免费开源）运行后才显示")
        else:
            self.hint.setText("")
        empty = not st
        self.err.setText("正在采集性能数据…" if empty else "")

    def on_show(self):
        super().on_show()
        self.refresh_items()
        # 页面可见时才让 PerfService 按 1 秒采样，离开后回到 5 秒
        self.ctx.perf.watching += 1
        if self.ctx.perf.state:
            self._render(self.ctx.perf.state)

    def on_hide(self):
        super().on_hide()
        self.ctx.perf.watching = max(0, self.ctx.perf.watching - 1)
