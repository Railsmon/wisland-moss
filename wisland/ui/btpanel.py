# -*- coding: utf-8 -*-
"""控制中心「蓝牙」面板：查看已配对设备、扫描附近设备并发起配对。"""
from __future__ import annotations

import re

from PySide6 import QtCore, QtGui, QtWidgets

from .theme import G, W, theme, ui_font
from .widgets import IconButton, Label, PillButton


def _norm(s: str) -> str:
    return re.sub(r"[^0-9a-z\u4e00-\u9fff]", "", (s or "").lower())


class _Panel(QtWidgets.QFrame):
    """不透明圆角底板：对话框浮在桌面上，不能像岛内卡片那样依赖毛玻璃。"""

    def paintEvent(self, e):
        p = QtGui.QPainter(self)
        p.setRenderHint(QtGui.QPainter.RenderHint.Antialiasing)
        r = QtCore.QRectF(self.rect()).adjusted(0.5, 0.5, -0.5, -0.5)
        base = QtGui.QColor(theme.tint())
        base.setAlpha(255)
        p.setPen(QtCore.Qt.PenStyle.NoPen)
        p.setBrush(base)
        p.drawRoundedRect(r, 20, 20)
        p.setBrush(theme.card())
        p.drawRoundedRect(r, 20, 20)
        edge = QtGui.QColor(theme.outline())
        edge.setAlpha(70)
        p.setPen(QtGui.QPen(edge, 1))
        p.setBrush(QtCore.Qt.BrushStyle.NoBrush)
        p.drawRoundedRect(r, 20, 20)
        p.end()


class BluetoothPanel(QtWidgets.QDialog):
    """点控制中心蓝牙磁贴弹出的设备面板。"""

    def __init__(self, ctx, parent=None):
        super().__init__(parent)
        self.ctx = ctx
        self._paired: list[dict] = []
        self._nearby: list[dict] = []
        self._busy = False

        self.setModal(True)
        self.setWindowTitle("蓝牙设备")
        self.setWindowFlags(QtCore.Qt.WindowType.Dialog | QtCore.Qt.WindowType.FramelessWindowHint)
        self.setAttribute(QtCore.Qt.WidgetAttribute.WA_TranslucentBackground)
        self.setFixedSize(400, 452)

        outer = QtWidgets.QVBoxLayout(self)
        outer.setContentsMargins(0, 0, 0, 0)
        card = _Panel(self)
        outer.addWidget(card)

        lay = QtWidgets.QVBoxLayout(card)
        lay.setContentsMargins(16, 14, 16, 14)
        lay.setSpacing(9)

        # 标题行
        head = QtWidgets.QHBoxLayout()
        head.setSpacing(8)
        head.addWidget(IconButton(G.BT, 30, 15, filled=True))
        head.addWidget(Label("蓝牙设备", 15, W.DemiBold))
        head.addStretch(1)
        close = IconButton(G.CLOSE, 28, 13, "关闭")
        close.clicked.connect(self.reject)
        head.addWidget(close)
        lay.addLayout(head)

        # 蓝牙开关行
        bt_row = QtWidgets.QHBoxLayout()
        bt_row.setSpacing(8)
        self.bt_state = Label("", 12.5, W.Medium, level=2)
        bt_row.addWidget(self.bt_state)
        bt_row.addStretch(1)
        self.bt_btn = PillButton("关闭蓝牙", height=26)
        self.bt_btn.clicked.connect(self._toggle_bt)
        bt_row.addWidget(self.bt_btn)
        sys_btn = PillButton("系统设置", G.OPEN, height=26)
        sys_btn.clicked.connect(self._open_settings)
        bt_row.addWidget(sys_btn)
        lay.addLayout(bt_row)

        # 设备列表
        self.list = QtWidgets.QListWidget()
        self.list.setFixedHeight(214)
        self.list.setFrameShape(QtWidgets.QFrame.Shape.NoFrame)
        self.list.setVerticalScrollBarPolicy(QtCore.Qt.ScrollBarPolicy.ScrollBarAsNeeded)
        self.list.setHorizontalScrollBarPolicy(QtCore.Qt.ScrollBarPolicy.ScrollBarAlwaysOff)
        self.list.setSelectionMode(QtWidgets.QAbstractItemView.SelectionMode.SingleSelection)
        self._style_list()
        self.list.itemSelectionChanged.connect(self._sync_buttons)
        self.list.itemDoubleClicked.connect(lambda _i: self._pair_selected())
        lay.addWidget(self.list)

        self.hint = Label("正在读取已配对设备…", 11.5, level=3, wrap=True)
        lay.addWidget(self.hint)

        # 操作行
        foot = QtWidgets.QHBoxLayout()
        foot.setSpacing(8)
        self.scan_btn = PillButton("扫描附近设备", G.REFRESH, height=28)
        self.scan_btn.clicked.connect(self._scan)
        foot.addWidget(self.scan_btn)
        foot.addStretch(1)
        self.pair_btn = PillButton("配对选中设备", G.CHECK, height=28, primary=True)
        self.pair_btn.clicked.connect(self._pair_selected)
        self.pair_btn.setEnabled(False)
        foot.addWidget(self.pair_btn)
        lay.addLayout(foot)

        svc = getattr(ctx, "bluetooth", None)
        if svc is not None:
            svc.paired.connect(self._on_paired)
            svc.scanned.connect(self._on_scanned)
            svc.pair_done.connect(self._on_pair_done)
            svc.error.connect(self._on_error)
        try:
            ctx.radio.changed.connect(self._refresh_bt_state)
        except Exception:  # noqa: BLE001
            pass

        self._refresh_bt_state()
        if svc is None:
            self.hint.setText("当前版本没有加载蓝牙模块，请使用系统设置")
            self.scan_btn.setEnabled(False)
        else:
            svc.load_paired()

    # --- 外观 ---
    def _style_list(self):
        bg = theme.qss_color(theme.card())
        sel = QtGui.QColor(theme.accent)
        sel.setAlpha(70)
        sel = theme.qss_color(sel)
        fg = theme.qss_color(theme.text(0.92))
        fg2 = theme.qss_color(theme.text2())
        self.list.setStyleSheet(f"""
            QListWidget {{ background: transparent; border: none; outline: none; }}
            QListWidget::item {{ color: {fg}; border-radius: 8px; padding: 0 10px; }}
            QListWidget::item:hover {{ background: {theme.qss_color(theme.hover())}; }}
            QListWidget::item:selected {{ background: {sel}; color: {fg}; }}
            QScrollBar:vertical {{ background: transparent; width: 6px; margin: 4px 0; }}
            QScrollBar::handle:vertical {{ background: {fg2}; border-radius: 3px; min-height: 22px; }}
            QScrollBar::add-line, QScrollBar::sub-line {{ height: 0; }}
        """)

    def keyPressEvent(self, e):
        if e.key() == QtCore.Qt.Key.Key_Escape:
            self.reject()
            return
        super().keyPressEvent(e)

    # --- 数据 ---
    def _battery_for(self, name: str) -> int | None:
        st = getattr(getattr(self.ctx, "wireless", None), "state", None) or {}
        devs = st.get("devices") or []
        key = _norm(name)
        for d in devs:
            if d.get("pct") is None:
                continue
            dn = _norm(d.get("name") or "")
            if dn and (dn == key or dn.startswith(key) or key.startswith(dn)):
                return int(d["pct"])
        return None

    def _fill_list(self):
        self.list.blockSignals(True)
        self.list.clear()
        items = [d for d in self._paired] + [d for d in self._nearby]
        seen: set[str] = set()
        for d in items:
            if d["id"] in seen:
                continue
            seen.add(d["id"])
            pct = self._battery_for(d["name"])
            it = QtWidgets.QListWidgetItem()
            it.setData(QtCore.Qt.ItemDataRole.UserRole, d)
            it.setSizeHint(QtCore.QSize(0, 36))
            row = QtWidgets.QWidget()
            row.setAttribute(QtCore.Qt.WidgetAttribute.WA_TranslucentBackground)
            ro = QtWidgets.QHBoxLayout(row)
            ro.setContentsMargins(12, 0, 12, 0)
            ro.setSpacing(8)
            ro.addWidget(Label(d["name"], 13, W.Medium, level=1 if not d["paired"] else 2), 1)
            if pct is not None:
                pct_lab = Label(f"{pct}%", 11.5, W.Medium, level=2,
                                align=QtCore.Qt.AlignmentFlag.AlignRight | QtCore.Qt.AlignmentFlag.AlignVCenter)
                pct_lab.setFixedWidth(44)
                ro.addWidget(pct_lab)
            st_lab = Label("已配对" if d["paired"] else "可配对", 11, level=3,
                           align=QtCore.Qt.AlignmentFlag.AlignRight | QtCore.Qt.AlignmentFlag.AlignVCenter)
            st_lab.setFixedWidth(52)
            ro.addWidget(st_lab)
            self.list.addItem(it)
            self.list.setItemWidget(it, row)
        self.list.blockSignals(False)
        self._sync_buttons()

    def _sync_buttons(self):
        d = self._current()
        can_pair = bool(d) and not d.get("paired") and not self._busy
        self.pair_btn.setEnabled(can_pair)
        if d is None:
            self.pair_btn.set_text("配对选中设备")
        elif d.get("paired"):
            self.pair_btn.set_text("已配对")
        else:
            self.pair_btn.set_text("配对选中设备")

    def _current(self) -> dict | None:
        it = self.list.currentItem()
        if it is None:
            return None
        return it.data(QtCore.Qt.ItemDataRole.UserRole)

    # --- 动作 ---
    def _refresh_bt_state(self, *_args):
        st = getattr(getattr(self.ctx, "radio", None), "state", None) or {}
        on = bool(st.get("bt_on"))
        avail = st.get("bt_available", True)
        if not avail:
            self.bt_state.setText("未检测到蓝牙适配器")
            self.bt_btn.set_text("打开设置")
            self.bt_btn.setEnabled(False)
        else:
            self.bt_state.setText("蓝牙已开启" if on else "蓝牙已关闭")
            self.bt_btn.set_text("关闭蓝牙" if on else "开启蓝牙")
            self.bt_btn.setEnabled(True)
        self.scan_btn.setEnabled(bool(avail) and not self._busy)

    def _toggle_bt(self):
        st = getattr(getattr(self.ctx, "radio", None), "state", None) or {}
        if not st.get("bt_available", True):
            self._open_settings()
            return
        self.ctx.radio.set_bluetooth(not st.get("bt_on"))

    def _open_settings(self):
        import os
        os.startfile("ms-settings:bluetooth")  # noqa: S606
        self.accept()

    def _scan(self):
        svc = getattr(self.ctx, "bluetooth", None)
        if svc is None or self._busy:
            return
        self._busy = True
        self.scan_btn.setEnabled(False)
        self.scan_btn.set_text("扫描中…")
        self.hint.setText("正在扫描附近设备，请让耳机/键鼠进入配对模式（指示灯快闪）")
        self._sync_buttons()
        svc.scan_nearby(8.0)

    def _pair_selected(self):
        svc = getattr(self.ctx, "bluetooth", None)
        d = self._current()
        if svc is None or not d:
            return
        if d.get("paired"):
            self.hint.setText("该设备已经配对；若连不上，去「系统设置」里删除设备后重新配对")
            return
        if self._busy:
            return
        self._busy = True
        self.pair_btn.setEnabled(False)
        self.pair_btn.set_text("配对中…")
        self.hint.setText(f"正在配对「{d['name']}」，如系统弹出确认请点允许")
        svc.pair(d["id"])

    # --- 蓝牙服务回调 ---
    def _on_paired(self, devs: list):
        self._paired = [d for d in (devs or []) if d.get("name")]
        if not self._nearby:
            self.hint.setText(f"已配对 {len(self._paired)} 个设备；点「扫描附近设备」可添加新设备")
        self._fill_list()

    def _on_scanned(self, devs: list):
        self._nearby = [d for d in (devs or []) if d.get("name")]
        self._busy = False
        self.scan_btn.setEnabled(True)
        self.scan_btn.set_text("重新扫描")
        if self._nearby:
            self.hint.setText(f"发现 {len(self._nearby)} 个可配对设备，选中后点「配对选中设备」")
        else:
            self.hint.setText("没有发现可配对设备：确认设备处于配对模式，且蓝牙已开启")
        self._fill_list()
        if self._nearby:
            # 自动选中第一个附近设备，省一次点击
            for i in range(self.list.count()):
                data = self.list.item(i).data(QtCore.Qt.ItemDataRole.UserRole) or {}
                if not data.get("paired"):
                    self.list.setCurrentRow(i)
                    break

    def _on_pair_done(self, res: dict):
        self._busy = False
        self.scan_btn.setEnabled(True)
        ok = bool(res.get("ok"))
        self.hint.setText(("配对成功：" if ok else "配对未完成：") + (res.get("message") or ""))
        self._sync_buttons()
        svc = getattr(self.ctx, "bluetooth", None)
        if svc is not None:
            svc.load_paired()

    def _on_error(self, msg: str):
        self._busy = False
        self.scan_btn.setEnabled(True)
        self.scan_btn.set_text("扫描附近设备")
        self.hint.setText(msg)
