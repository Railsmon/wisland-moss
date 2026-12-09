# -*- coding: utf-8 -*-
"""控制中心页内子页面：WLAN / 蓝牙（Windows 11 快捷设置风格）。

磁贴左半切换开关、右半 ">" 打开这里的子页面：
返回箭头 + 标题 + 开关 + 列表（你的设备 / 新设备、可用网络）+ 更多设置。
子页面不弹独立窗口，全部在灵动岛面板内完成，岛高度随子页面变化。
"""
from __future__ import annotations

import re

from PySide6 import QtCore, QtGui, QtWidgets

from ..anim import clamp
from ..theme import G, W, icon_font, theme, ui_font
from ..widgets import Hoverable, IconButton, Label, ScrollArea, Switch, hbox, painter, vbox

SUB_H = 308          # 子页面高度（ControlsPage 打开子页面时把岛撑到这个高度）
_LIST_H = 206        # 列表区高度

Qt = QtCore.Qt


def _norm(s: str) -> str:
    return re.sub(r"[^0-9a-z\u4e00-\u9fff]", "", (s or "").lower())


def _clear(lay: QtWidgets.QLayout):
    while lay.count():
        it = lay.takeAt(0)
        w = it.widget()
        if w is not None:
            w.setParent(None)
            w.deleteLater()


class SubRow(Hoverable):
    """列表行：图标 + 标题 / 副标题 + 右侧状态文字，整行可点。"""

    def __init__(self, glyph: str, title: str, sub: str = "", right: str = "", parent=None,
                 height: int = 40, accent: bool = False):
        super().__init__(parent)
        self.glyph = glyph
        self.title = title
        self.sub = sub
        self.right = right
        self.accent = accent
        self.setFixedHeight(height)
        self.setSizePolicy(QtWidgets.QSizePolicy.Policy.Expanding, QtWidgets.QSizePolicy.Policy.Fixed)

    def paintEvent(self, e):
        p = painter(self)
        r = QtCore.QRectF(self.rect()).adjusted(2, 1, -2, -1)
        hov = clamp(self._hover.x, 0.0, 1.0)
        if hov > 0.01:
            bg = theme.hover()
            bg.setAlphaF(bg.alphaF() * hov)
            p.setPen(Qt.PenStyle.NoPen)
            p.setBrush(bg)
            p.drawRoundedRect(r, 11, 11)
        ir = QtCore.QRectF(r.x() + 8, r.center().y() - 12, 24, 24)
        p.setFont(icon_font(15))
        p.setPen(theme.accent if self.accent else theme.text(0.82))
        p.drawText(ir, Qt.AlignmentFlag.AlignCenter, self.glyph)
        tx = ir.right() + 10
        # 右侧状态文字
        rw = 0.0
        if self.right:
            p.setFont(ui_font(11.5, W.Medium))
            fm = QtGui.QFontMetrics(p.font())
            rw = fm.horizontalAdvance(self.right) + 6
            p.setPen(theme.accent if self.accent else theme.text2())
            p.drawText(QtCore.QRectF(r.right() - rw - 8, r.y(), rw, r.height()),
                       Qt.AlignmentFlag.AlignVCenter | Qt.AlignmentFlag.AlignRight, self.right)
        tw = r.right() - tx - rw - 12
        if self.sub:
            p.setFont(ui_font(12.5, W.Medium))
            fm = QtGui.QFontMetrics(p.font())
            p.setPen(theme.text())
            p.drawText(QtCore.QRectF(tx, r.y() + 5, tw, r.height() / 2 - 3),
                       Qt.AlignmentFlag.AlignBottom | Qt.AlignmentFlag.AlignLeft,
                       fm.elidedText(self.title, Qt.TextElideMode.ElideRight, int(tw)))
            p.setFont(ui_font(11))
            fm2 = QtGui.QFontMetrics(p.font())
            p.setPen(theme.text3())
            p.drawText(QtCore.QRectF(tx, r.center().y() + 1, tw, r.height() / 2 - 5),
                       Qt.AlignmentFlag.AlignTop | Qt.AlignmentFlag.AlignLeft,
                       fm2.elidedText(self.sub, Qt.TextElideMode.ElideRight, int(tw)))
        else:
            p.setFont(ui_font(12.5, W.Medium))
            fm = QtGui.QFontMetrics(p.font())
            p.setPen(theme.text())
            p.drawText(QtCore.QRectF(tx, r.y(), tw, r.height()),
                       Qt.AlignmentFlag.AlignVCenter | Qt.AlignmentFlag.AlignLeft,
                       fm.elidedText(self.title, Qt.TextElideMode.ElideRight, int(tw)))


class _Section(QtWidgets.QWidget):
    """分组小标题。"""

    def __init__(self, text: str, parent=None):
        super().__init__(parent)
        self.setFixedHeight(22)
        lay = QtWidgets.QHBoxLayout(self)
        lay.setContentsMargins(10, 0, 8, 0)
        lay.setSpacing(0)
        lay.addWidget(Label(text, 11.5, W.Medium, level=3))


class _SubHeader(QtWidgets.QWidget):
    """返回箭头 + 标题 +（可选刷新）+ 开关。"""
    back = QtCore.Signal()

    def __init__(self, title: str, extra_glyph: str = "", extra_tip: str = "", parent=None):
        super().__init__(parent)
        self.btn_back = IconButton(G.BACK, 30, 14, "返回")
        self.title = Label(title, 14.5, W.DemiBold)
        self.extra = IconButton(extra_glyph, 30, 13, extra_tip) if extra_glyph else None
        self.sw = Switch()
        items = [self.btn_back, self.title, None]
        if self.extra is not None:
            items.append(self.extra)
        items.append(self.sw)
        self.setLayout(hbox(*items, spacing=8))
        self.btn_back.clicked.connect(self.back.emit)


class _SubBase(QtWidgets.QWidget):
    """子页面骨架：顶栏 + 滚动列表 + 提示 + 更多设置。"""
    back = QtCore.Signal()

    def __init__(self, ctx, title: str, more_text: str, more_uri: str, extra_glyph: str = "",
                 extra_tip: str = "", parent=None):
        super().__init__(parent)
        self.ctx = ctx
        self._more_uri = more_uri
        self.head = _SubHeader(title, extra_glyph, extra_tip)
        self.head.back.connect(self.back.emit)
        self.sc = ScrollArea()
        self.sc.setFixedHeight(_LIST_H)
        self.body = vbox(spacing=0)
        self.sc.inner.setLayout(self.body)
        self.hint = Label("", 11.5, level=3)
        self.hint_wrap = QtWidgets.QWidget()
        self.hint_wrap.setLayout(hbox(self.hint, None, margins=(10, 0, 10, 0)))
        self.more = SubRow(G.GEAR, more_text, height=36)
        self.more.clicked.connect(self._open_more)
        self.setLayout(vbox(self.head, (self.sc, 1), self.hint_wrap, self.more, spacing=6))
        self._radio: dict = {}
        self._opened = False
        self._dirty = False        # 打开后还没拿到数据（等 radio 状态到达再补一次）

    def set_radio(self, d: dict):
        self._radio = d or {}

    def _open_more(self):
        import os
        try:
            os.startfile(self._more_uri)  # noqa: S606
        except Exception:  # noqa: BLE001
            pass

    def on_open(self):
        pass

    def on_close(self):
        self._opened = False

    def _mark_open(self):
        self._opened = True
        self._dirty = True


class BtSubView(_SubBase):
    """蓝牙子页面：你的设备 / 新设备（扫描 + 配对）。"""

    def __init__(self, ctx, parent=None):
        super().__init__(ctx, "蓝牙", "更多蓝牙设置", "ms-settings:bluetooth", parent=parent)
        self._paired: list[dict] = []
        self._nearby: list[dict] = []
        self._busy = False
        self.head.sw.toggled.connect(self._toggle_bt)
        svc = getattr(ctx, "bluetooth", None)
        if svc is not None:
            svc.paired.connect(self._on_paired)
            svc.scanned.connect(self._on_scanned)
            svc.pair_done.connect(self._on_pair_done)
            svc.error.connect(self._on_error)
        self._rebuild()

    # --- 开关 ---
    def set_radio(self, d: dict):
        super().set_radio(d)
        avail = bool((d or {}).get("bt_available", True))
        self.head.sw.setEnabled(avail)
        on = bool((d or {}).get("bt_on"))
        if avail:
            self.head.sw.set_on(on)
        self._rebuild()
        # radio 状态比打开动作晚到（首次打开时还是空的）：补一次配对列表
        if self._opened and self._dirty and avail and on and not self._busy:
            self._dirty = False
            svc = getattr(self.ctx, "bluetooth", None)
            if svc is not None:
                svc.load_paired()

    def _toggle_bt(self, on: bool):
        if not self._radio.get("bt_available", True):
            self._open_more()
            return
        self.ctx.radio.set_bluetooth(on)

    # --- 数据 ---
    def on_open(self):
        self._mark_open()
        self._nearby = []
        self._busy = False
        self._rebuild()
        svc = getattr(self.ctx, "bluetooth", None)
        if svc is None:
            self.hint.setText("当前版本没有加载蓝牙模块，请使用系统设置")
            return
        if not self._radio.get("bt_available", True):
            self.hint.setText("未检测到蓝牙适配器")
            return
        if not self._radio.get("bt_on", False):
            self.hint.setText("蓝牙已关闭，打开右上角开关后可查看设备")
            return
        self._dirty = False
        svc.load_paired()

    def _battery_for(self, name: str) -> int | None:
        st = getattr(getattr(self.ctx, "wireless", None), "state", None) or {}
        key = _norm(name)
        for d in st.get("devices") or []:
            if d.get("pct") is None:
                continue
            dn = _norm(d.get("name") or "")
            if dn and (dn == key or dn.startswith(key) or key.startswith(dn)):
                return int(d["pct"])
        return None

    def _glyph_for(self, name: str) -> str:
        n = (name or "").lower()
        if any(k in n for k in ("airpods", "headset", "耳机", "buds", "free", "wh-", "wf-",
                                "无线", "wireless", "g2", "音箱", "speaker", "soundbar")):
            return G.HEADSET
        if any(k in n for k in ("mouse", "鼠标", "master", "g pro", "g502", "g903")):
            return G.MOUSE
        if any(k in n for k in ("keyboard", "键盘", "keychron", "k2", "k8", "mx keys")):
            return G.KEYBOARD
        if any(k in n for k in ("phone", "手机", "iphone", "pixel", "galaxy", "mi ", "redmi",
                                "huawei", "mate", "android")):
            return G.PHONE
        return G.DEVICES

    def _rebuild(self):
        _clear(self.body)
        if not self._radio.get("bt_available", True):
            self.hint.setText("未检测到蓝牙适配器")
            self.body.addWidget(SubRow(G.INFO, "未检测到蓝牙适配器", "点下面的「更多蓝牙设置」查看", height=44))
            return
        if not self._radio.get("bt_on", False):
            self.hint.setText("蓝牙已关闭，打开右上角开关后可查看设备")
            self.body.addWidget(SubRow(G.BT, "蓝牙已关闭", "打开右上角开关后可查看设备", height=44))
            return
        if self._paired:
            self.body.addWidget(_Section("你的设备"))
            for d in self._paired:
                pct = self._battery_for(d["name"])
                right = "已连接" if d.get("connected") else "未连接"
                row = SubRow(self._glyph_for(d["name"]), d["name"],
                             (f"电量 {pct}%" if pct is not None else "已配对"),
                             right, accent=bool(d.get("connected")))
                self.body.addWidget(row)
        self.body.addWidget(_Section("新设备"))
        if self._busy:
            self.body.addWidget(SubRow(G.REFRESH, "正在扫描附近设备…", "请让耳机 / 键鼠进入配对模式", height=40))
        elif self._nearby:
            for d in self._nearby:
                row = SubRow(self._glyph_for(d["name"]), d["name"], "点击配对", "可配对")
                row.clicked.connect(lambda _=False, i=d["id"], n=d["name"]: self._pair(i, n))
                self.body.addWidget(row)
        else:
            row = SubRow(G.ADD, "添加设备", "扫描附近处于配对模式的设备", "")
            row.clicked.connect(self._scan)
            self.body.addWidget(row)
        self.body.addStretch(1)

    # --- 动作 ---
    def _scan(self):
        svc = getattr(self.ctx, "bluetooth", None)
        if svc is None or self._busy:
            return
        self._busy = True
        self.hint.setText("正在扫描附近设备（最多 8 秒）…")
        self._rebuild()
        svc.scan_nearby(8.0)

    def _pair(self, device_id: str, name: str):
        svc = getattr(self.ctx, "bluetooth", None)
        if svc is None or self._busy:
            return
        self._busy = True
        self.hint.setText(f"正在配对「{name}」，如系统弹出确认请点允许")
        self._rebuild()
        svc.pair(device_id)

    # --- 服务回调 ---
    def _on_paired(self, devs: list):
        self._paired = [d for d in (devs or []) if d.get("name")]
        if not self._busy:
            self.hint.setText(f"已配对 {len(self._paired)} 个设备" if self._paired else "还没有配对设备")
        self._rebuild()

    def _on_scanned(self, devs: list):
        self._nearby = [d for d in (devs or []) if d.get("name")]
        self._busy = False
        if self._nearby:
            self.hint.setText(f"发现 {len(self._nearby)} 个可配对设备，点击即可配对")
        else:
            self.hint.setText("没有发现可配对设备：确认设备处于配对模式，且蓝牙已开启")
        self._rebuild()

    def _on_pair_done(self, res: dict):
        self._busy = False
        self.hint.setText(("配对成功：" if res.get("ok") else "配对未完成：") + (res.get("message") or ""))
        svc = getattr(self.ctx, "bluetooth", None)
        if svc is not None:
            svc.load_paired()
        self._rebuild()

    def _on_error(self, msg: str):
        self._busy = False
        self.hint.setText(msg)
        self._rebuild()


class MixerRow(Hoverable):
    """音量合成器行：应用图标（点击静音）+ 名称 + 胶囊滑块（右侧数值）。"""

    moved = QtCore.Signal(float)
    released = QtCore.Signal(float)
    icon_clicked = QtCore.Signal()

    def __init__(self, name: str, icon: QtGui.QPixmap | None = None, parent=None, height: int = 40):
        super().__init__(parent)
        self.name = name
        self.icon = icon
        self.value = 0.0
        self.muted = False
        self.dragging = False
        self._icon_press = False
        self.setFixedHeight(height)
        self.setSizePolicy(QtWidgets.QSizePolicy.Policy.Expanding, QtWidgets.QSizePolicy.Policy.Fixed)

    def _icon_rect(self) -> QtCore.QRectF:
        r = QtCore.QRectF(self.rect())
        return QtCore.QRectF(r.x() + 10, r.center().y() - 13, 26, 26)

    def _pill_rect(self) -> QtCore.QRectF:
        r = QtCore.QRectF(self.rect())
        w = min(196.0, max(120.0, r.width() * 0.46))
        return QtCore.QRectF(r.right() - w - 8, r.center().y() - 13, w, 26)

    def _val_at(self, x: float) -> float:
        pr = self._pill_rect()
        return clamp((x - pr.x()) / max(1.0, pr.width()), 0.0, 1.0)

    def mousePressEvent(self, e):
        if e.button() != Qt.MouseButton.LeftButton:
            super().mousePressEvent(e)
            return
        if self._icon_rect().adjusted(-5, -5, 5, 5).contains(e.position()):
            self._icon_press = True
            return
        if self._pill_rect().contains(e.position()):
            self.dragging = True
            self.value = self._val_at(e.position().x())
            self.moved.emit(self.value)
            self.update()
            return
        super().mousePressEvent(e)

    def mouseMoveEvent(self, e):
        if self.dragging:
            self.value = self._val_at(e.position().x())
            self.moved.emit(self.value)
            self.update()

    def mouseReleaseEvent(self, e):
        if self._icon_press:
            self._icon_press = False
            self.icon_clicked.emit()
            return
        if self.dragging:
            self.dragging = False
            self.released.emit(self.value)
            return
        super().mouseReleaseEvent(e)

    def paintEvent(self, e):
        p = painter(self)
        r = QtCore.QRectF(self.rect()).adjusted(2, 1, -2, -1)
        hov = clamp(self._hover.x, 0.0, 1.0)
        if hov > 0.01:
            bg = theme.hover()
            bg.setAlphaF(bg.alphaF() * hov)
            p.setPen(Qt.PenStyle.NoPen)
            p.setBrush(bg)
            p.drawRoundedRect(r, 11, 11)
        ir = self._icon_rect()
        if self.icon is not None and not self.icon.isNull():
            p.setOpacity(0.38 if self.muted else 1.0)
            p.drawPixmap(ir.toRect(), self.icon)
            p.setOpacity(1.0)
        else:
            p.setFont(icon_font(15))
            p.setPen(theme.text(0.38 if self.muted else 0.82))
            p.drawText(ir, Qt.AlignmentFlag.AlignCenter, G.VOLUME)
        if self.muted:
            # 静音角标：右下角一个小喇叭带斜线
            br = QtCore.QRectF(ir.right() - 11, ir.bottom() - 11, 13, 13)
            p.setPen(Qt.PenStyle.NoPen)
            p.setBrush(theme.card(1.6))
            p.drawEllipse(br)
            p.setFont(icon_font(8))
            p.setPen(theme.sem("danger"))
            p.drawText(br, Qt.AlignmentFlag.AlignCenter, G.MUTE)
        pr = self._pill_rect()
        p.setPen(Qt.PenStyle.NoPen)
        p.setBrush(theme.track())
        p.drawRoundedRect(pr, pr.height() / 2, pr.height() / 2)
        v = clamp(self.value, 0.0, 1.0)
        if v > 0.01:
            fw = max(pr.height(), pr.width() * v)
            p.setBrush(theme.fill())
            p.drawRoundedRect(QtCore.QRectF(pr.x(), pr.y(), fw, pr.height()), pr.height() / 2, pr.height() / 2)
        tx = ir.right() + 10
        tw = pr.left() - tx - 10
        if tw > 8:
            p.setFont(ui_font(12.5, W.Medium))
            fm = QtGui.QFontMetrics(p.font())
            p.setPen(theme.text(0.45 if self.muted else 1.0))
            p.drawText(QtCore.QRectF(tx, r.y(), tw, r.height()),
                       Qt.AlignmentFlag.AlignVCenter | Qt.AlignmentFlag.AlignLeft,
                       fm.elidedText(self.name, Qt.TextElideMode.ElideRight, int(tw)))
        p.setFont(ui_font(11.5, W.Medium, num=True))
        p.setPen(QtGui.QColor(30, 30, 34, 170) if v > 0.9 else theme.text2())
        p.drawText(pr.adjusted(0, 0, -12, 0), Qt.AlignmentFlag.AlignVCenter | Qt.AlignmentFlag.AlignRight,
                   f"{round(v * 100)}")


class MixerSubView(QtWidgets.QWidget):
    """音量合成器：每个正在播放的应用一行（点图标静音 + 滑块调音量）。"""

    back = QtCore.Signal()

    def __init__(self, ctx, parent=None):
        super().__init__(parent)
        self.ctx = ctx
        self.btn_back = IconButton(G.BACK, 30, 14, "返回")
        self.title = Label("音量合成器", 14.5, W.DemiBold)
        self.tip = Label("点击应用图标静音", 11.5, level=3)
        head = hbox(self.btn_back, self.title, None, self.tip, spacing=8)
        self.sc = ScrollArea()
        self.sc.setFixedHeight(_LIST_H)
        self.body = vbox(spacing=0)
        self.sc.inner.setLayout(self.body)
        self.hint = Label("", 11.5, level=3)
        self.hint_wrap = QtWidgets.QWidget()
        self.hint_wrap.setLayout(hbox(self.hint, None, margins=(10, 0, 10, 0)))
        self.setLayout(vbox(head, (self.sc, 1), self.hint_wrap, spacing=6))
        self.btn_back.clicked.connect(self.back.emit)
        self._rows: dict[int, MixerRow] = {}
        self._icons: dict[str, QtGui.QPixmap | None] = {}
        self._sig: tuple | None = None
        self._timer = QtCore.QTimer(self, interval=1000, timeout=self.refresh)
        self._rebuild([])

    # --- 图标 ---
    def _icon_for(self, exe: str):
        if not exe:
            return None
        if exe in self._icons:
            return self._icons[exe]
        pm = None
        try:
            ic = QtWidgets.QFileIconProvider().icon(QtCore.QFileInfo(exe))
            pm = ic.pixmap(26, 26)
            if pm.isNull():
                pm = None
        except Exception:  # noqa: BLE001
            pm = None
        self._icons[exe] = pm
        return pm

    # --- 数据 ---
    def on_open(self):
        self._sig = None
        self._timer.start()
        self.refresh()

    def on_close(self):
        self._timer.stop()

    def refresh(self):
        svc = getattr(self.ctx, "mixer", None)
        rows = svc.sessions() if svc is not None else []
        sig = tuple(r["pid"] for r in rows)
        if sig != self._sig:
            self._sig = sig
            self._rebuild(rows)
        else:
            for r in rows:
                row = self._rows.get(r["pid"])
                if row is not None and not row.dragging:
                    row.value = r["volume"]
                    row.muted = r["muted"]
                    row.update()
        n = len(rows)
        self.hint.setText(f"共 {n} 个正在播放的应用" if n else "没有正在播放声音的应用")

    def _rebuild(self, rows: list):
        _clear(self.body)
        self._rows = {}
        if not rows:
            self.body.addWidget(SubRow(G.VOLUME, "没有正在播放的应用",
                                       "播放音乐或视频后会自动出现在这里", height=44))
            self.body.addStretch(1)
            return
        for r in rows:
            row = MixerRow(r["name"], self._icon_for(r.get("exe") or ""))
            row.value = r["volume"]
            row.muted = r["muted"]
            pid = r["pid"]
            row.moved.connect(lambda v, p=pid: self._set_vol(p, v))
            row.released.connect(lambda v, p=pid: self._set_vol(p, v))
            row.icon_clicked.connect(lambda p=pid: self._toggle_mute(p))
            self._rows[pid] = row
            self.body.addWidget(row)
        self.body.addStretch(1)

    # --- 动作 ---
    def _set_vol(self, pid: int, v: float):
        svc = getattr(self.ctx, "mixer", None)
        if svc is not None:
            svc.set_volume(pid, v)

    def _toggle_mute(self, pid: int):
        row = self._rows.get(pid)
        if row is None:
            return
        new = not row.muted
        row.muted = new
        row.update()
        svc = getattr(self.ctx, "mixer", None)
        if svc is not None:
            svc.set_mute(pid, new)


class WifiSubView(_SubBase):
    """WLAN 子页面：可用网络列表，点击连接 / 断开。"""

    def __init__(self, ctx, parent=None):
        super().__init__(ctx, "WLAN", "更多网络设置", "ms-settings:network-wifi",
                         extra_glyph=G.REFRESH, extra_tip="刷新列表", parent=parent)
        self._nets: list[dict] = []
        self._loading = False
        self._need_location = False
        self._loc_sub = ""
        self.head.extra.clicked.connect(self.refresh)
        self.head.sw.toggled.connect(self._toggle_wifi)
        svc = getattr(ctx, "wifi", None)
        if svc is not None:
            svc.scanned.connect(self._on_scanned)
            svc.action_done.connect(self._on_action)
        self._rebuild()

    # --- 开关 ---
    def set_radio(self, d: dict):
        super().set_radio(d)
        avail = bool((d or {}).get("wifi_available", True))
        self.head.sw.setEnabled(avail)
        on = bool((d or {}).get("wifi_on"))
        if avail:
            self.head.sw.set_on(on)
        self._rebuild()
        # radio 状态比打开动作晚到（首次打开时还是空的）：补一次扫描
        if self._opened and self._dirty and avail and on and not self._loading:
            self.refresh()

    def _toggle_wifi(self, on: bool):
        if not self._radio.get("wifi_available", True):
            self._open_more()
            return
        self.ctx.radio.set_wifi(on)
        QtCore.QTimer.singleShot(1500, self.refresh)

    # --- 数据 ---
    def on_open(self):
        self._mark_open()
        self._nets = []
        self._rebuild()
        self.refresh()

    def refresh(self):
        svc = getattr(self.ctx, "wifi", None)
        if svc is None:
            self.hint.setText("当前版本没有加载 Wi-Fi 模块，请使用系统设置")
            return
        if not self._radio.get("wifi_available", True):
            self.hint.setText("未检测到无线网卡")
            return
        if not self._radio.get("wifi_on", False):
            self.hint.setText("WLAN 已关闭，打开右上角开关后自动刷新")
            return
        self._dirty = False
        self._loading = True
        self._need_location = False
        self.hint.setText("正在读取可用网络…")
        self._rebuild()
        svc.scan()

    def _rebuild(self):
        _clear(self.body)
        if not self._radio.get("wifi_available", True):
            self.hint.setText("未检测到无线网卡")
            self.body.addWidget(SubRow(G.INFO, "未检测到无线网卡", "点下面的「更多网络设置」查看", height=44))
            return
        if not self._radio.get("wifi_on", False):
            self.hint.setText("WLAN 已关闭，打开右上角开关后自动刷新")
            self.body.addWidget(SubRow(G.WIFI, "WLAN 已关闭", "打开右上角开关后可查看网络", height=44))
            return
        if self._loading and not self._nets:
            self.body.addWidget(SubRow(G.REFRESH, "正在读取可用网络…", height=40))
            self.body.addStretch(1)
            return
        if self._need_location:
            row = SubRow(G.INFO, "开启位置服务可看到附近全部网络",
                         self._loc_sub or "只显示已保存的网络", "去开启")
            row.clicked.connect(self._open_location)
            self.body.addWidget(row)
            if not self._nets:
                self.body.addStretch(1)
                return
            self.body.addWidget(_Section("已保存的网络"))
        if not self._nets:
            if not self._need_location:
                self.body.addWidget(SubRow(G.WIFI, "没有找到可用网络", "点右上角刷新重试", height=40))
            self.body.addStretch(1)
            return
        for n in self._nets:
            if self._need_location:
                sub = "已连接" if n.get("connected") else "已保存"
                right = ""
                if n.get("connected"):
                    right = f"{n.get('signal')}%" if n.get("signal") is not None else "已连接"
            else:
                secured = bool(n.get("auth")) and "开放" not in n["auth"] and "Open" not in n["auth"]
                sub = ("已连接" if n.get("connected") else (n.get("auth") or "开放网络"))
                if secured and not n.get("connected"):
                    sub = f"{n.get('auth')} · 已加密"
                right = f"{n.get('signal', 0)}%"
            row = SubRow(G.WIFI, n["ssid"], sub, right, accent=bool(n.get("connected")))
            row.clicked.connect(lambda _=False, d=dict(n): self._click_net(d))
            self.body.addWidget(row)
        self.body.addStretch(1)

    def _click_net(self, n: dict):
        svc = getattr(self.ctx, "wifi", None)
        if svc is None or self._loading:
            return
        if n.get("connected"):
            self.hint.setText("正在断开…")
            svc.disconnect()
        else:
            self.hint.setText(f"正在连接「{n['ssid']}」…")
            svc.connect(n["ssid"])

    def _open_location(self):
        import os
        try:
            os.startfile("ms-settings:privacy-location")  # noqa: S606
        except Exception:  # noqa: BLE001
            pass

    # --- 服务回调 ---
    def _on_scanned(self, d: dict):
        self._loading = False
        self._need_location = bool(d.get("need_location"))
        self._nets = list(d.get("networks") or [])
        if not d.get("ok") and not self._need_location:
            self._nets = []
            self.hint.setText(d.get("message") or "读取 Wi-Fi 列表失败")
        elif self._need_location:
            self._loc_sub = d.get("message") or "只显示已保存的网络"
            n = len(self._nets)
            self.hint.setText(
                f"以上 {n} 个是已保存的网络，点击可连接；开启位置服务后才显示附近所有网络"
                if n else "位置服务关闭，且没有已保存的网络")
        else:
            self.hint.setText(f"共 {len(self._nets)} 个可用网络，点击即可连接 / 断开")
        self._rebuild()

    def _on_action(self, d: dict):
        self.hint.setText(d.get("message") or "")
        if d.get("ok"):
            QtCore.QTimer.singleShot(1500, self.refresh)
